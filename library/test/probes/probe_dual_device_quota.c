/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include "test_utils.h"

#define MIB ((size_t)1 << 20)

static const size_t leave = 64 * MIB;
static const size_t request = 96 * MIB;

static int contention_worker(int fd) {
  CHECK_DRV_API(cuInit(0));
  CUdevice dev;
  CUcontext ctx;
  CHECK_DRV_API(cuDeviceGet(&dev, 0));
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, dev));
  char cmd;
  if (write(fd, "R", 1) != 1 || read(fd, &cmd, 1) != 1 || cmd != 'T') return 1;
  size_t before, after, total;
  CUdeviceptr ptr = 0;
  CHECK_DRV_API(cuMemGetInfo(&before, &total));
  CUresult ret = cuMemAlloc(&ptr, request);
  CHECK_DRV_API(cuMemGetInfo(&after, &total));
  printf("contender: ordinal=0 ret=%d pointer_set=%d before=%zu after=%zu\n",
         ret, ptr != 0, before, after);
  if (ret != CUDA_ERROR_OUT_OF_MEMORY || ptr || before != leave || after != before) return 1;
  if (write(fd, "O", 1) != 1 || read(fd, &cmd, 1) != 1 || cmd != 'F') return 1;
  CHECK_DRV_API(cuMemGetInfo(&before, &total));
  CHECK_DRV_API(cuMemAlloc(&ptr, request));
  CHECK_DRV_API(cuMemFree(ptr));
  CHECK_DRV_API(cuMemGetInfo(&after, &total));
  if (before != after) return 1;
  CHECK_DRV_API(cuCtxDestroy(ctx));
  puts("contender: ordinal=0 retry succeeded");
  return 0;
}

static int check_contention(int fd, const CUcontext ctx[2]) {
  char ready;
  if (read(fd, &ready, 1) != 1 || ready != 'R') return 1;
  size_t target_before, peer_before, room, total;
  CHECK_DRV_API(cuCtxSetCurrent(ctx[1]));
  CHECK_DRV_API(cuMemGetInfo(&peer_before, &total));
  CHECK_DRV_API(cuCtxSetCurrent(ctx[0]));
  CHECK_DRV_API(cuMemGetInfo(&target_before, &total));
  if (target_before <= request || peer_before <= request) return 1;
  CUdeviceptr filler;
  CHECK_DRV_API(cuMemAlloc(&filler, target_before - leave));
  if (write(fd, "T", 1) != 1 || read(fd, &ready, 1) != 1 || ready != 'O') return 1;
  CHECK_DRV_API(cuCtxSetCurrent(ctx[1]));
  CHECK_DRV_API(cuMemGetInfo(&room, &total));
  if (room != peer_before) return 1;
  CUdeviceptr peer;
  CHECK_DRV_API(cuMemAlloc(&peer, request));
  unsigned int value;
  CHECK_DRV_API(cuMemsetD32(peer, 42, 1));
  CHECK_DRV_API(cuMemcpyDtoH(&value, peer, sizeof(value)));
  CHECK_DRV_API(cuMemFree(peer));
  CHECK_DRV_API(cuMemGetInfo(&room, &total));
  if (value != 42 || room != peer_before) return 1;
  CHECK_DRV_API(cuCtxSetCurrent(ctx[0]));
  CHECK_DRV_API(cuMemGetInfo(&room, &total));
  if (room != leave) return 1;
  CHECK_DRV_API(cuMemFree(filler));
  CHECK_DRV_API(cuMemGetInfo(&room, &total));
  if (room != target_before || write(fd, "F", 1) != 1) return 1;
  puts("contention: ordinal=0 refused, ordinal=1 read back 42, both rooms restored");
  return 0;
}

static int check_device(CUdevice dev, const char *expected_uuid, size_t expected_total,
                        size_t native_cuda_total) {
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
  size_t cuda_total = native_cuda_total && native_cuda_total < expected_total ? native_cuda_total : expected_total;
  return strcmp(text, expected_uuid) != 0 || ret != NVML_SUCCESS ||
         (expected_total && (total != cuda_total || memory.total != expected_total));
}

