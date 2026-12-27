/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda.h>
#include <limits.h>
#include "test_utils.h"

#if CUDA_VERSION >= 13040
static const size_t localized_bytes = 128UL << 20;

static int native_rejection(CUresult ret) {
  return ret == CUDA_ERROR_NOT_SUPPORTED || ret == CUDA_ERROR_INVALID_VALUE;
}

static int readback(CUdeviceptr ptr, int expected) {
  int domain = -2;
  unsigned value = 0;
  CHECK_DRV_API(cuPointerGetAttribute(&domain, CU_POINTER_ATTRIBUTE_LOCALITY_DOMAIN_ORDINAL, ptr));
  CHECK_DRV_API(cuMemsetD32(ptr, 73, 1));
  CHECK_DRV_API(cuMemcpyDtoH(&value, ptr, sizeof(value)));
  printf("locality result: domain=%d value=%u\n", domain, value);
  return domain != expected || value != 73;
}

static int fill_quota(CUdeviceptr *filler, size_t *initial, size_t *before) {
  size_t total;
  CHECK_DRV_API(cuMemGetInfo(initial, &total));
  if (*initial <= localized_bytes || total != (3072UL << 20)) return 1;
  CHECK_DRV_API(cuMemAlloc(filler, *initial - localized_bytes / 2));
  CHECK_DRV_API(cuMemGetInfo(before, &total));
  return *before >= localized_bytes;
}

static int check_tight(CUresult ret, int output_changed, CUdeviceptr filler, size_t initial, size_t before) {
  size_t after, restored, total;
  CHECK_DRV_API(cuMemGetInfo(&after, &total));
  CHECK_DRV_API(cuMemFree(filler));
  CHECK_DRV_API(cuMemGetInfo(&restored, &total));
  printf("locality tight: ret=%d output_changed=%d before=%zu after=%zu initial=%zu restored=%zu\n",
         ret, output_changed, before, after, initial, restored);
  return ret != CUDA_ERROR_OUT_OF_MEMORY || output_changed || after != before || restored != initial;
}

static CUresult get_pool(CUmemoryPool *pool, CUmemLocation location, const char *mode) {
  if (strcmp(mode, "pool-default") == 0) {
    return cuMemGetDefaultMemPool(pool, &location, CU_MEM_ALLOCATION_TYPE_PINNED);
  }
  if (strcmp(mode, "pool-current") == 0) {
    return cuMemGetMemPool(pool, &location, CU_MEM_ALLOCATION_TYPE_PINNED);
  }
  CUmemPoolProps props = {.allocType = CU_MEM_ALLOCATION_TYPE_PINNED, .location = location};
  return cuMemPoolCreate(pool, &props);
}

static int run_pool(const char *mode, int tight, CUmemLocation location, int domains) {
  CUmemoryPool pool = NULL;
  int explicit_pool = strcmp(mode, "pool-explicit") == 0;
  CUresult ret = get_pool(&pool, location, mode);
  printf("locality pool lookup: ret=%d\n", ret);
  if (!tight && native_rejection(ret)) return VGPU_TEST_RC_SKIP;
  CHECK_DRV_API(ret);
  int pool_domain = -2;
  int expected = domains == 1 ? -1 : location.localized.localityDomainId;
  CHECK_DRV_API(cuMemPoolGetAttribute(pool, CU_MEMPOOL_ATTR_LOCALITY_DOMAIN_ID, &pool_domain));
  if (pool_domain != expected) return 1;
  CUstream stream;
  CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
  CUdeviceptr filler = 0, ptr = 0;
  size_t initial = 0, before = 0;
  if (tight && fill_quota(&filler, &initial, &before)) return 1;
  CUmemLocation invalid = location;
  invalid.localized.localityDomainId = domains;
  CUmemoryPool invalid_pool = NULL;
  ret = get_pool(&invalid_pool, invalid, mode);
  printf("locality invalid domain: ret=%d handle_set=%d\n", ret, invalid_pool != NULL);
  if (ret == CUDA_SUCCESS || invalid_pool != NULL) return 1;
  if (tight) {
    ret = cuMemAllocFromPoolAsync(&ptr, localized_bytes, pool, stream);
    if (check_tight(ret, ptr != 0, filler, initial, before)) return 1;
  }
  ret = cuMemAllocFromPoolAsync(&ptr, localized_bytes, pool, stream);
  printf("locality pool alloc: ret=%d\n", ret);
  if (!tight && ret == CUDA_ERROR_NOT_SUPPORTED) return VGPU_TEST_RC_SKIP;
  CHECK_DRV_API(ret);
  CHECK_DRV_API(cuStreamSynchronize(stream));
  int failed = readback(ptr, expected);
  CHECK_DRV_API(cuMemFreeAsync(ptr, stream));
  CHECK_DRV_API(cuStreamSynchronize(stream));
  CHECK_DRV_API(cuMemPoolTrimTo(pool, 0));
  if (explicit_pool) CHECK_DRV_API(cuMemPoolDestroy(pool));
  CHECK_DRV_API(cuStreamDestroy(stream));
  return failed;
}

