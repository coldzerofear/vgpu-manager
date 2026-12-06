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
extern resource_data_t *g_vgpu_config;
void formatUuid(CUuuid uuid, char *uuid_str, int len);
CUresult cuMemCreate(CUmemGenericAllocationHandle *handle, size_t size,
                     const CUmemAllocationProp *prop, unsigned long long flags); /* the hook */
CUresult cuMemExportToShareableHandle(void *shareableHandle, CUmemGenericAllocationHandle handle,
                                      CUmemAllocationHandleType handleType,
                                      unsigned long long flags); /* the hook */

#define HOST 0
#define TRACKED 0x1234ULL
#define UNTRACKED 0x5678ULL
#define UNLIMITED 0x9abcULL /* created on a device without a memory limit */
#define BYTES (64 * MIB)

static int g_driver_fd = -1;
static int g_export_regular_file; /* the stub hands out a fd epoll refuses */

static CUresult stub_export(void *shareableHandle, CUmemGenericAllocationHandle handle,
                            CUmemAllocationHandleType handleType, unsigned long long flags) {
  (void)handle;
  (void)flags;
  if (handleType != CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR) {
    return CUDA_ERROR_NOT_SUPPORTED;
  }
  g_driver_fd = g_export_regular_file ? open("/proc/self/status", O_RDONLY | O_CLOEXEC) : eventfd(0, EFD_CLOEXEC);
  REQUIRE(g_driver_fd >= 0, "exported fd");
  *(int *)shareableHandle = g_driver_fd;
  return CUDA_SUCCESS;
}

static CUuuid g_uuid = {{0x11, 0x22, 0x33, 0x44}};

static CUresult stub_uuid(CUuuid *uuid, CUdevice dev) {
  if (dev != 0) return CUDA_ERROR_INVALID_DEVICE;
  *uuid = g_uuid;
  return CUDA_SUCCESS;
}

static CUresult stub_create(CUmemGenericAllocationHandle *handle, size_t size,
                            const CUmemAllocationProp *prop, unsigned long long flags) {
  (void)size;
  (void)prop;
  (void)flags;
  *handle = UNLIMITED;
  return CUDA_SUCCESS;
}

/* Device 0 of the container, activated, with no memory limit. */
static void install_unlimited_device(void) {
  static resource_data_t config;
  memset(&config, 0, sizeof(config));
  config.devices[0].activate = 1;
  config.devices[0].memory_limit = 0;
  formatUuid(g_uuid, config.devices[0].uuid, sizeof(config.devices[0].uuid));
  g_vgpu_config = &config;
  cuda_library_entry[CUDA_ENTRY_ENUM(cuDeviceGetUuid_v2)].fn_ptr = (void *)stub_uuid;
  cuda_library_entry[CUDA_ENTRY_ENUM(cuMemCreate)].fn_ptr = (void *)stub_create;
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

static int count_lines(FILE *f, const char *needle) {
  char line[1024];
  int n = 0;
  rewind(f);
  while (fgets(line, sizeof(line), f)) n += strstr(line, needle) != NULL;
  return n;
}

/* Q-28: the registry cannot take the export (a directory where its file
 * belongs) -- an infrastructure failure, not the fd's: the export is let
 * through as the driver returned it, with one ERROR however often it happens.
 * Must run first: once the registry is mapped the process keeps the mapping. */
static void unwatched_export_let_through(void) {
  break_registry(1);
  FILE *cap = tmpfile();
  REQUIRE(cap != NULL, "tmpfile");
  fflush(stderr);
  int saved = dup(STDERR_FILENO);
  dup2(fileno(cap), STDERR_FILENO);
  int fd[2];
  CUresult r[2];
  for (int i = 0; i < 2; i++) r[i] = export_of(TRACKED, &fd[i]);
  fflush(stderr);
  dup2(saved, STDERR_FILENO);
  close(saved);
  for (int i = 0; i < 2; i++) {
    CHECK(r[i] == CUDA_SUCCESS, "an export the registry could not take returned %d", r[i]);
    CHECK(fd[i] >= 0 && fd_open(fd[i]), "the export lost its fd");
    if (fd[i] >= 0) close(fd[i]);
  }
  CHECK(count_lines(cap, "vGPU ERROR") == 1, "%d ERROR lines for two unwatched exports, want 1",
        count_lines(cap, "vGPU ERROR"));
  CHECK(orphan_unwatched_count(ORPHAN_UNWATCHED_REGISTRY) == 2, "unwatched exports counted %lu times",
        orphan_unwatched_count(ORPHAN_UNWATCHED_REGISTRY));
  CHECK(orphan_tracked() == 1, "the allocation is no longer tracked");
  fclose(cap);

  /* Not ours to watch: exported as the driver returned it. */
  int ufd;
  CUresult u = export_of(UNTRACKED, &ufd);
  CHECK(u == CUDA_SUCCESS, "an untracked export returned %d", u);
  CHECK(ufd == g_driver_fd && fd_open(ufd), "an untracked export lost its fd");
  close(ufd);
  break_registry(0);
}

/* R-2: the fd itself cannot be watched (epoll refuses a regular file): the
 * export is refused, its fd closed. */
static void unwatchable_fd_refused(void) {
  g_export_regular_file = 1;
  int fd;
  CUresult r = export_of(TRACKED, &fd);
  g_export_regular_file = 0;
  CHECK(r == CUDA_ERROR_OPERATING_SYSTEM, "an export of a fd epoll refuses returned %d", r);
  CHECK(g_driver_fd >= 0 && !fd_open(g_driver_fd), "the refused fd %d was left open", g_driver_fd);
  CHECK(fd == -1, "the caller got fd %d from a refused export", fd);
}

/* No memory limit on the device: there is nothing an orphan could get past, so
 * the allocation is not tracked and its export never depends on the registry. */
static void unlimited_device_not_watched(void) {
  install_unlimited_device();
  size_t tracked = orphan_tracked();
  CUmemAllocationProp prop = {0};
  prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;
  prop.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  prop.location.id = 0;
  prop.requestedHandleTypes = CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR;
  CUmemGenericAllocationHandle h = 0;
  CUresult r = cuMemCreate(&h, BYTES, &prop, 0);
  REQUIRE(r == CUDA_SUCCESS && h == UNLIMITED, "cuMemCreate returned %d", r);
  CHECK(orphan_tracked() == tracked, "an allocation without a limit was tracked");

  break_registry(1);
  int fd;
  r = export_of(UNLIMITED, &fd);
  CHECK(r == CUDA_SUCCESS, "an export without a limit returned %d with the registry broken", r);
  CHECK(fd == g_driver_fd && fd_open(fd), "an export without a limit lost its fd");
  if (fd >= 0) close(fd);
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

  unwatched_export_let_through();
  unlimited_device_not_watched();
  watched_export_kept();
  unwatchable_fd_refused();
  other_handle_types_untouched();
  return test_report("test_orphan_export_refusal");
}
