/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cuda.h>
#include <pthread.h>
#include <stdbool.h>
#include <time.h>
#include <unistd.h>
#include "test_utils.h"

#define MIB ((size_t)1 << 20)
#define BACKING (514 * MIB)

extern CUresult CUDAAPI cuMemFreeAsync_ptsz(CUdeviceptr ptr, CUstream stream);

typedef struct {
  CUcontext context;
  CUmodule module;
  CUfunction kernel;
  CUdeviceptr output;
  CUstream stream;
  CUgraph graph;
  CUgraphExec exec;
  pthread_barrier_t *gate;
  int status;
} worker_t;

static int setup(worker_t *work, const char *cubin, bool uses_heap, bool graph) {
  if (work->context == NULL) CHECK_DRV_API(CUCTX_CREATE(&work->context, 0, 0));
  CHECK_DRV_API(cuMemAlloc(&work->output, sizeof(unsigned)));
  CHECK_DRV_API(cuModuleLoad(&work->module, cubin));
  CHECK_DRV_API(cuModuleGetFunction(&work->kernel, work->module, uses_heap ? "heap_used" : "heap_unused"));
  if (graph) {
    size_t bytes = 64;
    void *params[] = {&work->output, &bytes};
    CHECK_DRV_API(cuStreamCreate(&work->stream, CU_STREAM_NON_BLOCKING));
    CHECK_DRV_API(cuStreamBeginCapture(work->stream, CU_STREAM_CAPTURE_MODE_THREAD_LOCAL));
    CHECK_DRV_API(cuLaunchKernel(work->kernel, 1, 1, 1, 1, 1, 1, 0, work->stream, params, NULL));
    CHECK_DRV_API(cuStreamEndCapture(work->stream, &work->graph));
  }
  return 0;
}

static CUresult submit_result(worker_t *work) {
  if (work->graph) return cuGraphInstantiateWithFlags(&work->exec, work->graph, 0);
  size_t bytes = 64;
  void *params[] = {&work->output, &bytes};
  return cuLaunchKernel(work->kernel, 1, 1, 1, 1, 1, 1, 0, NULL, params, NULL);
}

static int submit(worker_t *work) {
  CHECK_DRV_API(submit_result(work));
  return 0;
}

static int execute(worker_t *work) {
  if (submit(work)) return 1;
  if (work->exec) CHECK_DRV_API(cuGraphLaunch(work->exec, work->stream));
  CHECK_DRV_API(cuCtxSynchronize());
  unsigned result;
  CHECK_DRV_API(cuMemcpyDtoH(&result, work->output, sizeof(result)));
  return result != 73;
}

static void *run(void *arg) {
  worker_t *work = arg;
  CUresult rc = cuCtxSetCurrent(work->context);
  pthread_barrier_wait(work->gate);
  work->status = rc != CUDA_SUCCESS || execute(work);
  cuCtxSetCurrent(NULL);
  return NULL;
}

static int view(CUcontext context, nvmlDevice_t dev, size_t *room, size_t *used) {
  size_t total;
  CHECK_DRV_API(cuCtxSetCurrent(context));
  CHECK_DRV_API(cuMemGetInfo(room, &total));
  nvmlProcessInfo_t processes[128];
  unsigned count = sizeof(processes) / sizeof(processes[0]);
  CHECK_NVML_API(nvmlDeviceGetComputeRunningProcesses_v2(dev, &count, processes));
  *used = 0;
  for (unsigned i = 0; i < count; i++) {
    if (processes[i].pid == (unsigned)getpid()) *used = processes[i].usedGpuMemory;
  }
  printf("shared view: used=%zu room=%zu total=%zu\n", *used, *room, total);
  return *used == 0 || *used == SIZE_MAX || total != 1536 * MIB;
}

static int destroy_worker(worker_t *work, CUcontext current) {
  CHECK_DRV_API(cuCtxSetCurrent(work->context));
  if (work->exec) CHECK_DRV_API(cuGraphExecDestroy(work->exec));
  if (work->graph) CHECK_DRV_API(cuGraphDestroy(work->graph));
  if (work->stream) CHECK_DRV_API(cuStreamDestroy(work->stream));
  CHECK_DRV_API(cuCtxSetCurrent(current));
  CHECK_DRV_API(cuCtxDestroy(work->context));
  return 0;
}

