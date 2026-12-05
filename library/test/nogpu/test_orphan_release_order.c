/*
 * Copyright (c) 2026, vgpu-manager authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* The cuMemRelease hook marks the memory released BEFORE the driver releases
 * it. The other order leaves a window in which the memory is no longer
 * charged to the process (NVML) and not yet charged as an orphan, and an
 * allocation checked in that window misses it. Marked early, the memory is
 * counted twice for a moment, which the unattributed cap bounds.
 *
 * Linked with the library's sources so that the hook itself runs; the driver
 * entry is a stub that looks at the orphan state at the moment it is called. */
#include <sys/eventfd.h>

#include "include/cuda-helper.h"
#include "include/hook.h"
#include "orphan_test.h"

extern entry_t cuda_library_entry[];
CUresult cuMemRelease(CUmemGenericAllocationHandle handle); /* the hook */

#define HOST 0
#define HANDLE 0x1234ULL
#define BYTES (64 * MIB)

static int g_driver_calls;
static size_t g_tracked_at_driver;
static uint64_t g_orphaned_at_driver;
static CUresult g_driver_result;

static CUresult stub_release(CUmemGenericAllocationHandle handle) {
  g_driver_calls++;
  CHECK(handle == HANDLE, "driver got handle %#llx", (unsigned long long)handle);
  g_tracked_at_driver = orphan_tracked();
  g_orphaned_at_driver = orphan_released_bytes(HOST);
  return g_driver_result;
}

/* One exportable allocation with a live exported fd, released through the
 * hook; the driver answers with result. */
static void release_once(CUresult result, const char *what) {
  g_driver_calls = 0;
  g_driver_result = result;
  CHECK(orphan_track(ORPHAN_KIND_CUDA, HANDLE, HOST, BYTES) == 0, "%s: track", what);
  int fd = eventfd(0, EFD_CLOEXEC);
  REQUIRE(fd >= 0, "eventfd");
  CHECK(orphan_track_exported(ORPHAN_KIND_CUDA, HANDLE, fd) == 0, "%s: exported", what);

  CUresult r = cuMemRelease(HANDLE);
  CHECK(r == result, "%s: hook returned %d, driver said %d", what, r, result);
  CHECK(g_driver_calls == 1, "%s: driver called %d times", what, g_driver_calls);
  CHECK(g_tracked_at_driver == 0, "%s: still tracked (%zu) when the driver released it", what,
        g_tracked_at_driver);
  CHECK(g_orphaned_at_driver == BYTES, "%s: %llu bytes orphaned when the driver released it, want %llu",
        what, (unsigned long long)g_orphaned_at_driver, (unsigned long long)BYTES);

  close(fd);
  CHECK(orphan_released_bytes(HOST) == 0, "%s: fd closed, still %llu bytes", what,
        (unsigned long long)orphan_released_bytes(HOST));
}

int main(void) {
  test_session();
  cuda_library_entry[CUDA_ENTRY_ENUM(cuMemRelease)].fn_ptr = (void *)stub_release;

  release_once(CUDA_SUCCESS, "driver succeeds");
  /* A failed release keeps the mark: the memory then sits on the process and
   * as an orphan at once, which the cap bounds; unmarking would reopen the
   * window for a release that did happen. */
  release_once(CUDA_ERROR_INVALID_VALUE, "driver fails");
  return test_report("test_orphan_release_order");
}
