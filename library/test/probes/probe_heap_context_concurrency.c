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
#include <unistd.h>
#include "test_utils.h"

#define MIB ((size_t)1 << 20)
#define BACKING (514 * MIB)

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
  CHECK_DRV_API(CUCTX_CREATE(&work->context, 0, 0));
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

static int submit(worker_t *work) {
  if (work->graph) {
    CHECK_DRV_API(cuGraphInstantiateWithFlags(&work->exec, work->graph, 0));
  } else {
    size_t bytes = 64;
    void *params[] = {&work->output, &bytes};
    CHECK_DRV_API(cuLaunchKernel(work->kernel, 1, 1, 1, 1, 1, 1, 0, NULL, params, NULL));
  }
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

int main(int argc, char **argv) {
  if (argc != 5 || (strcmp(argv[3], "direct") && strcmp(argv[3], "graph")) ||
      (strcmp(argv[4], "one") && strcmp(argv[4], "both") && strcmp(argv[4], "loss"))) {
    fprintf(stderr, "usage: %s cubin GPU-uuid direct|graph one|both|loss\n", argv[0]);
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