static int verify_loss_teardown(worker_t work[2], CUcontext observer, nvmlDevice_t gpu,
                                size_t idle_room, size_t idle_used) {
  size_t room, used;
  CHECK_DRV_API(cuCtxSetCurrent(work[0].context));
  if (submit(&work[0]) || view(observer, gpu, &room, &used) || room != 0) return 1;
  if (destroy_worker(&work[1], observer) || view(observer, gpu, &room, &used) || room != 0) return 1;
  CHECK_DRV_API(cuCtxSetCurrent(work[0].context));
  CHECK_DRV_API(cuCtxSynchronize());
  if (view(observer, gpu, &room, &used) || room != 0) return 1;
  if (destroy_worker(&work[0], NULL) || view(observer, gpu, &room, &used) ||
      room != idle_room || used != idle_used) return 1;
  CHECK_DRV_API(cuCtxDestroy(observer));
  puts("peer destruction did not settle the lost sample; owner destruction restored headroom");
  return 0;
}

static int verify_primary(CUcontext observer, nvmlDevice_t gpu, const char *cubin, bool graph,
                          const char *mode, size_t idle_room, size_t idle_used) {
  worker_t primary = {0};
  bool reserved = !strcmp(mode, "primary-reserved");
  bool lost = !strcmp(mode, "primary-loss");
  CUcontext peer;
  CUdeviceptr marker;
  CHECK_DRV_API(CUCTX_CREATE(&peer, 0, 0));
  CHECK_DRV_API(cuMemAlloc(&marker, sizeof(unsigned)));
  CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, 512 * MIB));
  size_t peer_room, peer_used;
  if (view(observer, gpu, &peer_room, &peer_used)) return 1;
  CHECK_DRV_API(cuDevicePrimaryCtxRetain(&primary.context, 0));
  CHECK_DRV_API(cuCtxSetCurrent(primary.context));
  if (setup(&primary, cubin, !reserved, graph)) return 1;
  size_t room, used, set_room, set_used;
  if (view(observer, gpu, &room, &used)) return 1;
  CHECK_DRV_API(cuCtxSetCurrent(primary.context));
  CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, 512 * MIB));
  if (view(observer, gpu, &set_room, &set_used) || room - set_room != BACKING || used != set_used)
    return 1;
  CHECK_DRV_API(cuCtxSetCurrent(primary.context));
  if ((lost ? submit(&primary) : execute(&primary))) return 1;
  size_t after, resident;
  if (view(observer, gpu, &after, &resident) ||
      after != (lost ? 0 : set_room) || resident - used != (reserved ? 0 : BACKING)) return 1;
  CUcontext retained_again;
  CHECK_DRV_API(cuDevicePrimaryCtxRetain(&retained_again, 0));
  if (retained_again != primary.context) return 1;
  CHECK_DRV_API(cuDevicePrimaryCtxRelease(0));
  size_t unchanged_room, unchanged_used;
  if (view(observer, gpu, &unchanged_room, &unchanged_used) ||
      unchanged_room != after || unchanged_used != resident) return 1;
  CHECK_DRV_API(cuDevicePrimaryCtxReset(0));
  if (view(observer, gpu, &after, &resident) || after != peer_room || resident != peer_used) return 1;
  CHECK_DRV_API(cuDevicePrimaryCtxRelease(0));
  CHECK_DRV_API(cuCtxDestroy(peer));
  if (view(observer, gpu, &after, &resident) || after != idle_room || resident != idle_used) return 1;
  CHECK_DRV_API(cuCtxDestroy(observer));
  puts("primary reset recovered only its reservation while the peer stayed live");
  return 0;
}

static void CUDA_CB block_stream(void *arg) {
  pthread_barrier_wait(arg);
}

