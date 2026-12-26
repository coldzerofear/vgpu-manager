/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda.h>
#include "test_utils.h"
#include <string.h>

#if CUDA_VERSION >= 12040
#define MIB ((size_t)1 << 20)
extern CUresult CUDAAPI get_proc_v1(const char *, void **, int, cuuint64_t)
    __asm__("cuGetProcAddress");

static size_t room(void) {
  size_t free, total;
  if (cuMemGetInfo(&free, &total) != CUDA_SUCCESS) {
    fputs("cuMemGetInfo failed\n", stderr);
    exit(1);
  }
  return free;
}

static int current_is(CUcontext expected) {
  CUcontext current = NULL;
  return cuCtxGetCurrent(&current) == CUDA_SUCCESS && current == expected;
}
#endif

int main(int argc, char **argv) {
#if CUDA_VERSION < 12040
  (void)argc; (void)argv;
  puts("SKIP (requires CUDA 12.4 headers)");
  return VGPU_TEST_RC_SKIP;
#else
  if (argc != 3 || (strcmp(argv[1], "native") && strcmp(argv[1], "old") &&
                    strcmp(argv[1], "fixed")) ||
      (strcmp(argv[2], "direct") && strcmp(argv[2], "proc") && strcmp(argv[2], "proc-v1"))) {
    fprintf(stderr, "usage: %s native|old|fixed direct|proc|proc-v1\n", argv[0]);
    return 2;
  }
  const int native = !strcmp(argv[1], "native");
  const int fixed = !strcmp(argv[1], "fixed");
  if (!native) VGPU_REQUIRE_PRELOAD();
  if (native && vgpu_preloaded()) return 2;
  CUdevice dev;
  CUcontext ctx;
  CUdevResource resource;
  CUdevResourceDesc desc;
  CUresult (CUDAAPI *create)(CUgreenCtx *, CUdevResourceDesc, CUdevice, unsigned int) = cuGreenCtxCreate;
  CUresult (CUDAAPI *destroy)(CUgreenCtx) = cuGreenCtxDestroy;
  CHECK_DRV_API(cuInit(0));
  CHECK_DRV_API(cuDeviceGet(&dev, 0));
  CUresult r = cuDeviceGetDevResource(dev, &resource, CU_DEV_RESOURCE_TYPE_SM);
  if (r == CUDA_ERROR_NOT_SUPPORTED) {
    puts("SKIP (green context SM resources unsupported)");
    return VGPU_TEST_RC_SKIP;
  }
  CHECK_DRV_API(r);
  CHECK_DRV_API(cuDevResourceGenerateDesc(&desc, &resource, 1));
  if (!strcmp(argv[2], "proc")) {
    CHECK_DRV_API(cuGetProcAddress("cuGreenCtxCreate", (void **)&create, 12040, 0, NULL));
    CHECK_DRV_API(cuGetProcAddress("cuGreenCtxDestroy", (void **)&destroy, 12040, 0, NULL));
  } else if (!strcmp(argv[2], "proc-v1")) {
    CHECK_DRV_API(get_proc_v1("cuGreenCtxCreate", (void **)&create, 12040, 0));
    CHECK_DRV_API(get_proc_v1("cuGreenCtxDestroy", (void **)&destroy, 12040, 0));
  }
  if (!create || !destroy) {
    fprintf(stderr, "green context entry point not resolved\n");
    return 1;
  }
  CHECK_DRV_API(cuCtxCreate(&ctx, 0, dev));
  size_t initial = room();
  if ((!native && initial <= 16 * MIB) || (native && initial <= 961 * MIB)) {
    fprintf(stderr, "insufficient initial headroom: %zu\n", initial);
    return 1;
  }
  CUdeviceptr filler;
  CHECK_DRV_API(cuMemAlloc(&filler, native ? 961 * MIB : initial - 16 * MIB));
  const size_t before = room();
  if (!native && before != 16 * MIB) {
    fprintf(stderr, "expected 16 MiB of quota headroom, got %zu bytes\n", before);
    return 1;
  }

  CUgreenCtx green = NULL;
  r = create(&green, desc, dev, CU_GREEN_CTX_DEFAULT_STREAM);
  size_t after = room();
  int same_current = current_is(ctx);
  printf("tight: ret=%d handle=%d current=%d before=%zu after=%zu\n",
         r, green != NULL, same_current, before, after);
  int ok = same_current;
  if (fixed) {
    ok &= r == CUDA_ERROR_OUT_OF_MEMORY && !green && after == before;
  } else {
    ok &= r == CUDA_SUCCESS && green && (native ? before > after : after == 0);
  }
  if (green && r == CUDA_SUCCESS) CHECK_DRV_API(destroy(green));
  ok &= room() == before && current_is(ctx);
  CHECK_DRV_API(cuMemFree(filler));
  ok &= room() == initial;

  green = NULL;
  r = create(&green, desc, dev, CU_GREEN_CTX_DEFAULT_STREAM);
  after = room();
  same_current = current_is(ctx);
  size_t growth = after < initial ? initial - after : 0;
  printf("retry: ret=%d handle=%d current=%d growth=%zu\n", r, green != NULL, same_current, growth);
  ok &= r == CUDA_SUCCESS && green && same_current && growth > 16 * MIB;
  if (green && r == CUDA_SUCCESS) CHECK_DRV_API(destroy(green));
  const size_t restored = room();
  ok &= restored == initial && current_is(ctx);
  printf("%s: restored=%zu initial=%zu\n", ok ? "PASS" : "FAIL", restored, initial);
  CHECK_DRV_API(cuCtxDestroy(ctx));
  return ok ? 0 : 1;
#endif
}
