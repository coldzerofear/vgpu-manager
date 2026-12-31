/* Link with -rdynamic and use the test-only instrumented library. */
#include <cuda.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

#define MIB (1024ULL * 1024ULL)
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define CHECK(x) do { CUresult rc_ = (x); if (rc_) { fprintf(stderr, "%s returned %d\n", #x, rc_); exit(1); } } while (0)

static pthread_barrier_t gate;
static CUcontext owner, peer;
static CUdevice device;
static CUdeviceptr external;
static CUmemoryPool target, other;
static int switch_pool, hits, destroy_pool;

/* Test-only callback after pool selection, before the driver trim. */
void pool_probe_pause(void) {
  ++hits;
  pthread_barrier_wait(&gate);
  pthread_barrier_wait(&gate);
}

static void *interleave(void *unused) {
  (void)unused;
  CHECK(cuCtxSetCurrent(switch_pool ? owner : peer));
  pthread_barrier_wait(&gate);
  if (switch_pool) {
    CHECK(cuDeviceSetMemPool(device, other));
    if (destroy_pool) CHECK(cuMemPoolDestroy(target));
  } else {
    CHECK(cuMemFree(external));
  }
  pthread_barrier_wait(&gate);
  CHECK(cuCtxSetCurrent(NULL));
  return NULL;
}

static uint64_t reserved(CUmemoryPool pool) {
  uint64_t value = 0;
  CHECK(cuMemPoolGetAttribute(pool, CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &value));
  return value;
}

int main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  alarm(30);
  switch_pool = getenv("SWITCH_POOL") != NULL;
  destroy_pool = getenv("DESTROY_POOL") != NULL;
  CHECK(cuInit(0));
  CHECK(cuDeviceGet(&device, 0));
  CHECK(cuDevicePrimaryCtxRetain(&owner, device));
  CHECK(cuCtxSetCurrent(owner));
  if (!switch_pool) {
    CHECK(cuCtxCreate(&peer, 0, device));
    CHECK(cuMemAlloc(&external, 128 * MIB));
    CHECK(cuCtxSetCurrent(owner));
  }
  CUmemoryPool original, selected;
  CHECK(cuDeviceGetMemPool(&original, device));
  CUmemPoolProps props = {0};
  props.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
  props.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  props.location.id = device;
  CHECK(cuMemPoolCreate(&target, &props));
  CHECK(cuMemPoolCreate(&other, &props));
  CHECK(cuDeviceSetMemPool(device, target));
  uint64_t threshold = UINT64_MAX;
  CHECK(cuMemPoolSetAttribute(target, CU_MEMPOOL_ATTR_RELEASE_THRESHOLD, &threshold));
  CUstream stream;
  CHECK(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
  CUdeviceptr ptr;
  CHECK(cuMemAllocAsync(&ptr, 128 * MIB, stream));
  CHECK(cuMemFreeAsync(ptr, stream));
  CHECK(cuStreamSynchronize(stream));
  uint64_t before = reserved(target);
  REQUIRE(before == 128 * MIB && reserved(other) == 0);
  size_t available, total;
  CHECK(cuMemGetInfo(&available, &total));
  REQUIRE(total == 1024 * MIB && available > 64 * MIB);
  REQUIRE(pthread_barrier_init(&gate, NULL, 2) == 0);
  pthread_t worker;
  REQUIRE(pthread_create(&worker, NULL, interleave, NULL) == 0);
  size_t request = available + 64 * MIB;
  CUresult result = cuMemAllocAsync(&ptr, request, stream);
  if (destroy_pool) {
    REQUIRE(pthread_join(worker, NULL) == 0 && hits == 1);
    REQUIRE(result == CUDA_ERROR_OUT_OF_MEMORY);
    CHECK(cuDeviceGetMemPool(&selected, device));
    REQUIRE(selected == other && reserved(other) == 0);
    CHECK(cuMemAllocAsync(&ptr, 8 * MIB, stream));
    CHECK(cuMemFreeAsync(ptr, stream));
    CHECK(cuStreamSynchronize(stream));
    CHECK(cuDeviceSetMemPool(device, original));
    CHECK(cuMemPoolDestroy(other));
    CHECK(cuStreamDestroy(stream));
    REQUIRE(pthread_barrier_destroy(&gate) == 0);
    CHECK(cuDevicePrimaryCtxRelease(device));
    puts("PASS switched pool destroyed before trim, retry succeeded");
    return 0;
  }
  CHECK(result);
  REQUIRE(pthread_join(worker, NULL) == 0 && hits == 1);
  REQUIRE(pthread_barrier_destroy(&gate) == 0);
  CHECK(cuStreamSynchronize(stream));
  CHECK(cuDeviceGetMemPool(&selected, device));
  REQUIRE(selected == (switch_pool ? other : target));
  REQUIRE(reserved(selected) >= request);
  if (switch_pool) REQUIRE(reserved(target) == 0);
  CHECK(cuDeviceSetMemPool(device, original));
  /* CUDA permits destroying a non-current pool with outstanding allocations. */
  CHECK(cuMemPoolDestroy(selected));
  CHECK(cuMemFreeAsync(ptr, stream));
  CHECK(cuStreamSynchronize(stream));
  CHECK(cuMemPoolDestroy(switch_pool ? target : other));
  CHECK(cuStreamDestroy(stream));
  if (!switch_pool) CHECK(cuCtxDestroy(peer));
  CHECK(cuDevicePrimaryCtxRelease(device));
  printf("PASS %s, destroy with live allocation\n", switch_pool ? "switch" : "peer free");
  return 0;
}
