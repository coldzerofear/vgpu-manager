/* Run each pool selection in a fresh process with a 1024 MiB quota.
 * POOL_CASE=-{default,current,explicit}-{same,cross}- selects the case.
 * Pass native without preload. Exit 2 flags a denied reuse after successful
 * trim and retry. Exit 1 indicates a setup or accounting failure. */
#include <cuda.h>
#include <inttypes.h>
#include <stdint.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIB (1024ULL * 1024ULL)
#define CHECK(call) do { CUresult rc_ = (call); if (rc_ != CUDA_SUCCESS) { \
  fprintf(stderr, "%s returned %d at line %d\n", #call, rc_, __LINE__); return 1; \
} } while (0)
#define REQUIRE(expr) do { if (!(expr)) { \
  fprintf(stderr, "%s failed at line %d\n", #expr, __LINE__); return 1; \
} } while (0)

typedef struct {
  uint64_t used, reserved;
  size_t available, total;
} sample_t;

static int sample(CUmemoryPool pool, const char *phase, sample_t *s) {
  CHECK(cuMemPoolGetAttribute(pool, CU_MEMPOOL_ATTR_USED_MEM_CURRENT, &s->used));
  CHECK(cuMemPoolGetAttribute(pool, CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &s->reserved));
  CHECK(cuMemGetInfo(&s->available, &s->total));
  printf("%s used=%" PRIu64 " reserved=%" PRIu64 " available=%zu total=%zu\n",
         phase, s->used, s->reserved, s->available, s->total);
  return 0;
}

static CUresult allocate(CUdeviceptr *ptr, size_t bytes, CUmemoryPool pool,
                         CUstream stream, int explicit_pool) {
  return explicit_pool ? cuMemAllocFromPoolAsync(ptr, bytes, pool, stream)
                       : cuMemAllocAsync(ptr, bytes, stream);
}

static atomic_int release_gate;
static atomic_int gate_expired;

static void CUDA_CB block_stream(void *unused) {
  (void)unused;
  for (int i = 0; i < 5000; ++i) {
    if (atomic_load(&release_gate)) return;
    usleep(1000);
  }
  atomic_store(&gate_expired, 1);
}

typedef struct {
  CUcontext ctx;
  CUmemoryPool pool;
  CUstream stream;
  int explicit_pool;
  CUdeviceptr ptr;
  CUresult result;
} competitor_t;

static pthread_barrier_t start_race;

static void *compete(void *arg) {
  competitor_t *c = arg;
  c->result = cuCtxSetCurrent(c->ctx);
  pthread_barrier_wait(&start_race);
  if (c->result == CUDA_SUCCESS)
    c->result = allocate(&c->ptr, 512 * MIB, c->pool, c->stream, c->explicit_pool);
  return NULL;
}

