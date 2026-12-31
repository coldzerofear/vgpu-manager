/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cuda.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_utils.h"

#define CAPTURE_BYTES (16UL << 20)
#ifdef CUDA_API_PER_THREAD_DEFAULT_STREAM
#define PTDS_STREAM NULL
#else
#define PTDS_STREAM CU_STREAM_PER_THREAD
#endif
#define REQUIRE(expr) do { \
  if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); exit(1); } \
} while (0)
#define CUDA(call) do { \
  CUresult result = (call); \
  if (result != CUDA_SUCCESS) { \
    fprintf(stderr, "line %d: %s returned %d\n", __LINE__, #call, result); exit(1); \
  } \
} while (0)

typedef struct {
  CUcontext ctx;
  CUstream stream;
  CUgraph graph;
  pthread_barrier_t ready;
  pthread_barrier_t release;
  int leave;
  int cancel;
} capture_t;

static void *capture(void *arg) {
  capture_t *c = arg;
  CUdeviceptr ptr;
  CUDA(cuCtxSetCurrent(c->ctx));
#if CUDA_VERSION >= 12030
  if (c->graph != NULL) {
    CUDA(cuStreamBeginCaptureToGraph(c->stream, c->graph, NULL, NULL, 0,
                                     CU_STREAM_CAPTURE_MODE_RELAXED));
  } else
#endif
  {
    CUDA(cuStreamBeginCapture(c->stream, CU_STREAM_CAPTURE_MODE_RELAXED));
  }
  CUDA(cuMemAllocAsync(&ptr, CAPTURE_BYTES, c->stream));
  pthread_barrier_wait(&c->ready);
  pthread_barrier_wait(&c->release);
  pthread_testcancel();
  if (!c->leave) {
    CUgraph graph = NULL;
    CUDA(cuMemFreeAsync(ptr, c->stream));
    CUDA(cuStreamEndCapture(c->stream, &graph));
    CUDA(cuGraphDestroy(graph));
  }
  return NULL;
}

static pthread_t start(capture_t *c) {
  pthread_t thread;
  REQUIRE(pthread_barrier_init(&c->ready, NULL, 2) == 0);
  REQUIRE(pthread_barrier_init(&c->release, NULL, 2) == 0);
  REQUIRE(pthread_create(&thread, NULL, capture, c) == 0);
  pthread_barrier_wait(&c->ready);
  return thread;
}

static void finish(capture_t *c, pthread_t thread) {
  if (c->cancel) REQUIRE(pthread_cancel(thread) == 0);
  pthread_barrier_wait(&c->release);
  void *status = NULL;
  REQUIRE(pthread_join(thread, &status) == 0);
  REQUIRE(status == (c->cancel ? PTHREAD_CANCELED : NULL));
  REQUIRE(pthread_barrier_destroy(&c->release) == 0);
  REQUIRE(pthread_barrier_destroy(&c->ready) == 0);
}

static size_t available(void) {
  size_t bytes, total;
  CUDA(cuMemGetInfo(&bytes, &total));
  return bytes;
}

int main(int argc, char **argv) {
  REQUIRE(argc == 2);
  int limited = strcmp(argv[1], "limited") == 0;
  REQUIRE(limited || strcmp(argv[1], "native") == 0);
  CUdevice dev;
  CUcontext ctx;
  CUstream explicit_stream;
  CUDA(cuInit(0));
  CUDA(cuDeviceGet(&dev, 0));
  CUDA(CUCTX_CREATE(&ctx, 0, dev));
  CUDA(cuStreamCreate(&explicit_stream, CU_STREAM_NON_BLOCKING));
  size_t baseline = available();

  capture_t explicit_capture = {.ctx = ctx, .stream = explicit_stream, .leave = 1};
  pthread_t explicit_thread = start(&explicit_capture);
  finish(&explicit_capture, explicit_thread);
  CUstreamCaptureStatus status;
  CUDA(cuStreamIsCapturing(explicit_stream, &status));
  REQUIRE(status == CU_STREAM_CAPTURE_STATUS_ACTIVE);

  capture_t live = {.ctx = ctx, .stream = PTDS_STREAM};
  pthread_t live_thread = start(&live);
  for (int cancel = 0; cancel <= 1; cancel++) {
    capture_t exiting = {.ctx = ctx, .stream = PTDS_STREAM, .leave = 1, .cancel = cancel};
    pthread_t thread = start(&exiting);
    size_t before = available();
    CUdeviceptr retry = 0;
    size_t request = before + CAPTURE_BYTES / 2;
    if (limited) REQUIRE(cuMemAlloc(&retry, request) == CUDA_ERROR_OUT_OF_MEMORY);
    finish(&exiting, thread);
    size_t after = available();
    printf("cancel=%d available: baseline=%zu active=%zu joined=%zu\n", cancel, baseline, before, after);
    if (limited) {
      REQUIRE(baseline - before == 3 * CAPTURE_BYTES);
      REQUIRE(baseline - after == 2 * CAPTURE_BYTES);
      CUDA(cuMemAlloc(&retry, request));
      CUDA(cuMemFree(retry));
    }
  }
  finish(&live, live_thread);
  CUgraph graph = NULL;
  CUDA(cuStreamEndCapture(explicit_stream, &graph));
  CUDA(cuGraphDestroy(graph));
  CUDA(cuStreamDestroy(explicit_stream));
  if (limited) REQUIRE(available() == baseline);

#if CUDA_VERSION >= 12030
  CUDA(cuGraphCreate(&graph, 0));
  capture_t supplied = {.ctx = ctx, .stream = PTDS_STREAM, .graph = graph, .leave = 1};
  pthread_t supplied_thread = start(&supplied);
  size_t before = available();
  finish(&supplied, supplied_thread);
  size_t after = available();
  printf("capture-to-graph available: active=%zu joined=%zu\n", before, after);
  if (limited) {
    REQUIRE(baseline - before == CAPTURE_BYTES);
    REQUIRE(after == baseline);
  }
  CUresult destroy = cuGraphDestroy(graph);
  printf("capture-to-graph destroy result=%d\n", destroy);
  REQUIRE(destroy == CUDA_SUCCESS || destroy == CUDA_ERROR_INVALID_VALUE);
  if (limited) REQUIRE(available() == baseline);
#else
  puts("SKIP: CaptureToGraph requires CUDA 12.3 headers");
#endif
  CUDA(cuCtxDestroy(ctx));
  return 0;
}
