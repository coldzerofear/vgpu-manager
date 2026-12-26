/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(x) do { CUresult r = (x); if (r) { fprintf(stderr, "%s: %d\n", #x, r); return 1; } } while (0)
#define MIB ((size_t)1 << 20)

int main(int argc, char **argv) {
  if (argc < 2 || argc > 3) return 2;
  setvbuf(stdout, NULL, _IOLBF, 0);
  size_t quota = strtoul(argv[1], NULL, 10) * MIB;
  CUresult init = cuInit(0);
  printf("init=%d\n", init);
  if (!quota) {
    fflush(stdout);
    /* Report the RPC result independently of shim teardown. */
    _exit(init == CUDA_SUCCESS);
  }
  if (init != CUDA_SUCCESS) return 1;
  CUdevice dev;
  CUcontext ctx;
  CUdeviceptr held, extra = 0;
  size_t initial, total, before, after;
  CHECK(cuDeviceGet(&dev, 0));
  CHECK(cuDevicePrimaryCtxRetain(&ctx, dev));
  CHECK(cuCtxSetCurrent(ctx));
  CHECK(cuMemGetInfo(&initial, &total));
  if (total != quota || initial <= 128 * MIB) return 1;
  CHECK(cuMemAlloc(&held, initial - 64 * MIB));
  CHECK(cuMemGetInfo(&before, &total));
  CUresult refused = cuMemAlloc(&extra, 96 * MIB);
  CHECK(cuMemGetInfo(&after, &total));
  printf("quota=%zu room=%zu refused=%d unchanged=%d\n", total, before, refused, before == after);
  if (before != 64 * MIB || refused != CUDA_ERROR_OUT_OF_MEMORY || extra || before != after) return 1;
  CHECK(cuMemFree(held));
  CHECK(cuMemAlloc(&extra, 96 * MIB));
  CHECK(cuMemsetD8(extra, 42, 1));
  unsigned char value = 0;
  CHECK(cuMemcpyDtoH(&value, extra, 1));
  CHECK(cuMemFree(extra));
  CHECK(cuMemGetInfo(&after, &total));
  printf("retry=%u restored=%d\n", value, after == initial);
  if (value != 42 || after != initial) return 1;
  if (argc > 2) {
    FILE *f = fopen("/work/ready", "w");
    if (!f) return 1;
    fclose(f);
    for (int i = 0; i < 200 && access("/work/go", F_OK); i++) usleep(50000);
    if (access("/work/go", F_OK)) return 1;
  }
  CHECK(cuCtxSetCurrent(NULL));
  CHECK(cuDevicePrimaryCtxRelease(dev));
  return 0;
}