static int run_graph(const char *mode, int tight, CUmemLocation location, int domains) {
  CUgraph graph;
  CUstream stream;
  CHECK_DRV_API(cuGraphCreate(&graph, 0));
  CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
  CUDA_MEM_ALLOC_NODE_PARAMS params = {
      .poolProps = {.allocType = CU_MEM_ALLOCATION_TYPE_PINNED, .location = location},
      .bytesize = localized_bytes,
  };
  CUgraphNode node = NULL;
  CUdeviceptr filler = 0;
  size_t initial = 0, before = 0;
  if (tight && fill_quota(&filler, &initial, &before)) return 1;
  if (tight) {
    CUresult ret = cuGraphAddMemAllocNode(&node, graph, NULL, 0, &params);
    if (check_tight(ret, node != NULL || params.dptr != 0, filler, initial, before)) return 1;
  }
  CUresult ret = cuGraphAddMemAllocNode(&node, graph, NULL, 0, &params);
  printf("locality graph add: ret=%d\n", ret);
  if (!tight && native_rejection(ret)) return VGPU_TEST_RC_SKIP;
  CHECK_DRV_API(ret);
  CUDA_MEM_ALLOC_NODE_PARAMS invalid = params;
  invalid.dptr = 0;
  invalid.poolProps.location.localized.localityDomainId = domains;
  CUgraphNode invalid_node = NULL;
  if (tight && fill_quota(&filler, &initial, &before)) return 1;
  ret = cuGraphAddMemAllocNode(&invalid_node, graph, NULL, 0, &invalid);
  printf("locality invalid domain: ret=%d handle_set=%d\n", ret, invalid_node != NULL || invalid.dptr != 0);
  if (ret == CUDA_SUCCESS || invalid_node != NULL || invalid.dptr != 0) return 1;
  CUgraphExec exec = NULL;
  ret = cuGraphInstantiateWithFlags(&exec, graph, 0);
  printf("locality graph instantiate: ret=%d\n", ret);
  if (!tight && ret == CUDA_ERROR_NOT_SUPPORTED) return VGPU_TEST_RC_SKIP;
  CHECK_DRV_API(ret);
  int upload = strcmp(mode, "graph-upload") == 0;
  if (tight) {
    ret = upload ? cuGraphUpload(exec, stream) : cuGraphLaunch(exec, stream);
    if (check_tight(ret, 0, filler, initial, before)) return 1;
  }
  if (upload) {
    ret = cuGraphUpload(exec, stream);
    printf("locality graph upload: ret=%d\n", ret);
    if (!tight && ret == CUDA_ERROR_NOT_SUPPORTED) return VGPU_TEST_RC_SKIP;
    CHECK_DRV_API(ret);
    CHECK_DRV_API(cuStreamSynchronize(stream));
  }
  ret = cuGraphLaunch(exec, stream);
  printf("locality graph launch: ret=%d\n", ret);
  if (!tight && ret == CUDA_ERROR_NOT_SUPPORTED) return VGPU_TEST_RC_SKIP;
  CHECK_DRV_API(ret);
  CHECK_DRV_API(cuStreamSynchronize(stream));
  int failed = readback(params.dptr, domains == 1 ? -1 : location.localized.localityDomainId);
  CHECK_DRV_API(cuMemFree(params.dptr));
  CHECK_DRV_API(cuGraphExecDestroy(exec));
  CHECK_DRV_API(cuGraphDestroy(graph));
  CHECK_DRV_API(cuStreamDestroy(stream));
  CHECK_DRV_API(cuDeviceGraphMemTrim(location.localized.deviceId));
  return failed;
}

