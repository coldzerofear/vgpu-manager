/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda.h>
#include "test_utils.h"

#if CUDA_VERSION >= 11020
#define MIB ((size_t)1 << 20)
#define BLOCK (64 * MIB)
#define SENTINEL ((CUdeviceptr)0x12345000)

typedef struct {
  unsigned long long reserved, high, used;
  size_t room;
} sample_t;

static sample_t sample(CUmemoryPool pool, const char *label) {
  sample_t s;
  size_t total;
  if (cuMemPoolGetAttribute(pool, CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &s.reserved) ||
      cuMemPoolGetAttribute(pool, CU_MEMPOOL_ATTR_RESERVED_MEM_HIGH, &s.high) ||
      cuMemPoolGetAttribute(pool, CU_MEMPOOL_ATTR_USED_MEM_CURRENT, &s.used) ||
      cuMemGetInfo(&s.room, &total)) {
    fputs("failed to sample pool or headroom\n", stderr);
    exit(1);
  }
  printf("%s reserved=%llu high=%llu used=%llu room=%zu\n", label, s.reserved, s.high, s.used, s.room);
  return s;
}

static int same_backing(sample_t a, sample_t b) {
  return a.reserved == b.reserved && a.high == b.high && a.room == b.room;
}

static CUresult alloc(CUdeviceptr *p, CUmemoryPool explicit_pool, CUstream stream) {
  return explicit_pool ? cuMemAllocFromPoolAsync(p, BLOCK, explicit_pool, stream)
                       : cuMemAllocAsync(p, BLOCK, stream);
}

typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  int released;
} gate_t;

static void CUDA_CB hold_stream(void *arg) {
  gate_t *g = arg;
  pthread_mutex_lock(&g->mutex);
  while (!g->released) pthread_cond_wait(&g->cond, &g->mutex);
  pthread_mutex_unlock(&g->mutex);
}

static void release_stream(gate_t *g) {
  pthread_mutex_lock(&g->mutex);
  g->released = 1;
  pthread_cond_signal(&g->cond);
  pthread_mutex_unlock(&g->mutex);
}

typedef struct {
  CUcontext ctx;
  CUmemoryPool pool;
  CUstream stream;
  pthread_barrier_t *start;
  CUdeviceptr ptr;
  CUresult status, ret;
} worker_t;

static void *submit(void *arg) {
  worker_t *w = arg;
  w->status = cuCtxSetCurrent(w->ctx);
  pthread_barrier_wait(w->start);
  if (!w->status) w->ret = alloc(&w->ptr, w->pool, w->stream);
  return NULL;
}
#endif

