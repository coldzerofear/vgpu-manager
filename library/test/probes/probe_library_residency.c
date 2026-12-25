/*
 * Sample CUDA library residency at each API boundary. Run in separate
 * processes with CUDA_MODULE_LOADING=EAGER and CUDA_MODULE_LOADING=LAZY.
 */
#include <cuda.h>
#include <stdio.h>
#include <string.h>

#include "test_utils.h"

#if CUDA_VERSION >= 12000
static const char ptx[] =
    ".version 6.0\n.target sm_30\n.address_size 64\n"
    ".visible .global .align 4 .b8 big[134217728];\n"
    ".visible .entry touch() { ret; }\n";

static int sample(const char *stage, const CUcontext ctx[2], const CUdevice dev[2]) {
  CUcontext previous = NULL;
  CHECK_DRV_API(cuCtxGetCurrent(&previous));
  for (int i = 0; i < 2; i++) {
    size_t free_bytes = 0, total = 0;
    CHECK_DRV_API(cuCtxSetCurrent(ctx[i]));
    CHECK_DRV_API(cuMemGetInfo(&free_bytes, &total));
    printf("%s context=%d device=%d used=%zu free=%zu\n",
           stage, i, dev[i], total - free_bytes, free_bytes);
  }
  CHECK_DRV_API(cuCtxSetCurrent(previous));
  return 0;
}
#endif

int main(int argc, char **argv) {
#if CUDA_VERSION < 12000
  (void)argc;
  (void)argv;
  printf("SKIP (requires CUDA 12 headers)\n");
  return VGPU_TEST_RC_SKIP;
#else
  int split = argc == 2 && strcmp(argv[1], "split") == 0;
  if (argc > 2 || (argc == 2 && !split)) {
    fprintf(stderr, "usage: %s [split]\n", argv[0]);
    return 1;
  }
  CHECK_DRV_API(cuInit(0));
  int count;
  CHECK_DRV_API(cuDeviceGetCount(&count));
  if (split && count < 2) {
    printf("SKIP (split mode requires two visible GPUs)\n");
    return VGPU_TEST_RC_SKIP;
  }
  CUcontext ctx[2];
  CUdevice dev[2];
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuDeviceGet(&dev[i], split ? i : 0));
    CHECK_DRV_API(CUCTX_CREATE(&ctx[i], 0, dev[i]));
  }
  if (sample("before load", ctx, dev)) return 1;
  CUlibrary library;
  CHECK_DRV_API(cuLibraryLoadData(&library, ptx, NULL, NULL, 0, NULL, NULL, 0));
  if (sample("after load", ctx, dev)) return 1;
  CUkernel kernel;
  CHECK_DRV_API(cuLibraryGetKernel(&kernel, library, "touch"));
  if (sample("after get kernel", ctx, dev)) return 1;
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuCtxSetCurrent(ctx[i]));
    CUfunction fn;
    CHECK_DRV_API(cuKernelGetFunction(&fn, kernel));
    if (sample(i == 0 ? "after get function 0" : "after get function 1", ctx, dev)) return 1;
    CHECK_DRV_API(cuLaunchKernel(fn, 1, 1, 1, 1, 1, 1, 0, NULL, NULL, NULL));
    CHECK_DRV_API(cuCtxSynchronize());
    if (sample(i == 0 ? "after launch and sync 0" : "after launch and sync 1", ctx, dev)) return 1;
  }
  CHECK_DRV_API(cuLibraryUnload(library));
  if (sample("after unload", ctx, dev)) return 1;
  CHECK_DRV_API(cuCtxDestroy(ctx[1]));
  CHECK_DRV_API(cuCtxDestroy(ctx[0]));
  return 0;
#endif
}