static int check_oom_metrics(const CUcontext ctx[2], const char *const requests[2]) {
  for (int i = 0; i < 2; i++) {
    char *end;
    unsigned long mib = strtoul(requests[i], &end, 10);
    if (!mib || *end || mib > SIZE_MAX / MIB) return 1;
    CHECK_DRV_API(cuCtxSetCurrent(ctx[i]));
    size_t before, after, total;
    CHECK_DRV_API(cuMemGetInfo(&before, &total));
    CUdeviceptr ptr = 0;
    printf("oom begin: ordinal=%d\n", i);
    fflush(stdout);
    CUresult ret = cuMemAlloc(&ptr, mib * MIB);
    printf("oom end: ordinal=%d\n", i);
    fflush(stdout);
    CHECK_DRV_API(cuMemGetInfo(&after, &total));
    printf("oom: ordinal=%d request_mib=%lu room=%zu ret=%d pointer_set=%d after=%zu\n",
           i, mib, before, ret, ptr != 0, after);
    if (ret != CUDA_ERROR_OUT_OF_MEMORY || ptr || after != before) return 1;
    unsigned value = 0;
    CHECK_DRV_API(cuMemAlloc(&ptr, MIB));
    CHECK_DRV_API(cuMemsetD32(ptr, 42, 1));
    CHECK_DRV_API(cuMemcpyDtoH(&value, ptr, sizeof(value)));
    CHECK_DRV_API(cuMemFree(ptr));
    CHECK_DRV_API(cuMemGetInfo(&after, &total));
    if (value != 42 || after != before) return 1;
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "worker")) return contention_worker(atoi(argv[2]));
  int contention = argc == 6 && !strcmp(argv[5], "contention");
  int metrics = (argc == 8 || argc == 10) && !strcmp(argv[5], "metrics");
  int native = metrics && !strcmp(argv[2], "native") && !strcmp(argv[4], "native");
  if (argc != 6 && !metrics) {
    fprintf(stderr, "usage: %s uuid0 quotaMiB0 uuid1 quotaMiB1 locked-host-slot|contention|metrics "
                    "[requestMiB0 requestMiB1 [nativeBytes0 nativeBytes1]]\n", argv[0]);
    return 2;
  }
  if (!native) {
    VGPU_REQUIRE_PRELOAD();
  }
  CHECK_DRV_API(cuInit(0));
  int count;
  CHECK_DRV_API(cuDeviceGetCount(&count));
  if (count != 2) {
    puts("SKIP (requires exactly two visible GPUs)");
    return VGPU_TEST_RC_SKIP;
  }
  if (nvmlInit() != NVML_SUCCESS) return 1;
  CUdevice dev[2];
  CUcontext ctx[2];
  int failed = 0;
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuDeviceGet(&dev[i], i));
    CHECK_DRV_API(CUCTX_CREATE(&ctx[i], 0, dev[i]));
    size_t expected = native ? 0 : strtoul(argv[2 + 2 * i], NULL, 10) * MIB;
    if (!native && !expected) return 2;
    size_t native_total = argc == 10 ? strtoull(argv[8 + i], NULL, 10) : 0;
    if (argc == 10 && !native_total) return 2;
    failed |= check_device(dev[i], argv[1 + 2 * i], expected, native_total);
  }
  if (failed) return 1;
  if (metrics) {
    const char *requests[] = {argv[6], argv[7]};
    failed = check_oom_metrics(ctx, requests);
    CHECK_DRV_API(cuCtxDestroy(ctx[1]));
    CHECK_DRV_API(cuCtxDestroy(ctx[0]));
    if (nvmlShutdown() != NVML_SUCCESS) failed = 1;
    if (!failed) puts("dual OOM controls: PASS");
    return failed;
  }
  if (contention) {
    int channel[2], status;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, channel)) return 1;
    char fd[32];
    snprintf(fd, sizeof(fd), "%d", channel[1]);
    pid_t worker = fork();
    if (worker < 0) return 1;
    if (worker == 0) {
      close(channel[0]);
      /* The worker initializes CUDA only after exec. */
      execl("/proc/self/exe", argv[0], "worker", fd, (char *)NULL);
      _exit(1);
    }
    close(channel[1]);
    failed = check_contention(channel[0], ctx);
    close(channel[0]);
    if (waitpid(worker, &status, 0) != worker || !WIFEXITED(status) || WEXITSTATUS(status)) failed = 1;
    CHECK_DRV_API(cuCtxDestroy(ctx[1]));
    CHECK_DRV_API(cuCtxDestroy(ctx[0]));
    if (nvmlShutdown() != NVML_SUCCESS) failed = 1;
    if (!failed) puts("dual process contention: PASS");
    return failed;
  }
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
