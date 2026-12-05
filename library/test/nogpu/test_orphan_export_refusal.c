/*
 * Copyright 2026 coldzerofear
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* An export that cannot be watched is refused
 * (docs/library_orphan_export_accounting_design.md R-2): when tracked memory
 * is exported and the registration of the new fd fails, the hook closes that
 * fd and fails the export, since memory held only through an unwatched fd
 * would escape the limit once released. Memory the library does not track --
 * imported, or created before it was loaded -- exports as before.
 *
 * Linked with the library's sources so that the hook itself runs; the driver
 * entry is a stub that hands out an eventfd as the exported handle. */
#include <errno.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/stat.h>

#include "include/cuda-helper.h"
#include "include/hook.h"
#include "orphan_test.h"

extern entry_t cuda_library_entry[];
CUresult cuMemExportToShareableHandle(void *shareableHandle, CUmemGenericAllocationHandle handle,
                                      CUmemAllocationHandleType handleType,
                                      unsigned long long flags); /* the hook */

#define HOST 0
#define TRACKED 0x1234ULL
#define UNTRACKED 0x5678ULL
#define BYTES (64 * MIB)

static int g_driver_fd = -1;

static CUresult stub_export(void *shareableHandle, CUmemGenericAllocationHandle handle,
                            CUmemAllocationHandleType handleType, unsigned long long flags) {
  (void)handle;
  (void)flags;
  if (handleType != CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR) {
    return CUDA_ERROR_NOT_SUPPORTED;
  }
  g_driver_fd = eventfd(0, EFD_CLOEXEC);
  REQUIRE(g_driver_fd >= 0, "eventfd");
  *(int *)shareableHandle = g_driver_fd;
  return CUDA_SUCCESS;
}

static int fd_open(int fd) { return fd >= 0 && fcntl(fd, F_GETFD) >= 0; }

/* A directory where the registry file belongs: creating or mapping it fails
 * for root as well, so the registration of any export fails. */
static void break_registry(int broken) {
  const char *file = session_path(SESSION_ORPHAN_FILE);
  if (broken) {
    REQUIRE(mkdir(file, 0755) == 0, "mkdir %s: %s", file, strerror(errno));
  } else {
    REQUIRE(rmdir(file) == 0, "rmdir %s: %s", file, strerror(errno));
  }
}

static CUresult export_of(CUmemGenericAllocationHandle handle, int *fd) {
  *fd = -1;
  g_driver_fd = -1;
  return cuMemExportToShareableHandle(fd, handle, CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR, 0);
}

/* Must run first: once the registry is mapped the process keeps the mapping. */
static void unwatched_export_refused(void) {
  break_registry(1);
  int fd;
  CUresult r = export_of(TRACKED, &fd);
  CHECK(r == CUDA_ERROR_OPERATING_SYSTEM, "an unwatched export returned %d", r);
  CHECK(g_driver_fd >= 0 && !fd_open(g_driver_fd), "the unwatched fd %d was left open", g_driver_fd);
  CHECK(fd == -1, "the caller got fd %d from a refused export", fd);
  CHECK(orphan_tracked() == 1, "the allocation is no longer tracked");

  /* Not ours to watch: exported as the driver returned it. */
  r = export_of(UNTRACKED, &fd);
  CHECK(r == CUDA_SUCCESS, "an untracked export returned %d", r);
  CHECK(fd == g_driver_fd && fd_open(fd), "an untracked export lost its fd");
  close(fd);
  break_registry(0);
}

static void watched_export_kept(void) {
  int fd;
  CUresult r = export_of(TRACKED, &fd);
  CHECK(r == CUDA_SUCCESS, "a watched export returned %d", r);
  CHECK(fd == g_driver_fd && fd_open(fd), "a watched export lost its fd");
  CHECK(orphan_registry_active() == 1, "the export is not registered");
  close(fd);
}

static void other_handle_types_untouched(void) {
  int fd = -1;
  CUresult r = cuMemExportToShareableHandle(&fd, TRACKED, CU_MEM_HANDLE_TYPE_FABRIC, 0);
  CHECK(r == CUDA_ERROR_NOT_SUPPORTED, "another handle type returned %d", r);
}

int main(void) {
  test_session();
  cuda_library_entry[CUDA_ENTRY_ENUM(cuMemExportToShareableHandle)].fn_ptr = (void *)stub_export;
  REQUIRE(orphan_track(ORPHAN_KIND_CUDA, TRACKED, HOST, BYTES) == 0, "track");

  unwatched_export_refused();
  watched_export_kept();
  other_handle_types_untouched();
  return test_report("test_orphan_export_refusal");
}