static int verify_async(CUcontext observer, nvmlDevice_t gpu, const char *cubin, bool graph,
                        const char *mode, size_t idle_room, size_t idle_used) {
  bool legacy = !strcmp(mode, "async-legacy");
  bool per_thread = !strcmp(mode, "async-ptds");
  bool foreign = !strcmp(mode, "async-foreign");
  bool retired = !strcmp(mode, "async-retired");
  bool needs_owner_sync = legacy || per_thread || retired;
  int pools;
  CHECK_DRV_API(cuDeviceGetAttribute(&pools, CU_DEVICE_ATTRIBUTE_MEMORY_POOLS_SUPPORTED, 0));
  if (!pools) {
    puts("SKIP: device does not support CUDA memory pools");
    return VGPU_TEST_RC_SKIP;
  }
  worker_t target = {0};
  if (setup(&target, cubin, true, graph)) return 1;
  CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, 512 * MIB));
  CUcontext peer;
  CUstream stream;
  CUevent completed;
  CUdeviceptr ptr;
  CUmemoryPool pool;
  CHECK_DRV_API(CUCTX_CREATE(&peer, 0, 0));
  if (legacy) stream = CU_STREAM_LEGACY;
  else if (per_thread) stream = CU_STREAM_PER_THREAD;
  else CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuEventCreate(&completed, CU_EVENT_DISABLE_TIMING));
  CHECK_DRV_API(cuDeviceGetDefaultMemPool(&pool, 0));
  CHECK_DRV_API(cuMemAllocAsync(&ptr, 64 * MIB, stream));
  CHECK_DRV_API(cuStreamSynchronize(stream));
  size_t before_room, before_used;
  if (view(observer, gpu, &before_room, &before_used)) return 1;
  CHECK_DRV_API(cuCtxSetCurrent(peer));
  pthread_barrier_t gate;
  if (pthread_barrier_init(&gate, NULL, 2)) return 1;
  CHECK_DRV_API(cuLaunchHostFunc(stream, block_stream, &gate));
  if (foreign) CHECK_DRV_API(cuCtxSetCurrent(target.context));
  CUresult freed = per_thread ? cuMemFreeAsync_ptsz(ptr, NULL) :
                               cuMemFreeAsync(ptr, legacy ? NULL : stream);
  CHECK_DRV_API(cuCtxSetCurrent(peer));
  CUresult recorded = freed == CUDA_SUCCESS ? cuEventRecord(completed, stream) : freed;
  CUresult destroyed = retired && recorded == CUDA_SUCCESS ? cuStreamDestroy(stream) : recorded;
  CUresult queued = recorded == CUDA_SUCCESS ? cuEventQuery(completed) : recorded;
  size_t pending_room = 0, pending_used = 0;
  int pending_ok = !view(observer, gpu, &pending_room, &pending_used) &&
                   pending_room == before_room && pending_used == before_used;
  CUresult denied = CUDA_ERROR_UNKNOWN;
  if (pending_ok && cuCtxSetCurrent(target.context) == CUDA_SUCCESS) denied = submit_result(&target);
  pthread_barrier_wait(&gate);
  pthread_barrier_destroy(&gate);
  if (freed != CUDA_SUCCESS || recorded != CUDA_SUCCESS || destroyed != CUDA_SUCCESS ||
      queued != CUDA_ERROR_NOT_READY || !pending_ok || denied != CUDA_ERROR_OUT_OF_MEMORY) {
    fprintf(stderr, "%s: free=%d record=%d destroy=%d event=%d quota=%d submit=%d\n",
            mode, freed, recorded, destroyed, queued, pending_ok, denied);
    return 1;
  }
  puts("async free returned before the stream completed the release");
  CHECK_DRV_API(cuCtxSetCurrent(peer));
  struct timespec sleep = {.tv_nsec = 1000000};
  CUresult completed_rc = CUDA_ERROR_NOT_READY;
  for (int retry = 0; retry < 1000 && completed_rc == CUDA_ERROR_NOT_READY; retry++) {
    completed_rc = cuEventQuery(completed);
    if (completed_rc == CUDA_ERROR_NOT_READY) nanosleep(&sleep, NULL);
  }
  CHECK_DRV_API(completed_rc);
  size_t completed_room, completed_used;
  /* Retiring an active stream can release driver storage between the two
   * sequential readings in view(). Compare the quota and raw counters only
   * once their deltas agree. */
  for (int retry = 0; ; retry++) {
    if (view(observer, gpu, &completed_room, &completed_used) ||
        completed_room < pending_room || completed_used > pending_used) return 1;
    if (completed_room - pending_room == pending_used - completed_used) break;
    if (retry == 99) return 1;
    nanosleep(&sleep, NULL);
  }
  printf("event completed: PID residency=%zu, headroom=%zu\n",
         completed_used, completed_room);
  if (needs_owner_sync) {
    CHECK_DRV_API(cuCtxSetCurrent(target.context));
    CHECK_DRV_API(cuCtxSynchronize());
    if (submit_result(&target) != CUDA_ERROR_OUT_OF_MEMORY) {
      fputs("synchronizing the wrong context lifted the release fence\n", stderr);
      return 1;
    }
    CHECK_DRV_API(cuCtxSetCurrent(peer));
    CHECK_DRV_API(cuCtxSynchronize());
    puts("only the owning context synchronization cleared the pending free");
  }
  CHECK_DRV_API(cuCtxSetCurrent(peer));
  CHECK_DRV_API(cuMemPoolTrimTo(pool, 0));
  size_t trimmed_room, trimmed_used;
  if (view(observer, gpu, &trimmed_room, &trimmed_used) ||
      trimmed_room < pending_room || trimmed_used > pending_used ||
      trimmed_room - pending_room != pending_used - trimmed_used) return 1;
  printf("pool trim: real drop=%zu, headroom restored=%zu\n",
         pending_used - trimmed_used, trimmed_room - pending_room);
  CHECK_DRV_API(cuCtxSetCurrent(target.context));
  if (execute(&target)) return 1;
  size_t backed_room, backed_used;
  if (view(observer, gpu, &backed_room, &backed_used) || backed_room != trimmed_room ||
      backed_used - trimmed_used != BACKING) return 1;
  CHECK_DRV_API(cuCtxSetCurrent(peer));
  CHECK_DRV_API(cuEventDestroy(completed));
  if (!legacy && !per_thread && !retired) CHECK_DRV_API(cuStreamDestroy(stream));
  CHECK_DRV_API(cuCtxDestroy(peer));
  size_t room, used;
  if (view(observer, gpu, &room, &used) || backed_used <= used ||
      room - backed_room != backed_used - used) return 1;
  if (destroy_worker(&target, observer)) return 1;
  if (view(observer, gpu, &room, &used) || room != idle_room || used != idle_used) return 1;
  CHECK_DRV_API(cuCtxDestroy(observer));
  puts("async completion recovered admission exactly once and teardown restored quota");
  return 0;
}

