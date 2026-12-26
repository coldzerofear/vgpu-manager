/*
 * Run with two GPUs and a quota below physical free memory on both devices.
 * The stream and current context stay on the first GPU for the pool calls.
 */
#include <cuda.h>
#include <stdio.h>

#include "test_utils.h"

static const size_t bytes = (size_t)32 << 20;

static int pool_alloc(CUmemoryPool pool, CUstream stream, CUdevice target, CUresult expected) {
  CUdeviceptr ptr = 0;
  CUresult ret = cuMemAllocFromPoolAsync(&ptr, bytes, pool, stream);
  printf("explicit device pool: expected %d, got %d\n", expected, ret);
  int failed = ret != expected || (ret != CUDA_SUCCESS && ptr != 0);
  if (ret == CUDA_SUCCESS) {
    int ordinal = -1;
    CHECK_DRV_API(cuStreamSynchronize(stream));
    CHECK_DRV_API(cuPointerGetAttribute(&ordinal, CU_POINTER_ATTRIBUTE_DEVICE_ORDINAL, ptr));
    printf("allocation device: expected %d, got %d\n", target, ordinal);
    failed |= ordinal != target;
    CHECK_DRV_API(cuMemFreeAsync(ptr, stream));
    CHECK_DRV_API(cuStreamSynchronize(stream));
    CHECK_DRV_API(cuMemPoolTrimTo(pool, 0));
  }
  return failed;
}

static int vmm_alloc(CUdevice target, CUresult expected) {
  CUmemAllocationProp props = {
    .type = CU_MEM_ALLOCATION_TYPE_PINNED,
    .location = {.type = CU_MEM_LOCATION_TYPE_DEVICE, .id = target},
  };
  size_t granularity = 0;
  CHECK_DRV_API(cuMemGetAllocationGranularity(&granularity, &props, CU_MEM_ALLOC_GRANULARITY_MINIMUM));
  if (granularity == 0 || bytes % granularity != 0) {
    fprintf(stderr, "VMM granularity %zu does not divide %zu bytes\n", granularity, bytes);
    return 1;
  }
  CUmemGenericAllocationHandle handle;
  CUresult ret = cuMemCreate(&handle, bytes, &props, 0);
  printf("VMM device allocation: expected %d, got %d\n", expected, ret);
  int failed = ret != expected;
  if (ret == CUDA_SUCCESS) {
    CUmemAllocationProp actual;
    CHECK_DRV_API(cuMemGetAllocationPropertiesFromHandle(&actual, handle));
    failed |= actual.location.type != CU_MEM_LOCATION_TYPE_DEVICE || actual.location.id != target;
    CHECK_DRV_API(cuMemRelease(handle));
  }
  return failed;
}

static CUresult fill_quota(CUcontext ctx, CUdeviceptr *filler) {
  CHECK_DRV_API(cuCtxSetCurrent(ctx));
  size_t free_bytes = 0, total = 0;
  CHECK_DRV_API(cuMemGetInfo(&free_bytes, &total));
  *filler = 0;
  if (free_bytes <= bytes) return CUDA_SUCCESS;
  CUresult alloc = cuMemAlloc(filler, free_bytes - bytes / 2);
  if (alloc == CUDA_ERROR_OUT_OF_MEMORY) {
    *filler = 0;
    return CUDA_SUCCESS;
  }
  CHECK_DRV_API(alloc);
  CHECK_DRV_API(cuMemGetInfo(&free_bytes, &total));
  if (free_bytes >= bytes) {
    CHECK_DRV_API(cuMemFree(*filler));
    *filler = 0;
  }
  return CUDA_SUCCESS;
}

int main(void) {
  VGPU_REQUIRE_PRELOAD();
  CHECK_DRV_API(cuInit(0));
  int count = 0;
  CHECK_DRV_API(cuDeviceGetCount(&count));
  if (count < 2) {
    printf("SKIP (requires two visible GPUs)\n");
    return VGPU_TEST_RC_SKIP;
  }

  CUdevice source, target;
  CUcontext source_ctx, target_ctx;
  CUstream stream;
  CUmemoryPool pool;
  CHECK_DRV_API(cuDeviceGet(&source, 0));
  CHECK_DRV_API(cuDeviceGet(&target, 1));
  CHECK_DRV_API(CUCTX_CREATE(&source_ctx, 0, source));
  CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(CUCTX_CREATE(&target_ctx, 0, target));
  CUmemPoolProps props = {
    .allocType = CU_MEM_ALLOCATION_TYPE_PINNED,
    .location = {.type = CU_MEM_LOCATION_TYPE_DEVICE, .id = target},
  };
  CHECK_DRV_API(cuMemPoolCreate(&pool, &props));
  CHECK_DRV_API(cuCtxSetCurrent(source_ctx));

  int verdict = pool_alloc(pool, stream, target, CUDA_SUCCESS);
  verdict |= vmm_alloc(target, CUDA_SUCCESS);
  if (verdict != 0) goto done;
  CUdeviceptr filler;
  CHECK_DRV_API(fill_quota(source_ctx, &filler));
  if (filler == 0) {
    printf("SKIP (cannot fill stream device quota)\n");
    verdict = VGPU_TEST_RC_SKIP;
    goto done;
  }
  verdict = pool_alloc(pool, stream, target, CUDA_SUCCESS);
  verdict |= vmm_alloc(target, CUDA_SUCCESS);
  CHECK_DRV_API(cuMemFree(filler));
  if (verdict != 0) goto done;

  CHECK_DRV_API(fill_quota(target_ctx, &filler));
  if (filler == 0) {
    printf("SKIP (cannot fill pool device quota)\n");
    verdict = VGPU_TEST_RC_SKIP;
    goto done;
  }
  CHECK_DRV_API(cuCtxSetCurrent(source_ctx));
  verdict = pool_alloc(pool, stream, target, CUDA_ERROR_OUT_OF_MEMORY);
  verdict |= vmm_alloc(target, CUDA_ERROR_OUT_OF_MEMORY);
  CHECK_DRV_API(cuCtxSetCurrent(target_ctx));
  CHECK_DRV_API(cuMemFree(filler));
  CHECK_DRV_API(cuCtxSetCurrent(source_ctx));
  verdict |= pool_alloc(pool, stream, target, CUDA_SUCCESS);
  verdict |= vmm_alloc(target, CUDA_SUCCESS);
  if (!verdict) puts("dual pool and VMM: PASS");
done:
  CHECK_DRV_API(cuCtxSetCurrent(source_ctx));
  CHECK_DRV_API(cuStreamDestroy(stream));
  CHECK_DRV_API(cuCtxSetCurrent(target_ctx));
  CHECK_DRV_API(cuMemPoolDestroy(pool));
  CHECK_DRV_API(cuCtxDestroy(target_ctx));
  CHECK_DRV_API(cuCtxDestroy(source_ctx));
  return verdict;
}
