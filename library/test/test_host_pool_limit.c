/*
 * A host NUMA pool uses host memory even when its stream is on a GPU with
 * almost no remaining quota. Run with a quota below physical free memory.
 */
#include <cuda.h>
#include <stdio.h>
#include <stdlib.h>

#include "test_utils.h"

int main(void) {
  VGPU_REQUIRE_PRELOAD();
#if CUDA_VERSION < 12090
  printf("SKIP (requires CUDA 12.9 headers for the host pool test)\n");
  return VGPU_TEST_RC_SKIP;
#else
  if (getenv("CUDA_MEM_LIMIT") == NULL) {
    printf("SKIP (needs CUDA_MEM_LIMIT)\n");
    return VGPU_TEST_RC_SKIP;
  }
  const size_t bytes = (size_t)32 << 20;
  CUdevice device;
  CUcontext ctx;
  CUstream stream;
  CHECK_DRV_API(cuInit(0));
  CHECK_DRV_API(cuDeviceGet(&device, TEST_DEVICE_ID));
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, device));
  CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));

  CUmemPoolProps props = {
    .allocType = CU_MEM_ALLOCATION_TYPE_PINNED,
    .location = {.type = CU_MEM_LOCATION_TYPE_HOST_NUMA, .id = 0},
  };
  CUmemoryPool pool;
  CUresult create = cuMemPoolCreate(&pool, &props);
  int verdict = 1;
  if (create == CUDA_ERROR_NOT_SUPPORTED || create == CUDA_ERROR_INVALID_VALUE) {
    printf("SKIP (host NUMA pool is unavailable: %d)\n", create);
    verdict = VGPU_TEST_RC_SKIP;
    goto done;
  }
  CHECK_DRV_API(create);
  CUdeviceptr ptr = 0;
  CHECK_DRV_API(cuMemAllocFromPoolAsync(&ptr, bytes, pool, stream));
  CHECK_DRV_API(cuMemFreeAsync(ptr, stream));
  CHECK_DRV_API(cuStreamSynchronize(stream));

  size_t available = 0, total = 0;
  CUdeviceptr filler = 0;
  CHECK_DRV_API(cuMemGetInfo(&available, &total));
  if (available <= bytes ||
      cuMemAlloc(&filler, available - bytes / 2) != CUDA_SUCCESS) {
    printf("SKIP (could not leave less than 32 MiB of GPU quota)\n");
    verdict = VGPU_TEST_RC_SKIP;
  } else {
    CHECK_DRV_API(cuMemGetInfo(&available, &total));
    if (available >= bytes) {
      printf("FAIL: the filler left %zu bytes of GPU quota\n", available);
    } else {
      CUresult alloc = cuMemAllocFromPoolAsync(&ptr, bytes, pool, stream);
      printf("Host allocation of %zu bytes with %zu bytes of GPU quota: %d\n",
             bytes, available, alloc);
      if (alloc == CUDA_SUCCESS) {
        CHECK_DRV_API(cuMemFreeAsync(ptr, stream));
        CHECK_DRV_API(cuStreamSynchronize(stream));
        verdict = 0;
      }
    }
    CHECK_DRV_API(cuMemFree(filler));
  }
  CHECK_DRV_API(cuMemPoolDestroy(pool));
done:
  CHECK_DRV_API(cuStreamDestroy(stream));
  CHECK_DRV_API(cuCtxDestroy(ctx));
  return verdict;
#endif
}
