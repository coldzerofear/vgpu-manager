/*
 * cuMemAlloc / cuMemFree trim and oversubscription smoke test.
 * Exercises vgpu-manager's memory-limit path via the driver API.
 */
#include <cuda.h>
#include <stdio.h>

#include "test_utils.h"

static size_t usage = 0;

static int test_one(size_t bytes) {
  CUdeviceptr dptr;
  CHECK_DRV_API(cuMemAlloc(&dptr, bytes));
  CHECK_NVML_API(get_current_memory_usage(&usage));
  CHECK_DRV_API(cuMemFree(dptr));
  CHECK_NVML_API(get_current_memory_usage(&usage));
  return 0;
}

static int alloc_trim_test(void) {
  size_t arr[90] = {0};
  for (int k = 0; k < 30; ++k) {
    arr[3 * k]     = (size_t)2 << k;
    arr[3 * k + 1] = ((size_t)2 << k) + 1;
    arr[3 * k + 2] = ((size_t)2 << k) - 1;
  }
  for (int k = 0; k < 90; ++k) {
    printf("k=%d, arr[k]=%zu\n", k, arr[k]);
    int status = test_one(arr[k]);
    if (status != 0) return status;
  }
  return 0;
}

static int alloc_oversize_test(void) {
  size_t tmp_size = ((size_t)2 << 29) + 2;
  printf("size=%zu\n", tmp_size);
  CUdeviceptr dp[10] = {0};
  int status = 0;
  for (int k = 0; k < 10; k++) {
    CUdeviceptr ptr;
    CUresult alloc_status = cuMemAlloc(&ptr, tmp_size);
    if (alloc_status == CUDA_SUCCESS) {
      dp[k] = ptr;
    } else if (alloc_status != CUDA_ERROR_OUT_OF_MEMORY) {
      fprintf(stderr, "Oversize allocation %d failed: %d\n", k, alloc_status);
      status = alloc_status;
      break;
    }
  }
  if (status == 0) status = get_current_memory_usage(&usage);
  for (int parity = 0; parity < 2; parity++) {
    for (int k = parity; k < 10; k += 2) {
      if (dp[k] == 0) continue;
      CUresult free_status = cuMemFree(dp[k]);
      if (free_status != CUDA_SUCCESS) {
        fprintf(stderr, "Oversize free %d failed: %d\n", k, free_status);
        if (status == 0) status = free_status;
      }
    }
    if (status == 0) status = get_current_memory_usage(&usage);
  }
  return status;
}

int main(void) {
  VGPU_REQUIRE_PRELOAD();
  CHECK_DRV_API(cuInit(0));
  CUdevice device;
  CHECK_DRV_API(cuDeviceGet(&device, TEST_DEVICE_ID));
  CUcontext ctx;
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, device));
  CHECK_NVML_API(get_current_memory_usage(&usage));

  CHECK_ALLOC_TEST(alloc_trim_test());
  CHECK_ALLOC_TEST(alloc_oversize_test());

  CHECK_NVML_API(nvmlShutdown());
  CHECK_DRV_API(cuCtxDestroy(ctx));
  return 0;
}