static int verify_captured_async(CUcontext observer, nvmlDevice_t gpu, const char *cubin, bool graph,
                                 size_t idle_room, size_t idle_used) {
  int pools;
  CHECK_DRV_API(cuDeviceGetAttribute(&pools, CU_DEVICE_ATTRIBUTE_MEMORY_POOLS_SUPPORTED, 0));
  if (!pools) return VGPU_TEST_RC_SKIP;
  worker_t target = {0};
  if (setup(&target, cubin, true, graph)) return 1;
  CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, 512 * MIB));
  CUcontext peer;
  CUstream stream;
  CUgraph capture;
  CUgraphExec exec;
  CUdeviceptr ptr;
  CHECK_DRV_API(CUCTX_CREATE(&peer, 0, 0));
  CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamBeginCapture(stream, CU_STREAM_CAPTURE_MODE_GLOBAL));
  CHECK_DRV_API(cuMemAllocAsync(&ptr, 64 * MIB, stream));
  CHECK_DRV_API(cuMemFreeAsync(ptr, stream));
  CHECK_DRV_API(cuStreamEndCapture(stream, &capture));
  CUgraphNode nodes[2];
  size_t count = 0;
  CHECK_DRV_API(cuGraphGetNodes(capture, NULL, &count));
  if (count != 2) return 1;
  CHECK_DRV_API(cuGraphGetNodes(capture, nodes, &count));
  if (count != 2) return 1;
  int allocations = 0, frees = 0;
  for (size_t i = 0; i < count; i++) {
    CUgraphNodeType type;
    CHECK_DRV_API(cuGraphNodeGetType(nodes[i], &type));
    allocations += type == CU_GRAPH_NODE_TYPE_MEM_ALLOC;
    frees += type == CU_GRAPH_NODE_TYPE_MEM_FREE;
  }
  if (allocations != 1 || frees != 1) return 1;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&exec, capture, 0));
  CHECK_DRV_API(cuGraphLaunch(exec, stream));
  CHECK_DRV_API(cuStreamSynchronize(stream));
  CHECK_DRV_API(cuGraphExecDestroy(exec));
  CHECK_DRV_API(cuGraphDestroy(capture));
  CHECK_DRV_API(cuStreamDestroy(stream));
  CHECK_DRV_API(cuCtxDestroy(peer));
  CHECK_DRV_API(cuCtxSetCurrent(target.context));
  if (submit_result(&target) != CUDA_ERROR_OUT_OF_MEMORY || destroy_worker(&target, observer)) return 1;
  size_t room, used;
  if (view(observer, gpu, &room, &used) || used < idle_used || room + used - idle_used != idle_room) return 1;
  printf("capture teardown: driver retained=%zu, no outstanding reservation\n", used - idle_used);
  CHECK_DRV_API(cuDeviceGraphMemTrim(0));
  if (view(observer, gpu, &room, &used) || room != idle_room || used != idle_used) return 1;
  CHECK_DRV_API(cuCtxDestroy(observer));
  puts("capture kept only its alloc and free nodes and teardown restored quota");
  return 0;
}

