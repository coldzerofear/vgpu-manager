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

static size_t target_room(CUcontext target, int dual) {
  if (!dual) return room();
  CUcontext popped;
  if (cuCtxPushCurrent(target) != CUDA_SUCCESS) exit(1);
  size_t free = room();
  if (cuCtxPopCurrent(&popped) != CUDA_SUCCESS || popped != target) exit(1);
  return free;
}
#endif

int main(int argc, char **argv) {
#if CUDA_VERSION < 12040
  (void)argc; (void)argv;
  puts("SKIP (requires CUDA 12.4 headers)");
  return VGPU_TEST_RC_SKIP;
#else
  if (argc < 3 || argc > 4 || (argc == 4 && strcmp(argv[3], "dual")) ||
      (strcmp(argv[1], "native") && strcmp(argv[1], "old") &&
                    strcmp(argv[1], "fixed")) ||
      (strcmp(argv[2], "direct") && strcmp(argv[2], "proc") && strcmp(argv[2], "proc-v1"))) {
    fprintf(stderr, "usage: %s native|old|fixed direct|proc|proc-v1 [dual]\n", argv[0]);
    return 2;
  }
  const int native = !strcmp(argv[1], "native");
  const int fixed = !strcmp(argv[1], "fixed");
  const int dual = argc == 4;
  if (!native) VGPU_REQUIRE_PRELOAD();
  if (native && vgpu_preloaded()) return 2;
  CUdevice dev;
  CUcontext ctx, caller = NULL;
  CUdevResource resource;
  CUdevResourceDesc desc;
  CUresult (CUDAAPI *create)(CUgreenCtx *, CUdevResourceDesc, CUdevice, unsigned int) = cuGreenCtxCreate;
  CUresult (CUDAAPI *destroy)(CUgreenCtx) = cuGreenCtxDestroy;
  CHECK_DRV_API(cuInit(0));
  if (dual) {
    int count;
    CHECK_DRV_API(cuDeviceGetCount(&count));
    if (count != 2) {
      puts("SKIP (dual requires exactly two visible GPUs)");
      return VGPU_TEST_RC_SKIP;
    }
    CUdevice caller_device;
    CHECK_DRV_API(cuDeviceGet(&caller_device, 0));
    CHECK_DRV_API(CUCTX_CREATE(&caller, 0, caller_device));
  }
  CHECK_DRV_API(cuDeviceGet(&dev, dual ? 1 : 0));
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
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, dev));
  if (!dual) caller = ctx;
  size_t initial = room();
  if ((!native && initial <= 16 * MIB) || (native && initial <= 961 * MIB)) {
    fprintf(stderr, "insufficient initial headroom: %zu\n", initial);
    return 1;
  }
  CUdeviceptr filler;
  CHECK_DRV_API(cuMemAlloc(&filler, native ? 961 * MIB : initial - 16 * MIB));
  const size_t before = room();
  if (!native && (before == 0 || before > 16 * MIB)) {
    fprintf(stderr, "expected positive quota headroom of at most 16 MiB, got %zu bytes\n", before);
    return 1;
  }
  CHECK_DRV_API(cuCtxSetCurrent(caller));
  const size_t caller_before = dual ? room() : 0;
  printf("green devices: current=0 target=%d\n", dev);

  CUgreenCtx green = NULL;
  r = create(&green, desc, dev, CU_GREEN_CTX_DEFAULT_STREAM);
  size_t after = target_room(ctx, dual);
  int same_current = current_is(caller);
  printf("tight: ret=%d handle=%d current=%d before=%zu after=%zu\n",
         r, green != NULL, same_current, before, after);
  int ok = same_current && (!dual || room() == caller_before);
  if (fixed) {
    ok &= r == CUDA_ERROR_OUT_OF_MEMORY && !green && after == before;
  } else {
    ok &= r == CUDA_SUCCESS && green && (native ? before > after : after == 0);
  }
  if (green && r == CUDA_SUCCESS) CHECK_DRV_API(destroy(green));
  ok &= target_room(ctx, dual) == before && current_is(caller);
  CHECK_DRV_API(cuCtxSetCurrent(ctx));
  CHECK_DRV_API(cuMemFree(filler));
  ok &= room() == initial;
  CHECK_DRV_API(cuCtxSetCurrent(caller));

  green = NULL;
  r = create(&green, desc, dev, CU_GREEN_CTX_DEFAULT_STREAM);
  after = target_room(ctx, dual);
  same_current = current_is(caller);
  size_t growth = after < initial ? initial - after : 0;
  printf("retry: ret=%d handle=%d current=%d growth=%zu\n", r, green != NULL, same_current, growth);
  ok &= r == CUDA_SUCCESS && green && same_current && growth > 16 * MIB &&
        (!dual || room() == caller_before);
  if (green && r == CUDA_SUCCESS) CHECK_DRV_API(destroy(green));
  const size_t restored = target_room(ctx, dual);
  ok &= restored == initial && current_is(caller) && (!dual || room() == caller_before);
  printf("%s: restored=%zu initial=%zu\n", ok ? "PASS" : "FAIL", restored, initial);
  CHECK_DRV_API(cuCtxDestroy(ctx));
  if (dual) CHECK_DRV_API(cuCtxDestroy(caller));
  return ok ? 0 : 1;
#endif
}