int main(int argc, char **argv) {
#if CUDA_VERSION < 11020
  (void)argc; (void)argv;
  puts("SKIP (requires CUDA 11.2 headers)");
  return VGPU_TEST_RC_SKIP;
#else
  if (argc != 3 || (strcmp(argv[1], "default") && strcmp(argv[1], "explicit") && strcmp(argv[1], "current"))) {
    fprintf(stderr, "usage: %s default|explicit|current idle|live|same|wait|independent|capture|race|undo\n", argv[0]);
    return 2;
  }
  const char *kind = argv[2];
  const int explicit = !strcmp(argv[1], "explicit");
  const int current = !strcmp(argv[1], "current");
  const int idle = !strcmp(kind, "idle"), live = !strcmp(kind, "live");
  const int same = !strcmp(kind, "same"), wait = !strcmp(kind, "wait");
  const int independent = !strcmp(kind, "independent"), capture = !strcmp(kind, "capture");
  const int race = !strcmp(kind, "race"), undo = !strcmp(kind, "undo");
  const int blocked = same || wait || independent || undo;
  if (!(idle || live || blocked || capture || race)) return 2;
  const int preload = vgpu_preloaded();
  if (undo && preload) return 2; /* Tests enqueue-then-free with the native driver. */

  CUdevice dev;
  CUcontext ctx;
  CUmemoryPool pool;
  CUstream a, b;
  CUevent freed;
  CUdeviceptr seed = 0, filler = 0;
  int supported;
  CHECK_DRV_API(cuInit(0));
  CHECK_DRV_API(cuDeviceGet(&dev, 0));
  CHECK_DRV_API(cuDeviceGetAttribute(&supported, CU_DEVICE_ATTRIBUTE_MEMORY_POOLS_SUPPORTED, dev));
  if (!supported) {
    puts("SKIP (device does not support async pools)");
    return VGPU_TEST_RC_SKIP;
  }
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, dev));
  CUmemoryPool original;
  CHECK_DRV_API(cuDeviceGetMemPool(&original, dev));
  if (explicit || current) {
    CUmemPoolProps props = {.allocType = CU_MEM_ALLOCATION_TYPE_PINNED,
                            .location = {CU_MEM_LOCATION_TYPE_DEVICE, dev}};
    CHECK_DRV_API(cuMemPoolCreate(&pool, &props));
    if (current) CHECK_DRV_API(cuDeviceSetMemPool(dev, pool));
  } else {
    CHECK_DRV_API(cuDeviceGetDefaultMemPool(&pool, dev));
  }
  CUmemoryPool target = explicit ? pool : NULL;
  CUmemoryPool active;
  CHECK_DRV_API(cuDeviceGetMemPool(&active, dev));
  if (active != (explicit ? original : pool)) return 1;
  CHECK_DRV_API(cuStreamCreate(&a, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamCreate(&b, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuEventCreate(&freed, CU_EVENT_DISABLE_TIMING));
  unsigned long long threshold = 512 * MIB;
  int off = 0, on = 1;
  CHECK_DRV_API(cuMemPoolSetAttribute(pool, CU_MEMPOOL_ATTR_RELEASE_THRESHOLD, &threshold));
  CHECK_DRV_API(cuMemPoolSetAttribute(pool, CU_MEMPOOL_ATTR_REUSE_FOLLOW_EVENT_DEPENDENCIES, &on));
  CHECK_DRV_API(cuMemPoolSetAttribute(pool, CU_MEMPOOL_ATTR_REUSE_ALLOW_OPPORTUNISTIC, &off));
  CHECK_DRV_API(cuMemPoolSetAttribute(pool, CU_MEMPOOL_ATTR_REUSE_ALLOW_INTERNAL_DEPENDENCIES, &off));
  const sample_t initial = sample(pool, "initial");
  size_t fill = 880 * MIB;
  if (preload) {
    CUmemAllocationProp prop = {.type = CU_MEM_ALLOCATION_TYPE_PINNED,
                                .location = {CU_MEM_LOCATION_TYPE_DEVICE, dev}};
    size_t grain = 0;
    CHECK_DRV_API(cuMemGetAllocationGranularity(&grain, &prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM));
    if (!grain || initial.room <= 98 * MIB) return 1;
    fill = (initial.room - 98 * MIB) / grain * grain;
    if (!fill) return 1;
  }
  CHECK_DRV_API(cuMemAlloc(&filler, fill));
  const sample_t filled = sample(pool, "filled");
  if (!undo) CHECK_DRV_API(alloc(&seed, target, a));
  CHECK_DRV_API(cuStreamSynchronize(a));

  gate_t gate = {.mutex = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};
  if (blocked) CHECK_DRV_API(cuLaunchHostFunc(a, hold_stream, &gate));
  if (!live && !undo) {
    CHECK_DRV_API(cuMemFreeAsync(seed, a));
    seed = 0;
    if (!blocked) CHECK_DRV_API(cuStreamSynchronize(a));
  }
  if (wait || independent) CHECK_DRV_API(cuEventRecord(freed, a));
  if (wait) CHECK_DRV_API(cuStreamWaitEvent(b, freed, 0));
  CUstream stream = same || undo ? a : b;
  CUgraph graph = NULL;
  CUdeviceptr ptr = SENTINEL;
  CUresult ret, peer = CUDA_ERROR_UNKNOWN;
  CUdeviceptr peer_ptr = SENTINEL;
  sample_t before = sample(pool, "before");
  /* The initial room need not be a multiple of the allocation grain.
   * Check actual pool growth independently of filler rounding. */
  int ok = !preload || (before.room > 0 && before.room < BLOCK &&
                        filled.room >= before.room && filled.room - before.room == BLOCK &&
                        before.reserved >= filled.reserved && before.reserved - filled.reserved == BLOCK);
  if (blocked) ok &= cuStreamQuery(a) == CUDA_ERROR_NOT_READY;
  if (capture) CHECK_DRV_API(cuStreamBeginCapture(stream, CU_STREAM_CAPTURE_MODE_GLOBAL));
  if (race) {
    pthread_barrier_t start;
    pthread_t threads[2];
    worker_t w[] = {
      {.ctx = ctx, .pool = target, .stream = a, .start = &start, .ptr = SENTINEL},
      {.ctx = ctx, .pool = target, .stream = b, .start = &start, .ptr = SENTINEL},
    };
    if (pthread_barrier_init(&start, NULL, 2) ||
        pthread_create(&threads[0], NULL, submit, &w[0]) ||
        pthread_create(&threads[1], NULL, submit, &w[1])) return 1;
    pthread_join(threads[0], NULL);
    pthread_join(threads[1], NULL);
    pthread_barrier_destroy(&start);
    ok &= !w[0].status && !w[1].status;
    ret = w[0].ret;
    peer = w[1].ret;
    ptr = w[0].ptr;
    peer_ptr = w[1].ptr;
    stream = a;
  } else {
    ret = alloc(&ptr, target, stream);
  }
  printf("submit ret=%d changed=%d peer=%d peer_changed=%d\n", ret, ptr != SENTINEL,
         peer, peer_ptr != SENTINEL);
  if (undo && ret == CUDA_SUCCESS) CHECK_DRV_API(cuMemFreeAsync(ptr, stream));
  if (undo) CHECK_DRV_API(cuMemPoolTrimTo(pool, 0));
  if (capture) {
    if (ret == CUDA_SUCCESS) CHECK_DRV_API(cuMemFreeAsync(ptr, stream));
    CHECK_DRV_API(cuStreamEndCapture(stream, &graph));
    size_t nodes = 0;
    CHECK_DRV_API(cuGraphGetNodes(graph, NULL, &nodes));
    printf("capture nodes=%zu\n", nodes);
    ok &= nodes == (preload ? 0 : 2);
  }
  sample_t after = sample(pool, "after");
  if (blocked) {
    ok &= cuStreamQuery(a) == CUDA_ERROR_NOT_READY;
    release_stream(&gate);
  }
  if (preload) {
    ok &= same_backing(before, after);
    if (idle || race) {
      /* Only one block can fit after the idle pool is reclaimed. Either
       * racing stream can win, but the loser must retain its sentinel. */
      int won = ret == CUDA_SUCCESS && ptr && ptr != SENTINEL;
      int lost = ret == CUDA_ERROR_OUT_OF_MEMORY && ptr == SENTINEL;
      if (race) {
        int peer_won = peer == CUDA_SUCCESS && peer_ptr && peer_ptr != SENTINEL;
        int peer_lost = peer == CUDA_ERROR_OUT_OF_MEMORY && peer_ptr == SENTINEL;
        ok &= (won && peer_lost) || (lost && peer_won);
      } else {
        ok &= won;
      }
      ok &= before.used == 0 && after.used == BLOCK;
    } else {
      ok &= ret == CUDA_ERROR_OUT_OF_MEMORY && ptr == SENTINEL && before.used == after.used;
    }
  } else {
    ok &= ret == CUDA_SUCCESS && ptr != SENTINEL;
    if (race) ok &= peer == CUDA_SUCCESS && peer_ptr != SENTINEL && peer_ptr != ptr;
    if (undo || live || independent || race) {
      ok &= after.reserved > before.reserved && after.high > before.high && after.room < before.room;
    } else {
      ok &= same_backing(before, after);
    }
  }

  if (graph) CHECK_DRV_API(cuGraphDestroy(graph));
  if (ret == CUDA_SUCCESS && !capture && !undo) CHECK_DRV_API(cuMemFreeAsync(ptr, stream));
  if (race && peer == CUDA_SUCCESS) CHECK_DRV_API(cuMemFreeAsync(peer_ptr, b));
  if (seed) CHECK_DRV_API(cuMemFreeAsync(seed, a));
  CHECK_DRV_API(cuStreamSynchronize(a));
  CHECK_DRV_API(cuStreamSynchronize(b));
  CHECK_DRV_API(cuMemPoolTrimTo(pool, 0));
  if (preload) {
    CHECK_DRV_API(alloc(&ptr, target, a));
    CHECK_DRV_API(cuMemFreeAsync(ptr, a));
    CHECK_DRV_API(cuStreamSynchronize(a));
    CHECK_DRV_API(cuMemPoolTrimTo(pool, 0));
  }
  CHECK_DRV_API(cuMemFree(filler));
  sample_t restored = sample(pool, "restored");
  ok &= restored.reserved == initial.reserved && restored.used == initial.used && restored.room == initial.room;
  CHECK_DRV_API(cuEventDestroy(freed));
  CHECK_DRV_API(cuStreamDestroy(b));
  CHECK_DRV_API(cuStreamDestroy(a));
  if (current) {
    CHECK_DRV_API(cuDeviceSetMemPool(dev, original));
    CHECK_DRV_API(cuDeviceGetMemPool(&active, dev));
    ok &= active == original;
  }
  if (explicit || current) CHECK_DRV_API(cuMemPoolDestroy(pool));
  CHECK_DRV_API(cuCtxDestroy(ctx));
  return vgpu_test_verdict(!ok, 0);
#endif
}