int main(int argc, char **argv) {
  int native = argc > 1 && !strcmp(argv[1], "native");
  const char *kind = getenv("POOL_CASE");
  if (!kind) kind = "-default-same-";
  int current = strstr(kind, "-current-") != NULL;
  int explicit_pool = strstr(kind, "-explicit-") != NULL;
  int cross = strstr(kind, "-cross-") != NULL;
  CUdevice dev;
  CUcontext ctx;
  CUstream first, second;
  CUmemoryPool original, pool, selected;
  CUdeviceptr ptr;
  uint64_t threshold = UINT64_MAX;
  const size_t bytes = 512 * MIB;
  sample_t live, held, reused, trimmed;
  CHECK(cuInit(0));
  CHECK(cuDeviceGet(&dev, 0));
  CHECK(cuDevicePrimaryCtxRetain(&ctx, dev));
  CHECK(cuCtxSetCurrent(ctx));
  CHECK(cuStreamCreate(&first, CU_STREAM_NON_BLOCKING));
  CHECK(cuStreamCreate(&second, CU_STREAM_NON_BLOCKING));
  CHECK(cuDeviceGetDefaultMemPool(&pool, dev));
  CHECK(cuDeviceGetMemPool(&original, dev));
  REQUIRE(original == pool);
  if (current || explicit_pool) {
    CUmemPoolProps props = {0};
    props.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
    props.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
    props.location.id = dev;
    CHECK(cuMemPoolCreate(&pool, &props));
    if (current) CHECK(cuDeviceSetMemPool(dev, pool));
  }
  CHECK(cuDeviceGetMemPool(&selected, dev));
  REQUIRE(selected == (current ? pool : original));
  CHECK(cuMemPoolSetAttribute(pool, CU_MEMPOOL_ATTR_RELEASE_THRESHOLD, &threshold));
  CHECK(allocate(&ptr, bytes, pool, first, explicit_pool));
  CHECK(cuMemsetD8Async(ptr, 42, bytes, first));
  CHECK(cuStreamSynchronize(first));
  REQUIRE(!sample(pool, "live", &live));
  REQUIRE(live.used >= bytes && live.reserved >= live.used);
  REQUIRE(native || live.total == 1024 * MIB);
  if (!native) CHECK(cuLaunchHostFunc(first, block_stream, NULL));
  CHECK(cuMemFreeAsync(ptr, first));
  if (!native) {
    CUdeviceptr extra;
    CUresult pending = allocate(&extra, bytes, pool, second, explicit_pool);
    atomic_store(&release_gate, 1);
    REQUIRE(pending == CUDA_ERROR_OUT_OF_MEMORY);
  }
  CHECK(cuStreamSynchronize(first));
  REQUIRE(!atomic_load(&gate_expired));
  REQUIRE(!sample(pool, "held", &held));
  REQUIRE(!held.used && held.reserved >= bytes);
  CUstream next = cross ? second : first;
  if (!native) {
    REQUIRE(held.available < bytes);
    REQUIRE(held.available <= live.available + 8 * MIB);
    CUdeviceptr excess;
    REQUIRE(cuMemAlloc(&excess, held.total + 1) == CUDA_ERROR_OUT_OF_MEMORY);
  }
  if (!native && getenv("POOL_RACE")) {
    pthread_t workers[2];
    competitor_t c[2] = {
      {ctx, pool, first, explicit_pool, 0, CUDA_ERROR_UNKNOWN},
      {ctx, pool, second, explicit_pool, 0, CUDA_ERROR_UNKNOWN},
    };
    REQUIRE(pthread_barrier_init(&start_race, NULL, 2) == 0);
    for (int i = 0; i < 2; ++i)
      REQUIRE(pthread_create(&workers[i], NULL, compete, &c[i]) == 0);
    for (int i = 0; i < 2; ++i) REQUIRE(pthread_join(workers[i], NULL) == 0);
    REQUIRE(pthread_barrier_destroy(&start_race) == 0);
    int winner = c[0].result == CUDA_SUCCESS ? 0 : 1;
    REQUIRE(c[winner].result == CUDA_SUCCESS);
    REQUIRE(c[1 - winner].result == CUDA_ERROR_OUT_OF_MEMORY);
    CHECK(cuMemFreeAsync(c[winner].ptr, c[winner].stream));
    CHECK(cuStreamSynchronize(c[winner].stream));
    REQUIRE(!sample(pool, "race", &held));
    REQUIRE(held.used == 0 && held.reserved >= bytes);
  }
  CUresult rc = allocate(&ptr, bytes, pool, next, explicit_pool);
  printf("reuse_rc=%d\n", rc);
  if (rc == CUDA_SUCCESS) {
    CHECK(cuMemsetD8Async(ptr, 7, bytes, next));
    CHECK(cuStreamSynchronize(next));
    REQUIRE(!sample(pool, "reuse", &reused));
    REQUIRE(reused.used >= bytes && reused.reserved == held.reserved);
    CHECK(cuMemFreeAsync(ptr, next));
    CHECK(cuStreamSynchronize(next));
  } else {
    REQUIRE(!native && rc == CUDA_ERROR_OUT_OF_MEMORY);
  }
  CHECK(cuMemPoolTrimTo(pool, 0));
  REQUIRE(!sample(pool, "trim", &trimmed));
  REQUIRE(!trimmed.used && trimmed.reserved < held.reserved);
  REQUIRE(trimmed.available > held.available);
  REQUIRE(trimmed.available - held.available >= bytes - 8 * MIB);
  CHECK(allocate(&ptr, bytes, pool, next, explicit_pool));
  CHECK(cuMemFreeAsync(ptr, next));
  CHECK(cuStreamSynchronize(next));
  if (current) CHECK(cuDeviceSetMemPool(dev, original));
  if (current || explicit_pool) CHECK(cuMemPoolDestroy(pool));
  CHECK(cuStreamDestroy(second));
  CHECK(cuStreamDestroy(first));
  CHECK(cuDevicePrimaryCtxRelease(dev));
  return rc == CUDA_SUCCESS ? 0 : 2;
}
