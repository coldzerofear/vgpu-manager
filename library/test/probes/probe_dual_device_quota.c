/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include "test_utils.h"

#define MIB ((size_t)1 << 20)

static int check_device(CUdevice dev, const char *expected_uuid, size_t expected_total) {
  CUuuid uuid;
  CHECK_DRV_API(cuDeviceGetUuid(&uuid, dev));
  const unsigned char *b = (const unsigned char *)uuid.bytes;
  char text[41];
  snprintf(text, sizeof(text), "GPU-%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
  size_t free, total;
  CHECK_DRV_API(cuMemGetInfo(&free, &total));
  nvmlDevice_t nvml_device;
  nvmlMemory_t memory;
  nvmlReturn_t ret = nvmlDeviceGetHandleByUUID(expected_uuid, &nvml_device);
  if (ret == NVML_SUCCESS) ret = nvmlDeviceGetMemoryInfo(nvml_device, &memory);
  printf("device=%d uuid_match=%d quota=%zu expected=%zu nvml_ret=%d nvml_quota=%llu\n",
         dev, !strcmp(text, expected_uuid), total, expected_total, ret,
         ret == NVML_SUCCESS ? memory.total : 0ULL);
  return strcmp(text, expected_uuid) != 0 || total != expected_total ||
         ret != NVML_SUCCESS || memory.total != expected_total;
}

int main(int argc, char **argv) {
  if (argc != 6) {
    fprintf(stderr, "usage: %s uuid0 quotaMiB0 uuid1 quotaMiB1 locked-host-slot\n", argv[0]);
    return 2;
  }
  VGPU_REQUIRE_PRELOAD();
  CHECK_DRV_API(cuInit(0));
  int count;
  CHECK_DRV_API(cuDeviceGetCount(&count));
  if (count != 2) return VGPU_TEST_RC_SKIP;
  if (nvmlInit() != NVML_SUCCESS) return 1;
  CUdevice dev[2];
  CUcontext ctx[2];
  int failed = 0;
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuDeviceGet(&dev[i], i));
    CHECK_DRV_API(cuCtxCreate(&ctx[i], 0, dev[i]));
    failed |= check_device(dev[i], argv[1 + 2 * i], strtoul(argv[2 + 2 * i], NULL, 10) * MIB);
  }
  if (failed) return 1;
  CUdeviceptr ptr = 0;
  CHECK_DRV_API(cuCtxSetCurrent(ctx[0]));
  CHECK_DRV_API(cuMemAlloc(&ptr, MIB));
  CHECK_DRV_API(cuMemFree(ptr));
  CHECK_DRV_API(cuCtxSetCurrent(ctx[1]));

  /* Hold the host slot for CUDA ordinal 0 from a separate process. CUDA is
   * used only in the parent; the child just holds an OFD lock until EOF. */
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "/tmp/.vgpu_lock/vgpu_%s.lock", argv[5]);
  int ready[2], release[2];
  if (pipe(ready) || pipe(release)) return 1;
  pid_t child = fork();
  if (child < 0) return 1;
  if (child == 0) {
    close(ready[0]);
    close(release[1]);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    char signal;
    if (fd < 0 || fcntl(fd, F_OFD_SETLK, &lock) || write(ready[1], "1", 1) != 1) _exit(1);
    _exit(read(release[0], &signal, 1) != 0);
  }
  close(ready[1]);
  close(release[0]);
  char signal;
  if (read(ready[0], &signal, 1) != 1) {
    waitpid(child, NULL, 0);
    return 1;
  }
  int fd = open(path, O_RDWR | O_CLOEXEC);
  struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  int denied = fd >= 0 && fcntl(fd, F_OFD_SETLK, &lock) == -1 && (errno == EAGAIN || errno == EACCES);
  if (fd >= 0) close(fd);
  ptr = 0;
  /* Allocation on the peer must finish while the first lock is still held.
   * The watchdog is shorter than the library's 10 second lock timeout. */
  alarm(5);
  CUresult ret = cuMemAlloc(&ptr, MIB);
  alarm(0);
  close(release[1]);
  int status;
  if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) return 1;
  printf("peer allocation while ordinal 0 lock is held: ret=%d same_lock_denied=%d\n", ret, denied);
  if (ret != CUDA_SUCCESS || !ptr || !denied) return 1;
  CHECK_DRV_API(cuMemFree(ptr));
  CHECK_DRV_API(cuCtxDestroy(ctx[1]));
  CHECK_DRV_API(cuCtxDestroy(ctx[0]));
  return nvmlShutdown() != NVML_SUCCESS;
}