int main(int argc, char **argv) {
  if (argc != 5 || (strcmp(argv[3], "direct") && strcmp(argv[3], "graph")) ||
      (strcmp(argv[4], "one") && strcmp(argv[4], "both") && strcmp(argv[4], "loss") &&
       strcmp(argv[4], "primary-reserved") && strcmp(argv[4], "primary-backed") &&
       strcmp(argv[4], "primary-loss") && strcmp(argv[4], "async") && strcmp(argv[4], "async-capture") &&
       strcmp(argv[4], "async-legacy") && strcmp(argv[4], "async-ptds") &&
       strcmp(argv[4], "async-foreign") && strcmp(argv[4], "async-retired"))) {
    fprintf(stderr, "usage: %s cubin GPU-uuid direct|graph "
            "one|both|loss|primary-reserved|primary-backed|primary-loss|"
            "async|async-capture|async-legacy|async-ptds|async-foreign|async-retired\n",
            argv[0]);
    return 2;
  }
  bool graph = !strcmp(argv[3], "graph");
  bool both = !strcmp(argv[4], "both");
  CHECK_DRV_API(cuInit(0));
  nvmlDevice_t gpu;
  CHECK_NVML_API(nvmlInit());
  CHECK_NVML_API(nvmlDeviceGetHandleByUUID(argv[2], &gpu));
  CUcontext observer;
  CHECK_DRV_API(CUCTX_CREATE(&observer, 0, 0));
  CUdeviceptr marker;
  CHECK_DRV_API(cuMemAlloc(&marker, sizeof(unsigned)));
  size_t idle_room, idle_used;
  if (view(observer, gpu, &idle_room, &idle_used)) return 1;
  if (!strncmp(argv[4], "primary-", 8))
    return verify_primary(observer, gpu, argv[1], graph, argv[4], idle_room, idle_used);
  if (!strcmp(argv[4], "async-capture"))
    return verify_captured_async(observer, gpu, argv[1], graph, idle_room, idle_used);
  if (!strncmp(argv[4], "async", 5))
    return verify_async(observer, gpu, argv[1], graph, argv[4], idle_room, idle_used);
  worker_t work[2] = {0};
  if (setup(&work[0], argv[1], true, graph) || setup(&work[1], argv[1], both, graph)) return 1;
  size_t room, used, reserved_room, backed_room, backed_used;
  if (view(observer, gpu, &room, &used)) return 1;
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuCtxSetCurrent(work[i].context));
    CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, 512 * MIB));
    size_t reservation_view, set_used;
    if (view(observer, gpu, &reservation_view, &set_used) || set_used != used ||
        room - reservation_view != (size_t)(i + 1) * BACKING) return 1;
    reserved_room = reservation_view;
  }
  if (!strcmp(argv[4], "loss")) return verify_loss_teardown(work, observer, gpu, idle_room, idle_used);
  pthread_barrier_t gate;
  pthread_t threads[2];
  if (pthread_barrier_init(&gate, NULL, 3)) return 1;
  for (int i = 0; i < 2; i++) {
    work[i].gate = &gate;
    if (pthread_create(&threads[i], NULL, run, &work[i])) return 1;
  }
  pthread_barrier_wait(&gate);
  for (int i = 0; i < 2; i++) {
    if (pthread_join(threads[i], NULL) || work[i].status) return 1;
  }
  pthread_barrier_destroy(&gate);
  if (view(observer, gpu, &backed_room, &backed_used) ||
      backed_room != reserved_room || backed_used - used != (both ? 2 : 1) * BACKING) return 1;
  /* Destroy the second context first. The first one's backing must remain. */
  for (int i = 1; i >= 0; i--) {
    if (destroy_worker(&work[i], i == 1 ? observer : NULL)) return 1;
    size_t current_room, current_used;
    size_t refund = i == 1 && !both ? BACKING : 0;
    if (view(observer, gpu, &current_room, &current_used) ||
        current_room - backed_room != backed_used - current_used + refund) return 1;
    backed_room = current_room;
    backed_used = current_used;
  }
  if (backed_room != idle_room || backed_used != idle_used) return 1;
  CHECK_DRV_API(cuCtxDestroy(observer));
  puts("independent context reservations and cleanup passed");
  return 0;
}
