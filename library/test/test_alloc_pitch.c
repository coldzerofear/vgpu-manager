/*
 * cuMemAllocPitch smoke test.
 */
#include <cuda.h>
#include <cuda_runtime.h>
#include <stdio.h>
#include <stdlib.h>

#include "test_utils.h"

static int padded_pitch_limit(void) {
  if (getenv("CUDA_MEM_LIMIT") == NULL) return 0;
  const size_t height = 32768;
  size_t pitch = 0, available = 0, total = 0;
  CUdeviceptr ptr = 0, filler = 0;
  CHECK_DRV_API(cuMemAllocPitch(&ptr, &pitch, 1, height, 4));
  CHECK_DRV_API(cuMemFree(ptr));
  size_t leave = pitch * height / 2;
  if (leave <= 4 * height) {
    printf("Padded-pitch case not run: driver pitch %zu provides insufficient separation\n", pitch);
    return 0;
  }
  CHECK_DRV_API(cuMemGetInfo(&available, &total));
  if (available <= leave || cuMemAlloc(&filler, available - leave) != CUDA_SUCCESS) {
    printf("Padded-pitch case not run: cannot fill GPU quota\n");
    return 0;
  }
  CHECK_DRV_API(cuMemGetInfo(&available, &total));
  if (available < 4 * height || available >= pitch * height) {
    printf("Padded-pitch case not run: remaining quota %zu misses the alignment boundary\n", available);
    CHECK_DRV_API(cuMemFree(filler));
    return 0;
  }
  ptr = 0;
  pitch = 0;
  CUresult ret = cuMemAllocPitch(&ptr, &pitch, 1, height, 4);
  size_t after = 0;
  CHECK_DRV_API(cuMemGetInfo(&after, &total));
  printf("Padded-pitch allocation with %zu bytes left: ret=%d, room after=%zu\n", available, ret, after);
  if (ret == CUDA_SUCCESS) CHECK_DRV_API(cuMemFree(ptr));
  CHECK_DRV_API(cuMemFree(filler));
  return ret != CUDA_ERROR_OUT_OF_MEMORY || ptr != 0 || (after < available && available - after > (2U << 20));
}

int main(void) {
  VGPU_REQUIRE_PRELOAD();
  CHECK_DRV_API(cuInit(0));
  CUdevice device;
  CHECK_DRV_API(cuDeviceGet(&device, TEST_DEVICE_ID));
  CUcontext ctx;
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, device));

  size_t usage = 0;
  CHECK_NVML_API(get_current_memory_usage(&usage));

  CUdeviceptr dptr;
  size_t pitch;
  CHECK_DRV_API(cuMemAllocPitch(&dptr, &pitch, 4096 - 8, 10, 16));
  CHECK_NVML_API(get_current_memory_usage(&usage));
  CHECK_DRV_API(cuMemFree(dptr));
  CHECK_NVML_API(get_current_memory_usage(&usage));

  CHECK_DRV_API(cuMemAllocPitch(&dptr, &pitch, 4096 - 4, 10, 8));
  CHECK_NVML_API(get_current_memory_usage(&usage));
  CHECK_DRV_API(cuMemFree(dptr));
  CHECK_NVML_API(get_current_memory_usage(&usage));

  CHECK_DRV_API(cuMemAllocPitch(&dptr, &pitch, 4096 - 1, 10, 4));
  CHECK_NVML_API(get_current_memory_usage(&usage));
  CHECK_DRV_API(cuMemFree(dptr));
  CHECK_NVML_API(get_current_memory_usage(&usage));

  int verdict = padded_pitch_limit();
  CHECK_NVML_API(nvmlShutdown());
  CHECK_DRV_API(cuCtxDestroy(ctx));
  return verdict;
}