static int check_invalid_domain(CUmemAllocationProp prop, size_t bytes, int domains) {
  prop.location.localized.localityDomainId = domains;
  CUmemGenericAllocationHandle handle = 0;
  CUresult ret = cuMemCreate(&handle, bytes, &prop, 0);
  printf("locality invalid domain: ret=%d handle_set=%d\n", ret, handle != 0);
  if (ret == CUDA_SUCCESS) CHECK_DRV_API(cuMemRelease(handle));
  return ret == CUDA_SUCCESS || handle != 0;
}

static int run_locality(int tight, const char *mode) {
  CHECK_DRV_API(cuInit(0));
  CUdevice dev;
  CHECK_DRV_API(cuDeviceGet(&dev, 0));
  int domains = 0;
  CUresult ret = cuDeviceGetAttribute(&domains, CU_DEVICE_ATTRIBUTE_LOCALITY_DOMAIN_COUNT, dev);
  printf("locality capability: ret=%d domains=%d\n", ret, domains);
  if (!tight && (ret == CUDA_ERROR_INVALID_VALUE || ret == CUDA_ERROR_NOT_SUPPORTED ||
                 (ret == CUDA_SUCCESS && domains == 0))) return VGPU_TEST_RC_SKIP;
  CHECK_DRV_API(ret);
  if (domains < 1 || domains > UCHAR_MAX || dev < 0 || dev > UCHAR_MAX) return 1;

  CUcontext ctx;
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, dev));
  unsigned domain_id = domains > 1 ? 1 : 0;
  CUmemAllocationProp prop = {
      .type = CU_MEM_ALLOCATION_TYPE_PINNED,
      .location = {.type = CU_MEM_LOCATION_TYPE_DEVICE_LOCALITY_DOMAIN,
                   .localized = {.deviceId = dev, .localityDomainId = domain_id}},
  };
  if (mode != NULL) {
    int rc = strncmp(mode, "pool-", 5) == 0 ? run_pool(mode, tight, prop.location, domains)
                                         : run_graph(mode, tight, prop.location, domains);
    CHECK_DRV_API(cuCtxDestroy(ctx));
    if (rc == 0) puts("locality placement and readback: PASS");
    return rc;
  }
  size_t granularity;
  ret = cuMemGetAllocationGranularity(&granularity, &prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM);
  printf("locality granularity: ret=%d\n", ret);
  if (!tight && (ret == CUDA_ERROR_INVALID_VALUE || ret == CUDA_ERROR_NOT_SUPPORTED)) {
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return VGPU_TEST_RC_SKIP;
  }
  CHECK_DRV_API(ret);
  if (!granularity) return 1;
  size_t bytes = ((localized_bytes - 1) / granularity + 1) * granularity;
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
  int failed = readback(ptr, domains == 1 ? -1 : (int)domain_id);
  CHECK_DRV_API(cuMemUnmap(ptr, bytes));
  CHECK_DRV_API(cuMemRelease(handle));
  CHECK_DRV_API(cuMemAddressFree(ptr, bytes));
  CHECK_DRV_API(cuCtxDestroy(ctx));
  if (failed) return 1;
  puts("locality placement and readback: PASS");
  return 0;
}
#endif

int main(int argc, char **argv) {
  if (argc < 2 || argc > 3 || (strcmp(argv[1], "native") && strcmp(argv[1], "tight"))) return 2;
  const char *mode = argc == 3 ? argv[2] : NULL;
  if (mode != NULL && strcmp(mode, "pool-explicit") && strcmp(mode, "pool-default") &&
      strcmp(mode, "pool-current") && strcmp(mode, "graph-launch") && strcmp(mode, "graph-upload")) return 2;
#if CUDA_VERSION >= 13040
  return run_locality(!strcmp(argv[1], "tight"), mode);
#else
  puts("CUDA 13.4 headers required for locality-domain tests");
  return VGPU_TEST_RC_SKIP;
#endif
}
