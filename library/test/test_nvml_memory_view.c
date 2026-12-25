/* The limited NVML view describes the quota and its tracked workload. */
#include <cuda.h>
#include <nvml.h>
#include <stdio.h>
#include <stdlib.h>

#include "test_utils.h"

int main(void) {
  VGPU_REQUIRE_PRELOAD();
  if (getenv("CUDA_MEM_LIMIT") == NULL) {
    printf("SKIP (needs CUDA_MEM_LIMIT)\n");
    return VGPU_TEST_RC_SKIP;
  }
  nvmlDevice_t device;
  nvmlMemory_t v1 = {0};
  nvmlMemory_v2_t v2 = {.version = nvmlMemory_v2};
  CHECK_NVML_API(nvmlInit_v2());
  CHECK_NVML_API(nvmlDeviceGetHandleByIndex_v2(TEST_DEVICE_ID, &device));
  CHECK_NVML_API(nvmlDeviceGetMemoryInfo(device, &v1));
  nvmlReturn_t ret = nvmlDeviceGetMemoryInfo_v2(device, &v2);
  CHECK_NVML_API(nvmlShutdown());
  if (ret == NVML_ERROR_FUNCTION_NOT_FOUND || ret == NVML_ERROR_NOT_SUPPORTED) {
    printf("SKIP (NVML v2 memory info unavailable: %d)\n", ret);
    return VGPU_TEST_RC_SKIP;
  }
  CHECK_NVML_API(ret);
  printf("v1 total=%llu used=%llu free=%llu\n", v1.total, v1.used, v1.free);
  printf("v2 total=%llu used=%llu free=%llu reserved=%llu\n", v2.total, v2.used, v2.free, v2.reserved);
  return v2.reserved != 0 || v2.total != v1.total ||
         v2.used > v2.total || v2.free != v2.total - v2.used;
}
