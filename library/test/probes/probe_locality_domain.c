/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda.h>
#include <limits.h>
#include "test_utils.h"

#if CUDA_VERSION >= 13040
static int check_invalid_domain(CUmemAllocationProp prop, size_t bytes, int domains) {
  prop.location.localized.localityDomainId = domains;
  CUmemGenericAllocationHandle handle = 0;
  CUresult ret = cuMemCreate(&handle, bytes, &prop, 0);
  printf("locality invalid domain: ret=%d handle_set=%d\n", ret, handle != 0);
  if (ret == CUDA_SUCCESS) CHECK_DRV_API(cuMemRelease(handle));
  return ret == CUDA_SUCCESS || handle != 0;
}

static int run_locality(int tight) {
  CHECK_DRV_API(cuInit(0));
  CUdevice dev;
  CHECK_DRV_API(cuDeviceGet(&dev, 0));
  int domains = 0;
  CUresult ret = cuDeviceGetAttribute(&domains, CU_DEVICE_ATTRIBUTE_LOCALITY_DOMAIN_COUNT, dev);
  printf("locality capability: ret=%d domains=%d\n", ret, domains);
  if (!tight && (ret == CUDA_ERROR_INVALID_VALUE || ret == CUDA_ERROR_NOT_SUPPORTED ||
                 (ret == CUDA_SUCCESS && domains == 0))) return VGPU_TEST_RC_SKIP;
  CHECK_DRV_API(ret);
  if (domains < 1) return 1;

  CUcontext ctx;
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, dev));
  unsigned domain_id = domains > 1 ? 1 : 0;
  CUmemAllocationProp prop = {
      .type = CU_MEM_ALLOCATION_TYPE_PINNED,
      .location = {.type = CU_MEM_LOCATION_TYPE_DEVICE_LOCALITY_DOMAIN,
                   .localized = {.deviceId = dev, .localityDomainId = domain_id}},
  };
  size_t granularity;
  ret = cuMemGetAllocationGranularity(&granularity, &prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM);
  printf("locality granularity: ret=%d\n", ret);
  if (!tight && (ret == CUDA_ERROR_INVALID_VALUE || ret == CUDA_ERROR_NOT_SUPPORTED)) {
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return VGPU_TEST_RC_SKIP;
  }
  CHECK_DRV_API(ret);
  if (!granularity) return 1;
  size_t requested = 128UL << 20;
  size_t bytes = ((requested - 1) / granularity + 1) * granularity;
  if (domains > UCHAR_MAX) return 1;
  CUmemGenericAllocationHandle handle = 0;
  if (tight) {
    size_t initial, total, before, after;
    CUdeviceptr filler;
    CHECK_DRV_API(cuMemGetInfo(&initial, &total));
    if (initial <= bytes || total != (3072UL << 20)) return 1;
    CHECK_DRV_API(cuMemAlloc(&filler, initial - bytes / 2));
    CHECK_DRV_API(cuMemGetInfo(&before, &total));
    if (before >= bytes) return 1;
    if (check_invalid_domain(prop, bytes, domains)) return 1;
    ret = cuMemCreate(&handle, bytes, &prop, 0);
    CHECK_DRV_API(cuMemGetInfo(&after, &total));
    printf("locality tight: bytes=%zu ret=%d handle_set=%d before=%zu after=%zu\n",
           bytes, ret, handle != 0, before, after);
    if (ret == CUDA_SUCCESS) CHECK_DRV_API(cuMemRelease(handle));
    CHECK_DRV_API(cuMemFree(filler));
    if (ret != CUDA_ERROR_OUT_OF_MEMORY || handle || before != after) return 1;
    CHECK_DRV_API(cuMemGetInfo(&after, &total));
    if (after != initial) return 1;
  }
  ret = cuMemCreate(&handle, bytes, &prop, 0);
  printf("locality create: ret=%d bytes=%zu domain=%u\n", ret, bytes, domain_id);
  if (!tight && (ret == CUDA_ERROR_INVALID_VALUE || ret == CUDA_ERROR_NOT_SUPPORTED)) {
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return VGPU_TEST_RC_SKIP;
  }
  CHECK_DRV_API(ret);
  if (!tight && check_invalid_domain(prop, bytes, domains)) return 1;
  CUdeviceptr ptr;
  CUmemAccessDesc access = {.location = {.type = CU_MEM_LOCATION_TYPE_DEVICE, .id = dev},
                            .flags = CU_MEM_ACCESS_FLAGS_PROT_READWRITE};
  CHECK_DRV_API(cuMemAddressReserve(&ptr, bytes, 0, 0, 0));
  CHECK_DRV_API(cuMemMap(ptr, bytes, 0, handle, 0));
  CHECK_DRV_API(cuMemSetAccess(ptr, bytes, &access, 1));
  int domain = -2;
  CHECK_DRV_API(cuPointerGetAttribute(&domain, CU_POINTER_ATTRIBUTE_LOCALITY_DOMAIN_ORDINAL, ptr));
  unsigned value = 0;
  CHECK_DRV_API(cuMemsetD32(ptr, 73, 1));
  CHECK_DRV_API(cuMemcpyDtoH(&value, ptr, sizeof(value)));
  CHECK_DRV_API(cuMemUnmap(ptr, bytes));
  CHECK_DRV_API(cuMemRelease(handle));
  CHECK_DRV_API(cuMemAddressFree(ptr, bytes));
  CHECK_DRV_API(cuCtxDestroy(ctx));
  printf("locality result: domain=%d value=%u\n", domain, value);
  int expected = domains == 1 ? -1 : (int)domain_id;
  if (domain != expected || value != 73) return 1;
  puts("locality placement and readback: PASS");
  return 0;
}
#endif

int main(int argc, char **argv) {
  if (argc != 2 || (strcmp(argv[1], "native") && strcmp(argv[1], "tight"))) return 2;
#if CUDA_VERSION >= 13040
  return run_locality(!strcmp(argv[1], "tight"));
#else
  puts("CUDA 13.4 headers required for locality-domain tests");
  return VGPU_TEST_RC_SKIP;
#endif
}
