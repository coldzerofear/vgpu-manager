/*
 * Graph-memory admission at upload / launch (window B).
 *
 * A graph's allocations are mapped from the device's graph pool inside
 * cuGraphUpload / cuGraphLaunch (or an instantiation with
 * CUDA_GRAPH_INSTANTIATE_FLAG_UPLOAD); until then neither NVML nor the ledger
 * holds them. So an allocation made after the capture ended could take the
 * headroom the graph needs, and the launch would map past the limit. The hooks
 * check the pool's growth (alloc-node total minus what the pool already
 * reserves) against the limit at that moment and refuse with
 * CUDA_ERROR_OUT_OF_MEMORY when it does not fit.
 *
 *   [A] launch: refused while the headroom is taken, accepted once it is freed
 *   [B] a replay of a graph whose pool is already mapped is never refused
 *   [C] cuGraphUpload: refused / accepted the same way
 *   [D] cuGraphInstantiateWithParams with the UPLOAD flag: refused / accepted
 *   [E] a hand-built graph's alloc node: launch refused / accepted
 *   [F] a larger graph after a smaller one: only the pool's growth is checked
 *   [G] after a trim returns the pool's pages, a launched exec is checked again
 *   [H] a graph allocating on two devices is checked on each (needs 2 GPUs)
 *   [I] graphs past what a fixed table of 256 held are still checked
 *   [J] graphs stay checked in a process cycling contexts and execs
 *   [K] a cuGraphExecUpdate under another context leaves the exec's record with its own
 *   [L] an idle pool counts for what is captured next, and only as far as it goes
 *   [M] temporaries reused inside a graph are not checked as their sum
 *   [N] what one capture already charged counts as held by the pool too
 *       ([L] and [N] run in each capture mode: global, thread-local, relaxed)
 *   [O] blocks a graph leaves allocated are not lent out again until freed
 *   [P] the pool memory of a graph still running on another stream is not either
 *   [Q] parallel branches of one graph do not reuse each other's blocks, with more than
 *       64 free nodes too
 *   [R] none of it disturbs another thread's capture in global mode
 *   [S] nor when that thread begins captures while launches go on: the check and the
 *       event calls must not straddle the beginning of a capture
 *   [T] the first launch after an idle gap, waiting for its stream (SM limit under 100),
 *       holds neither a capture beginning nor other launches off
 *   [U] with a thread blocked enqueuing on a full stream, a capture beginning and a
 *       launch whose event has to be made hold other launches off neither: the driver
 *       makes those two wait until the stream drains, and what drains it may be one of
 *       those other launches
 *   [V] a launch counts as running from its admission on: another stream's launch made
 *       while the first is still in the driver, its memory mapped, is not lent it
 *   [W] the per-thread default stream counts as a stream of its own per thread
 *   [X] a synchronize of the stream, or of its context, settles what it waited for: the
 *       stream stops holding on to the largest graph it ran
 *   [Y] graphs running on more streams than a fixed table of 32 held are all counted
 *   [Z] a launch on a stream of a context that is not the current one is counted, and so
 *       is a graph's pool memory on its second device (needs 2 GPUs)
 *   [AA] a completed graph free survives destruction of the context that submitted it
 *
 * Each case trims the graph pool first so it starts with nothing reserved.
 * Built twice (_ptsz variant) so the per-thread-default-stream hooks are
 * covered too.
 *
 * Run:
 *   LD_PRELOAD=<build>/libvgpu-control.so CUDA_MEM_LIMIT=4096m ./test_graph_mem_admission
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cuda.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "test_utils.h"

#define MIB(x) ((double)(x) / (1024.0 * 1024.0))

static CUdevice g_dev;
static CUstream g_stream;
static CUstreamCaptureMode g_mode = CU_STREAM_CAPTURE_MODE_RELAXED;

static int preloaded(void) {
  const char *p = getenv("LD_PRELOAD");
  return p != NULL && strstr(p, "libvgpu-control") != NULL;
}

static void describe(const char *label, CUresult res) {
  const char *name = NULL;
  if (cuGetErrorName(res, &name) != CUDA_SUCCESS || name == NULL) name = "?";
  printf("  %-48s -> %d (%s)\n", label, (int)res, name);
}

static size_t headroom(void) {
  size_t freeb = 0, total = 0;
  if (cuMemGetInfo(&freeb, &total) != CUDA_SUCCESS) return 0;
  return freeb;
}

static size_t pool_reserved(void) {
  cuuint64_t v = 0;
  cuDeviceGetGraphMemAttribute(g_dev, CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT, &v);
  return (size_t)v;
}

static void trim_pool(void) {
  cuCtxSynchronize();
  cuDeviceGraphMemTrim(g_dev);
}

/* A captured graph that allocates `bytes`, touches it, and frees it. */
static CUgraph capture_alloc_graph(size_t bytes, CUdeviceptr output, CUfunction kernel) {
  CUgraph g = NULL;
  CUdeviceptr d = 0;
  if (cuStreamBeginCapture(g_stream, g_mode) != CUDA_SUCCESS) return NULL;
  CUresult a = cuMemAllocAsync(&d, bytes, g_stream);
  if (a == CUDA_SUCCESS) {
    void *args[] = {&d};
    if (cuMemsetD8Async(d, 1, bytes, g_stream) != CUDA_SUCCESS ||
        (kernel && cuLaunchKernel(kernel, 1, 1, 1, 1, 1, 1, 0, g_stream, args, NULL) != CUDA_SUCCESS) ||
        (output && cuMemcpyDtoDAsync(output, d, 1, g_stream) != CUDA_SUCCESS) ||
        cuMemFreeAsync(d, g_stream) != CUDA_SUCCESS) {
      cuStreamEndCapture(g_stream, &g);
      if (g != NULL) cuGraphDestroy(g);
      return NULL;
    }
  }
  cuStreamEndCapture(g_stream, &g);
  if (a != CUDA_SUCCESS) {
    describe("cuMemAllocAsync (in capture)", a);
    if (g != NULL) cuGraphDestroy(g);
    return NULL;
  }
  return g;
}

static CUgraph captured_graph(size_t bytes) {
  return capture_alloc_graph(bytes, 0, NULL);
}

/* Take all of the headroom but `leave` bytes. Returns the filler (0 if none). */
static CUdeviceptr fill_leaving(size_t leave) {
  size_t room = headroom();
  if (room <= leave) return 0;
  CUdeviceptr d = 0;
  if (cuMemAlloc(&d, room - leave) != CUDA_SUCCESS) return 0;
  return d;
}

/* --------------------------------------------------------------------- [A] */
static int launch_admission(void) {
  trim_pool();
  size_t need = headroom() / 3;
  CUgraph g = captured_graph(need);
  if (g == NULL) return 1;
  CUgraphExec ex = NULL;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&ex, g, 0));
  cuGraphDestroy(g);

  int failed = 0;
  CUdeviceptr filler = fill_leaving(need / 2);
  printf("  graph needs %.0f MiB; %.0f MiB left after the filler\n", MIB(need), MIB(headroom()));
  CUresult r = cuGraphLaunch(ex, g_stream);
  cuStreamSynchronize(g_stream);
  describe("cuGraphLaunch (headroom taken)", r);
  if (r != CUDA_ERROR_OUT_OF_MEMORY) {
    printf("  FAIL: the launch mapped %.0f MiB past the limit\n", MIB(need));
    failed = 1;
  } else if (pool_reserved() != 0) {
    printf("  FAIL: a refused launch still mapped %.0f MiB\n", MIB(pool_reserved()));
    failed = 1;
  }
  if (filler) cuMemFree(filler);
  r = cuGraphLaunch(ex, g_stream);
  cuStreamSynchronize(g_stream);
  describe("cuGraphLaunch (headroom freed)", r);
  if (r != CUDA_SUCCESS) failed = 1;
  cuGraphExecDestroy(ex);
  return failed;
}

/* --------------------------------------------------------------------- [B] */
static int steady_replay_not_refused(void) {
  trim_pool();
  size_t need = headroom() / 3;
  CUgraph g = captured_graph(need);
  if (g == NULL) return 1;
  CUgraphExec ex = NULL;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&ex, g, 0));
  cuGraphDestroy(g);
  CUresult r = cuGraphLaunch(ex, g_stream);
  cuStreamSynchronize(g_stream);
  if (r != CUDA_SUCCESS) { describe("cuGraphLaunch (first)", r); cuGraphExecDestroy(ex); return 1; }

  /* The pool now holds the graph's pages and NVML counts them, so taking the
   * rest of the headroom must not make a replay look like new memory. */
  CUdeviceptr filler = fill_leaving(0);
  int failed = 0;
  for (int i = 0; i < 50 && !failed; i++) {
    r = cuGraphLaunch(ex, g_stream);
    if (r != CUDA_SUCCESS) {
      describe("cuGraphLaunch (replay, pool already mapped)", r);
      printf("  FAIL: replay %d refused although it maps nothing new\n", i);
      failed = 1;
    }
  }
  cuStreamSynchronize(g_stream);
  if (!failed) printf("  50 replays with the headroom otherwise exhausted: all accepted\n");
  if (filler) cuMemFree(filler);
  cuGraphExecDestroy(ex);
  return failed;
}

/* --------------------------------------------------------------------- [C] */
static int upload_admission(void) {
  trim_pool();
  size_t need = headroom() / 3;
  CUgraph g = captured_graph(need);
  if (g == NULL) return 1;
  CUgraphExec ex = NULL;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&ex, g, 0));
  cuGraphDestroy(g);

  int failed = 0;
  CUdeviceptr filler = fill_leaving(need / 2);
  CUresult r = cuGraphUpload(ex, g_stream);
  cuStreamSynchronize(g_stream);
  describe("cuGraphUpload (headroom taken)", r);
  if (r != CUDA_ERROR_OUT_OF_MEMORY || pool_reserved() != 0) {
    printf("  FAIL: the upload was not refused (pool %.0f MiB)\n", MIB(pool_reserved()));
    failed = 1;
  }
  if (filler) cuMemFree(filler);
  r = cuGraphUpload(ex, g_stream);
  cuStreamSynchronize(g_stream);
  describe("cuGraphUpload (headroom freed)", r);
  if (r != CUDA_SUCCESS || pool_reserved() < need) failed = 1;
  cuGraphExecDestroy(ex);
  return failed;
}

/* --------------------------------------------------------------------- [D] */
static int instantiate_upload_admission(void) {
  trim_pool();
  CUdeviceptr output;
  unsigned char value = 0;
  CHECK_DRV_API(cuMemAlloc(&output, 1));
  CHECK_DRV_API(cuMemsetD8(output, 0xa5, 1));
  size_t need = headroom() / 3;
  CUgraph g = capture_alloc_graph(need, output, NULL);
  if (g == NULL) {
    CHECK_DRV_API(cuMemFree(output));
    return 1;
  }

  CUDA_GRAPH_INSTANTIATE_PARAMS p;
  memset(&p, 0, sizeof(p));
  p.flags = CUDA_GRAPH_INSTANTIATE_FLAG_UPLOAD;
  p.hUploadStream = g_stream;

  int failed = 0;
  CUdeviceptr filler = fill_leaving(need / 2);
  size_t room = headroom();
  CUgraphExec ex = (CUgraphExec)&p;
  CUresult r = cuGraphInstantiateWithParams(&ex, g, &p);
  CHECK_DRV_API(cuStreamSynchronize(g_stream));
  CHECK_DRV_API(cuMemcpyDtoH(&value, output, 1));
  describe("InstantiateWithParams+UPLOAD (headroom taken)", r);
  if (!filler || r != CUDA_ERROR_OUT_OF_MEMORY || ex != NULL ||
      pool_reserved() != 0 || headroom() != room || value != 0xa5) {
    printf("  FAIL: instantiate-with-upload refusal changed exec, pool or headroom "
           "(exec %p, pool %.0f MiB, room %.0f / %.0f MiB)\n",
           (void *)ex, MIB(pool_reserved()), MIB(headroom()), MIB(room));
    failed = 1;
    if (r == CUDA_SUCCESS && ex != NULL && ex != (CUgraphExec)&p) cuGraphExecDestroy(ex);
  }
  if (r == CUDA_ERROR_OUT_OF_MEMORY && p.result_out != CUDA_GRAPH_INSTANTIATE_ERROR) {
    printf("  FAIL: refused, but result_out says %d\n", (int)p.result_out);
    failed = 1;
  }
  p.result_out = CUDA_GRAPH_INSTANTIATE_SUCCESS;
  if (filler) cuMemFree(filler);
  ex = NULL;
  r = cuGraphInstantiateWithParams(&ex, g, &p);
  CHECK_DRV_API(cuStreamSynchronize(g_stream));
  describe("InstantiateWithParams+UPLOAD (headroom freed)", r);
  if (r != CUDA_SUCCESS || ex == NULL || pool_reserved() < need) failed = 1;
  if (r == CUDA_SUCCESS && ex != NULL) {
    CHECK_DRV_API(cuGraphLaunch(ex, g_stream));
    CHECK_DRV_API(cuStreamSynchronize(g_stream));
    CHECK_DRV_API(cuMemcpyDtoH(&value, output, 1));
    if (value != 1) failed = 1;
    CHECK_DRV_API(cuGraphExecDestroy(ex));
  }
  CHECK_DRV_API(cuGraphDestroy(g));
  CHECK_DRV_API(cuMemFree(output));
  trim_pool();
  if (pool_reserved() != 0) failed = 1;
  return failed;
}

enum mixed_entry { MIXED_LAUNCH, MIXED_UPLOAD, MIXED_INSTANTIATE_UPLOAD };

static CUresult mixed_admit(enum mixed_entry entry, CUgraph graph, CUgraphExec *exec,
                            CUDA_GRAPH_INSTANTIATE_PARAMS *params) {
  switch (entry) {
    case MIXED_LAUNCH: return cuGraphLaunch(*exec, g_stream);
    case MIXED_UPLOAD: return cuGraphUpload(*exec, g_stream);
    case MIXED_INSTANTIATE_UPLOAD: return cuGraphInstantiateWithParams(exec, graph, params);
  }
  return CUDA_ERROR_INVALID_VALUE;
}

/* The kernel changes the memset value, and memcpy publishes it only on replay. */
static int mixed_admission_case(enum mixed_entry entry, CUfunction kernel, CUdeviceptr output) {
  trim_pool();
  CHECK_DRV_API(cuMemsetD8(output, 0xa5, 1));
  CHECK_DRV_API(cuCtxSynchronize());
  size_t need = headroom() / 3;
  CUgraph graph = capture_alloc_graph(need, output, kernel);
  if (graph == NULL) return 1;

  CUDA_GRAPH_INSTANTIATE_PARAMS params = {
      .flags = CUDA_GRAPH_INSTANTIATE_FLAG_UPLOAD, .hUploadStream = g_stream};
  CUgraphExec sentinel = (CUgraphExec)&params;
  CUgraphExec exec = NULL;
  if (entry != MIXED_INSTANTIATE_UPLOAD && cuGraphInstantiateWithFlags(&exec, graph, 0) != CUDA_SUCCESS) {
    cuGraphDestroy(graph);
    return 1;
  }
  CUgraphExec original = exec;
  if (entry == MIXED_INSTANTIATE_UPLOAD) exec = sentinel;
  CUdeviceptr filler = fill_leaving(need / 2);
  size_t room = headroom();
  size_t reserved = pool_reserved();
  unsigned char value = 0;
  CUresult r = mixed_admit(entry, graph, &exec, &params);
  describe("mixed graph (headroom taken)", r);
  CHECK_DRV_API(cuStreamSynchronize(g_stream));
  CHECK_DRV_API(cuMemcpyDtoH(&value, output, 1));
  size_t rejected_room = headroom();
  size_t rejected_pool = pool_reserved();
  printf("  rejection: room %zu -> %zu, pool %zu -> %zu, output %#x\n",
         room, rejected_room, reserved, rejected_pool, (unsigned int)value);
  int failed = !filler || r != CUDA_ERROR_OUT_OF_MEMORY || reserved != 0 ||
               rejected_pool != reserved || rejected_room != room || value != 0xa5;
  if (filler) CHECK_DRV_API(cuMemFree(filler));
  if (entry == MIXED_INSTANTIATE_UPLOAD) {
    failed |= exec != NULL || params.result_out != CUDA_GRAPH_INSTANTIATE_ERROR;
    if (r == CUDA_SUCCESS && exec != NULL && exec != sentinel) CHECK_DRV_API(cuGraphExecDestroy(exec));
    exec = NULL;
    params.result_out = CUDA_GRAPH_INSTANTIATE_SUCCESS;
  } else {
    failed |= exec != original;
  }

  r = mixed_admit(entry, graph, &exec, &params);
  describe("mixed graph (headroom freed)", r);
  if (r == CUDA_SUCCESS && exec != NULL) {
    CHECK_DRV_API(cuStreamSynchronize(g_stream));
    if (entry != MIXED_LAUNCH) {
      CHECK_DRV_API(cuMemcpyDtoH(&value, output, 1));
      failed |= value != 0xa5 || pool_reserved() < need;
      CHECK_DRV_API(cuGraphLaunch(exec, g_stream));
      CHECK_DRV_API(cuStreamSynchronize(g_stream));
    }
    CHECK_DRV_API(cuMemcpyDtoH(&value, output, 1));
    printf("  replay output: %u (expected 73)\n", (unsigned int)value);
    failed |= value != 73;
  } else {
    failed = 1;
  }
  if (exec != NULL && exec != sentinel) CHECK_DRV_API(cuGraphExecDestroy(exec));
  CHECK_DRV_API(cuGraphDestroy(graph));
  trim_pool();
  printf("  reserved after destroy and trim: %zu\n", pool_reserved());
  return failed || pool_reserved() != 0;
}

static int mixed_graph_admission(void) {
  static const char ptx[] =
      ".version 6.0\n.target sm_30\n.address_size 64\n"
      ".visible .entry mixed_write(.param .u64 data) {\n"
      " .reg .u64 p; .reg .u32 v; ld.param.u64 p, [data];\n"
      " ld.global.u8 v, [p]; add.u32 v, v, 72; st.global.u8 [p], v; ret; }\n";
  CUmodule module;
  CUfunction kernel;
  CUdeviceptr output;
  CHECK_DRV_API(cuModuleLoadData(&module, ptx));
  CHECK_DRV_API(cuModuleGetFunction(&kernel, module, "mixed_write"));
  CHECK_DRV_API(cuMemAlloc(&output, 1));
  puts("  mixed entry: launch");
  int failed = mixed_admission_case(MIXED_LAUNCH, kernel, output);
  puts("  mixed entry: upload");
  failed |= mixed_admission_case(MIXED_UPLOAD, kernel, output);
  puts("  mixed entry: instantiate with UPLOAD");
  failed |= mixed_admission_case(MIXED_INSTANTIATE_UPLOAD, kernel, output);
  CHECK_DRV_API(cuMemFree(output));
  CHECK_DRV_API(cuModuleUnload(module));
  return failed;
}

/* --------------------------------------------------------------------- [E] */
static int hand_built_admission(void) {
  trim_pool();
  size_t need = headroom() / 3;
  CUgraph g = NULL;
  CHECK_DRV_API(cuGraphCreate(&g, 0));
  CUDA_MEM_ALLOC_NODE_PARAMS ap;
  memset(&ap, 0, sizeof(ap));
  ap.poolProps.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
  ap.poolProps.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  ap.poolProps.location.id = g_dev;
  ap.bytesize = need;
  CUgraphNode an = NULL, fn = NULL;
  CHECK_DRV_API(cuGraphAddMemAllocNode(&an, g, NULL, 0, &ap));
  CHECK_DRV_API(cuGraphAddMemFreeNode(&fn, g, &an, 1, ap.dptr));
  CUgraphExec ex = NULL;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&ex, g, 0));
  cuGraphDestroy(g);

  int failed = 0;
  CUdeviceptr filler = fill_leaving(need / 2);
  CUresult r = cuGraphLaunch(ex, g_stream);
  cuStreamSynchronize(g_stream);
  describe("cuGraphLaunch (hand-built, headroom taken)", r);
  if (r != CUDA_ERROR_OUT_OF_MEMORY) failed = 1;
  if (filler) cuMemFree(filler);
  r = cuGraphLaunch(ex, g_stream);
  cuStreamSynchronize(g_stream);
  describe("cuGraphLaunch (hand-built, headroom freed)", r);
  if (r != CUDA_SUCCESS) failed = 1;
  cuGraphExecDestroy(ex);
  return failed;
}

/* --------------------------------------------------------------------- [F] */
static int growth_only(void) {
  trim_pool();
  size_t small = headroom() / 6;
  CUgraph gs = captured_graph(small), gb = captured_graph(small * 2);
  if (gs == NULL || gb == NULL) return 1;
  CUgraphExec es = NULL, eb = NULL;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&es, gs, 0));
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&eb, gb, 0));
  cuGraphDestroy(gs);
  cuGraphDestroy(gb);
  CHECK_DRV_API(cuGraphLaunch(es, g_stream));
  cuStreamSynchronize(g_stream);

  /* The pool holds `small`; the bigger graph grows it by another `small`.
   * Leaving 1.5 x small must admit it (growth fits), leaving 0.5 x small must
   * not. Checking the full 2 x small need instead would refuse both. */
  int failed = 0;
  CUdeviceptr filler = fill_leaving(small + small / 2);
  CUresult r = cuGraphLaunch(eb, g_stream);
  cuStreamSynchronize(g_stream);
  describe("cuGraphLaunch (2x graph, growth fits)", r);
  if (r != CUDA_SUCCESS) failed = 1;
  if (filler) cuMemFree(filler);

  trim_pool();
  CHECK_DRV_API(cuGraphLaunch(es, g_stream));
  cuStreamSynchronize(g_stream);
  filler = fill_leaving(small / 2);
  r = cuGraphLaunch(eb, g_stream);
  cuStreamSynchronize(g_stream);
  describe("cuGraphLaunch (2x graph, growth does not fit)", r);
  if (r != CUDA_ERROR_OUT_OF_MEMORY) failed = 1;
  if (filler) cuMemFree(filler);
  cuGraphExecDestroy(es);
  cuGraphExecDestroy(eb);
  return failed;
}

/* --------------------------------------------------------------------- [G] */
/* Once a trim has returned the pool's pages, the next launch of an exec that
 * already ran maps them anew, so it has to pass the check again. */
static int trim_rechecks(void) {
  trim_pool();
  size_t need = headroom() / 3;
  CUgraph g = captured_graph(need);
  if (g == NULL) return 1;
  CUgraphExec ex = NULL;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&ex, g, 0));
  cuGraphDestroy(g);
  int failed = 0;
  CUresult r = cuGraphLaunch(ex, g_stream);
  cuStreamSynchronize(g_stream);
  describe("cuGraphLaunch (first, fits)", r);
  if (r != CUDA_SUCCESS) failed = 1;

  trim_pool();
  printf("  pool after trim: %.0f MiB\n", MIB(pool_reserved()));
  CUdeviceptr filler = fill_leaving(need / 2);
  r = cuGraphLaunch(ex, g_stream);
  cuStreamSynchronize(g_stream);
  describe("cuGraphLaunch (after trim, headroom taken)", r);
  if (r != CUDA_ERROR_OUT_OF_MEMORY) {
    printf("  FAIL: after the trim the launch mapped %.0f MiB past the limit\n", MIB(pool_reserved()));
    failed = 1;
  }
  if (filler) cuMemFree(filler);
  r = cuGraphLaunch(ex, g_stream);
  cuStreamSynchronize(g_stream);
  describe("cuGraphLaunch (after trim, headroom freed)", r);
  if (r != CUDA_SUCCESS) failed = 1;
  cuGraphExecDestroy(ex);
  return failed;
}

/* --------------------------------------------------------------------- [H] */
/* A graph allocating on two devices is checked on each of them: submission is
 * refused while either device's headroom is taken -- including the device
 * that is not the current context's -- and accepted once freed. Never more
 * than one device lock is held, so it cannot deadlock. Needs two devices. */
static CUresult launch_and_wait(CUgraphExec ex) {
  CUresult r = cuGraphLaunch(ex, g_stream);
  cuStreamSynchronize(g_stream);
  return r;
}

static CUresult submit_two_device_graph(CUgraphExec ex, int upload) {
  CUresult r = upload ? cuGraphUpload(ex, g_stream) : cuGraphLaunch(ex, g_stream);
  return r == CUDA_SUCCESS ? cuStreamSynchronize(g_stream) : r;
}

static int multi_device_operation(int upload) {
  int count = 0;
  cuDeviceGetCount(&count);
  if (count < 2) { printf("  SKIP (needs 2 devices, have %d)\n", count); return -1; }
  CUdevice other;
  CHECK_DRV_API(cuDeviceGet(&other, g_dev == 0 ? 1 : 0));
  CUcontext octx = NULL;
  CHECK_DRV_API(cuDevicePrimaryCtxRetain(&octx, other));
  trim_pool();
  cuDeviceGraphMemTrim(other);
  size_t need = headroom() / 3;
  CUgraph g = NULL;
  CHECK_DRV_API(cuGraphCreate(&g, 0));
  CUgraphNode prev = NULL;
  CUdevice devs[2] = {g_dev, other};
  for (int i = 0; i < 2; i++) {
    CUDA_MEM_ALLOC_NODE_PARAMS ap;
    memset(&ap, 0, sizeof(ap));
    ap.poolProps.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
    ap.poolProps.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
    ap.poolProps.location.id = devs[i];
    ap.bytesize = need;
    CUgraphNode an = NULL, fn = NULL;
    CHECK_DRV_API(cuGraphAddMemAllocNode(&an, g, prev ? &prev : NULL, prev ? 1 : 0, &ap));
    CHECK_DRV_API(cuGraphAddMemFreeNode(&fn, g, &an, 1, ap.dptr));
    prev = fn;
  }
  CUgraphExec ex = NULL;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&ex, g, 0));
  cuGraphDestroy(g);

  int failed = 0;
  /* Current device full. */
  CUdeviceptr filler = fill_leaving(need / 2);
  failed |= !filler || headroom() >= need;
  CUresult r = submit_two_device_graph(ex, upload);
  describe(upload ? "cuGraphUpload (current device's headroom taken)" :
                    "cuGraphLaunch (current device's headroom taken)", r);
  if (r != CUDA_ERROR_OUT_OF_MEMORY) failed = 1;
  if (filler) cuMemFree(filler);
  /* The other device full: checked by the allocations' location, not by the
   * current context. */
  CHECK_DRV_API(cuCtxPushCurrent(octx));
  filler = fill_leaving(need / 2);
  failed |= !filler || headroom() >= need;
  CUcontext popped = NULL;
  CHECK_DRV_API(cuCtxPopCurrent(&popped));
  r = submit_two_device_graph(ex, upload);
  describe(upload ? "cuGraphUpload (other device's headroom taken)" :
                    "cuGraphLaunch (other device's headroom taken)", r);
  if (r != CUDA_ERROR_OUT_OF_MEMORY) failed = 1;
  if (filler) {
    CHECK_DRV_API(cuCtxPushCurrent(octx));
    cuMemFree(filler);
    CHECK_DRV_API(cuCtxPopCurrent(&popped));
  }
  r = submit_two_device_graph(ex, upload);
  describe(upload ? "cuGraphUpload (both freed)" : "cuGraphLaunch (both freed)", r);
  if (r != CUDA_SUCCESS) failed = 1;
  cuGraphExecDestroy(ex);
  cuCtxSynchronize();
  cuDeviceGraphMemTrim(other);
  cuDevicePrimaryCtxRelease(other);
  return failed;
}

static int multi_device_checked(void) {
  int launch = multi_device_operation(0);
  if (launch < 0) return launch;
  int upload = multi_device_operation(1);
  if (launch == 0 && upload == 0) puts("dual graph launch and upload: PASS");
  return launch || upload;
}

/* A hand-built alloc-node graph's exec, with its graph gone. */
static CUgraphExec hand_exec_with_alloc_result(size_t bytes, CUresult *alloc_result) {
  if (alloc_result != NULL) *alloc_result = CUDA_SUCCESS;
  CUgraph g = NULL;
  if (cuGraphCreate(&g, 0) != CUDA_SUCCESS) return NULL;
  CUDA_MEM_ALLOC_NODE_PARAMS ap;
  memset(&ap, 0, sizeof(ap));
  ap.poolProps.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
  ap.poolProps.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  ap.poolProps.location.id = g_dev;
  ap.bytesize = bytes;
  CUgraphNode an = NULL, fn = NULL;
  CUgraphExec ex = NULL;
  CUresult alloc = cuGraphAddMemAllocNode(&an, g, NULL, 0, &ap);
  if (alloc_result != NULL) *alloc_result = alloc;
  if (alloc != CUDA_SUCCESS ||
      cuGraphAddMemFreeNode(&fn, g, &an, 1, ap.dptr) != CUDA_SUCCESS ||
      cuGraphInstantiateWithFlags(&ex, g, 0) != CUDA_SUCCESS) {
    ex = NULL;
  }
  cuGraphDestroy(g);
  return ex;
}

static CUgraphExec hand_exec(size_t bytes) {
  return hand_exec_with_alloc_result(bytes, NULL);
}

/* The big graph must be refused with the headroom taken, however many graphs
 * came before it. */
static int big_graph_is_refused(const char *what) {
  size_t need = headroom() / 3;
  CUgraphExec big = hand_exec(need);
  if (big == NULL) { printf("  FAIL: could not build the big graph\n"); return 1; }
  CUdeviceptr filler = fill_leaving(need / 2);
  CUresult r = cuGraphLaunch(big, g_stream);
  cuStreamSynchronize(g_stream);
  describe(what, r);
  int failed = r != CUDA_ERROR_OUT_OF_MEMORY;
  if (failed) printf("  FAIL: the graph was not checked\n");
  if (filler) cuMemFree(filler);
  cuGraphExecDestroy(big);
  return failed;
}

/* --------------------------------------------------------------------- [I] */
/* Past what a fixed table of 256 held, a graph went unthrottled and unchecked.
 * 300 because the driver itself refuses alloc nodes past a number that depends on the
 * card, about 1000 on a V100 and 600 on an RTX 3080, and fewer with big ones among them;
 * the growth of the table past its first size is exercised in
 * test/nogpu/test_slot_table.c. */
static int many_live_graphs(void) {
  enum { LIVE = 300 };
  trim_pool();
  static CUgraphExec ex[LIVE];
  int made = 0;
  CUresult alloc = CUDA_SUCCESS;
  for (int i = 0; i < LIVE; i++) {
    ex[i] = hand_exec_with_alloc_result(1 << 20, &alloc);
    if (ex[i] == NULL) break;
    made++;
  }
  printf("  %d live graphs\n", made);
  int failed = 0;
  if (made == LIVE) {
    failed += big_graph_is_refused("cuGraphLaunch (after them, headroom taken)");
    /* An early one still has its record. */
    CUresult r = cuGraphLaunch(ex[0], g_stream);
    cuStreamSynchronize(g_stream);
    describe("cuGraphLaunch (the first of them)", r);
    if (r != CUDA_SUCCESS) failed++;
  } else if (made > 0 && alloc == CUDA_ERROR_OUT_OF_MEMORY && headroom() >= (1U << 20)) {
    printf("  SKIP table growth: alloc-node capacity stopped at %d of %d live graphs\n", made, LIVE);
  } else {
    printf("  FAIL: graph setup stopped with allocation result %d\n", alloc);
    failed = 1;
  }
  for (int i = 0; i < made; i++) cuGraphExecDestroy(ex[i]);
  trim_pool();
  return failed;
}

/* --------------------------------------------------------------------- [J] */
/* Cycle contexts while keeping graph exec and context teardown explicit.
 * Releasing only the context can exhaust the driver's alloc-node capacity. */
static int context_teardown_frees_records(CUcontext main_ctx) {
  for (int i = 0; i < 300; i++) {
    CUcontext c = NULL;
    CHECK_DRV_API(CUCTX_CREATE(&c, 0, g_dev));
    CUgraphExec ex = hand_exec(1 << 20);
    if (ex == NULL) { printf("  FAIL: could not build a graph\n"); return 1; }
    CHECK_DRV_API(cuCtxDestroy(c));
    CHECK_DRV_API(cuCtxSetCurrent(main_ctx));
    CHECK_DRV_API(cuGraphExecDestroy(ex));
  }
  CHECK_DRV_API(cuCtxSetCurrent(main_ctx));
  trim_pool();
  return big_graph_is_refused("cuGraphLaunch (after 300 context lifetimes)");
}

/* --------------------------------------------------------------------- [K] */
/* The exec stays its context's when updated under another. Were the record moved, that
 * context going would take the record along, and the graph would go unchecked. */
static int update_keeps_owner(void) {
  trim_pool();
  size_t need = headroom() / 3;
  CUgraph g = captured_graph(need);
  if (g == NULL) { printf("  FAIL: could not build a graph\n"); return 1; }
  CUgraphExec ex = NULL;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&ex, g, 0));
  CUcontext x = NULL;
  CHECK_DRV_API(CUCTX_CREATE(&x, 0, g_dev));
  CUresult r = cuGraphExecUpdate(ex, g, NULL);
  describe("cuGraphExecUpdate (another context current)", r);
  CHECK_DRV_API(cuCtxDestroy(x));
  cuGraphDestroy(g);
  int failed = 0;
  if (r != CUDA_SUCCESS) {
    printf("  not run: this driver refuses the update\n");
  } else {
    CUdeviceptr filler = fill_leaving(need / 2);
    r = cuGraphLaunch(ex, g_stream);
    describe("cuGraphLaunch (headroom taken)", r);
    if (r != CUDA_ERROR_OUT_OF_MEMORY) {
      printf("  FAIL: the exec went unchecked after its update\n");
      failed = 1;
    }
    cuStreamSynchronize(g_stream);
    if (filler) cuMemFree(filler);
    r = launch_and_wait(ex);
    describe("cuGraphLaunch (freed)", r);
    if (r != CUDA_SUCCESS) failed = 1;
  }
  cuGraphExecDestroy(ex);
  trim_pool();
  return failed;
}

/* --------------------------------------------------------------------- [L] */
/* A graph bigger than half of the headroom, run, and the same again: the pool holds the
 * second, which used to be refused while being captured. What the pool cannot hold is
 * still refused, in the same capture and past what it has. */
static int idle_pool_counts(void) {
  trim_pool();
  size_t x = headroom() * 2 / 3;
  int failed = 0;
  CUgraph g = captured_graph(x);
  if (g == NULL) { printf("  FAIL: could not build the first graph\n"); return 1; }
  CUgraphExec first = NULL;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&first, g, 0));
  cuGraphDestroy(g);
  CUresult r = launch_and_wait(first);
  describe("cuGraphLaunch (first graph)", r);
  if (r != CUDA_SUCCESS) failed = 1;
  size_t pool = pool_reserved();

  g = captured_graph(x);
  if (g == NULL) {
    printf("  FAIL: refused while capturing what the idle pool holds\n");
    failed = 1;
  } else {
    CUgraphExec second = NULL;
    CHECK_DRV_API(cuGraphInstantiateWithFlags(&second, g, 0));
    cuGraphDestroy(g);
    r = launch_and_wait(second);
    describe("cuGraphLaunch (second graph)", r);
    if (r != CUDA_SUCCESS || pool_reserved() != pool) failed = 1;
    cuGraphExecDestroy(second);
  }
  CUgraphExec node = hand_exec(x);
  if (node == NULL) {
    printf("  FAIL: refused an alloc node the idle pool holds\n");
    failed = 1;
  } else {
    r = launch_and_wait(node);
    describe("cuGraphLaunch (hand-built graph)", r);
    if (r != CUDA_SUCCESS || pool_reserved() != pool) failed = 1;
    cuGraphExecDestroy(node);
  }

  /* Two at once in one capture: the pool holds one. */
  CUdeviceptr a = 0, b = 0;
  CUgraph two = NULL;
  CHECK_DRV_API(cuStreamBeginCapture(g_stream, g_mode));
  CUresult ra = cuMemAllocAsync(&a, x, g_stream);
  CUresult rb = cuMemAllocAsync(&b, x, g_stream);
  describe("capture: cuMemAllocAsync (the pool holds it)", ra);
  describe("capture: cuMemAllocAsync (it does not)", rb);
  if (ra == CUDA_SUCCESS) cuMemFreeAsync(a, g_stream);
  if (rb == CUDA_SUCCESS) cuMemFreeAsync(b, g_stream);
  cuStreamEndCapture(g_stream, &two);
  if (two != NULL) cuGraphDestroy(two);
  if (ra != CUDA_SUCCESS || rb != CUDA_ERROR_OUT_OF_MEMORY) {
    printf("  FAIL: expected the first to fit and the second to be refused\n");
    failed = 1;
  }

  /* Past the pool and the headroom together. */
  CUdeviceptr big = 0;
  CUgraph over = NULL;
  size_t past = pool + headroom() + (64u << 20);
  CHECK_DRV_API(cuStreamBeginCapture(g_stream, g_mode));
  r = cuMemAllocAsync(&big, past, g_stream);
  describe("capture: cuMemAllocAsync (past pool and headroom)", r);
  if (r == CUDA_SUCCESS) cuMemFreeAsync(big, g_stream);
  cuStreamEndCapture(g_stream, &over);
  if (over != NULL) cuGraphDestroy(over);
  if (r != CUDA_ERROR_OUT_OF_MEMORY) failed = 1;

  cuGraphExecDestroy(first);
  trim_pool();
  return failed;
}

/* --------------------------------------------------------------------- [M] */
/* A graph of sizes[n], each freed before the next allocation if chained, or all held. */
static CUgraphExec sized_graph(const size_t *sizes, int n, int chained) {
  CUgraph g = NULL;
  CUgraphNode prev = NULL;
  CUdeviceptr ptrs[32];
  CUgraphExec ex = NULL;
  if (cuGraphCreate(&g, 0) != CUDA_SUCCESS) return NULL;
  for (int i = 0; i < n; i++) {
    CUDA_MEM_ALLOC_NODE_PARAMS ap;
    memset(&ap, 0, sizeof(ap));
    ap.poolProps.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
    ap.poolProps.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
    ap.poolProps.location.id = g_dev;
    ap.bytesize = sizes[i];
    CUgraphNode an = NULL;
    if (cuGraphAddMemAllocNode(&an, g, prev ? &prev : NULL, prev ? 1 : 0, &ap) != CUDA_SUCCESS ||
        (chained && cuGraphAddMemFreeNode(&an, g, &an, 1, ap.dptr) != CUDA_SUCCESS)) {
      cuGraphDestroy(g);
      return NULL;
    }
    prev = an;
    ptrs[i] = ap.dptr;
  }
  for (int i = 0; !chained && i < n; i++) {
    CUgraphNode fn = NULL;
    if (cuGraphAddMemFreeNode(&fn, g, &prev, 1, ptrs[i]) != CUDA_SUCCESS) {
      cuGraphDestroy(g);
      return NULL;
    }
    prev = fn;
  }
  if (cuGraphInstantiateWithFlags(&ex, g, 0) != CUDA_SUCCESS) ex = NULL;
  cuGraphDestroy(g);
  return ex;
}

/* The launch's result, with what the pool came to if it went through. */
static CUresult launch_sized(const char *what, const size_t *sizes, int n, int chained, size_t *pool) {
  trim_pool();
  CUgraphExec ex = sized_graph(sizes, n, chained);
  if (ex == NULL) { printf("  %s: could not build\n", what); return CUDA_ERROR_UNKNOWN; }
  CUresult r = launch_and_wait(ex);
  *pool = pool_reserved();
  describe(what, r);
  printf("  pool %.0f MiB\n", MIB(*pool));
  cuGraphExecDestroy(ex);
  trim_pool();
  return r;
}

static int temporaries_are_reused(void) {
  trim_pool();
  size_t room = headroom();
  size_t b = room / 4;
  size_t same[8] = {b, b, b, b, b, b, b, b};   /* the sum is twice the headroom */
  size_t pool = 0;
  int failed = 0;
  if (launch_sized("cuGraphLaunch (8 in turn)", same, 8, 1, &pool) != CUDA_SUCCESS) {
    printf("  FAIL: checked as their sum\n");
    failed = 1;
  }
  if (pool >= 2 * b) { printf("  FAIL: expected about one block\n"); failed = 1; }

  /* Captured, the way an application's temporaries get there. */
  CUgraph g = NULL;
  CUresult bad = CUDA_SUCCESS;
  CHECK_DRV_API(cuStreamBeginCapture(g_stream, CU_STREAM_CAPTURE_MODE_RELAXED));
  for (int i = 0; i < 8 && bad == CUDA_SUCCESS; i++) {
    CUdeviceptr d = 0;
    bad = cuMemAllocAsync(&d, b, g_stream);
    if (bad == CUDA_SUCCESS) {
      cuMemsetD8Async(d, 1, b, g_stream);
      cuMemFreeAsync(d, g_stream);
    }
  }
  cuStreamEndCapture(g_stream, &g);
  describe("capture: 8 in turn", bad);
  if (bad != CUDA_SUCCESS || g == NULL) {
    failed = 1;
  } else {
    CUgraphExec ex = NULL;
    CHECK_DRV_API(cuGraphInstantiateWithFlags(&ex, g, 0));
    CUresult r = launch_and_wait(ex);
    describe("cuGraphLaunch (captured, 8 in turn)", r);
    if (r != CUDA_SUCCESS) {
      printf("  FAIL: checked as their sum\n");
      failed = 1;
    }
    cuGraphExecDestroy(ex);
  }
  if (g != NULL) cuGraphDestroy(g);

  /* These do need more than the headroom. */
  if (launch_sized("cuGraphLaunch (8 held at once)", same, 8, 0, &pool) != CUDA_ERROR_OUT_OF_MEMORY) {
    printf("  FAIL: a graph holding all of them must be refused\n");
    failed = 1;
  }
  size_t growing[3] = {room / 6, room / 3, room * 3 / 4};
  if (launch_sized("cuGraphLaunch (growing sizes)", growing, 3, 1, &pool) != CUDA_ERROR_OUT_OF_MEMORY) {
    printf("  FAIL: growing sizes take their sum, each fitting does not make it fit\n");
    failed = 1;
  }
  trim_pool();
  return failed;
}

/* --------------------------------------------------------------------- [N] */
/* A pool of two blocks holds two allocations of one capture: its charge for the first
 * is in the pool as well, and is not counted again for the second. */
static int capture_charges_in_pool(void) {
  trim_pool();
  size_t y = headroom() * 45 / 100;
  size_t both[2] = {y, y};
  CUgraphExec ex = sized_graph(both, 2, 0);
  if (ex == NULL) { printf("  FAIL: could not build the graph\n"); return 1; }
  CUresult r = launch_and_wait(ex);
  describe("cuGraphLaunch (two at once)", r);
  cuGraphExecDestroy(ex);
  int failed = r != CUDA_SUCCESS;
  CUdeviceptr a = 0, b = 0;
  CUgraph g = NULL;
  CHECK_DRV_API(cuStreamBeginCapture(g_stream, g_mode));
  CUresult ra = cuMemAllocAsync(&a, y, g_stream);
  CUresult rb = cuMemAllocAsync(&b, y, g_stream);
  describe("capture: first of two", ra);
  describe("capture: second of two", rb);
  if (ra == CUDA_SUCCESS) cuMemFreeAsync(a, g_stream);
  if (rb == CUDA_SUCCESS) cuMemFreeAsync(b, g_stream);
  cuStreamEndCapture(g_stream, &g);
  if (g != NULL) cuGraphDestroy(g);
  if (ra != CUDA_SUCCESS || rb != CUDA_SUCCESS) {
    printf("  FAIL: refused what the pool holds\n");
    failed = 1;
  }
  trim_pool();
  return failed;
}

/* --------------------------------------------------------------------- [O] */
/* A graph that allocates bytes and leaves the output allocated. */
static CUgraph output_graph(size_t bytes, CUdeviceptr *dptr) {
  CUgraph g = NULL;
  CUDA_MEM_ALLOC_NODE_PARAMS ap;
  memset(&ap, 0, sizeof(ap));
  ap.poolProps.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
  ap.poolProps.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  ap.poolProps.location.id = g_dev;
  ap.bytesize = bytes;
  CUgraphNode an = NULL;
  if (cuGraphCreate(&g, 0) != CUDA_SUCCESS) return NULL;
  if (cuGraphAddMemAllocNode(&an, g, NULL, 0, &ap) != CUDA_SUCCESS) {
    cuGraphDestroy(g);
    return NULL;
  }
  *dptr = ap.dptr;
  return g;
}

static CUgraphExec unfreed_graph(size_t bytes, unsigned long long flags, CUdeviceptr *dptr) {
  CUgraph g = output_graph(bytes, dptr);
  if (!g) return NULL;
  CUgraphExec ex = NULL;
  if (cuGraphInstantiateWithFlags(&ex, g, flags) != CUDA_SUCCESS) ex = NULL;
  cuGraphDestroy(g);
  return ex;
}

/* Output allocations are live only after replay. Check the pool independently
 * of the limited view: destroying an exec need not trim retained pages. */
enum upload_case { UPLOAD_ONLY, UPLOAD_UPDATE, UPLOAD_LAUNCH, UPLOAD_AGAIN };

static int upload_lifetime(int instantiate, enum upload_case scenario) {
  int launch = scenario == UPLOAD_LAUNCH || scenario == UPLOAD_AGAIN;
  const size_t bytes = 128UL << 20;
  trim_pool();
  size_t baseline = headroom();
  CUdeviceptr ptr = 0;
  CUgraph graph = output_graph(bytes, &ptr);
  if (!graph || !ptr || baseline < 3 * bytes) return 1;
  CUgraphExec exec = NULL, peer = NULL;
  if (instantiate) {
    CUDA_GRAPH_INSTANTIATE_PARAMS params = {0};
    params.flags = CUDA_GRAPH_INSTANTIATE_FLAG_UPLOAD;
    params.hUploadStream = g_stream;
    CHECK_DRV_API(cuGraphInstantiateWithParams(&exec, graph, &params));
  } else {
    CHECK_DRV_API(cuGraphInstantiateWithFlags(&exec, graph, 0));
    CHECK_DRV_API(cuGraphUpload(exec, g_stream));
  }
  CHECK_DRV_API(cuStreamSynchronize(g_stream));
  size_t uploaded = pool_reserved();
  int failed = uploaded < bytes;
  if (scenario == UPLOAD_UPDATE) {
    CUresult another = cuGraphInstantiateWithFlags(&peer, graph, 0);
    if (another == CUDA_SUCCESS) {
      CHECK_DRV_API(cuGraphUpload(peer, g_stream));
      CHECK_DRV_API(cuStreamSynchronize(g_stream));
      CHECK_DRV_API(cuGraphExecDestroy(peer));
    } else if (another == CUDA_ERROR_NOT_SUPPORTED) {
      puts("  SKIP: second exec of an allocation graph unsupported");
    } else {
      describe("second exec", another);
      return 1;
    }
    CHECK_DRV_API(cuGraphUpload(exec, g_stream));
    CHECK_DRV_API(cuStreamSynchronize(g_stream));
    CUgraphExecUpdateResultInfo info = {0};
    CHECK_DRV_API(cuGraphExecUpdate(exec, graph, &info));
    if (info.result != CU_GRAPH_EXEC_UPDATE_SUCCESS) return 1;
    CHECK_DRV_API(cuDeviceGraphMemTrim(g_dev));
    printf("  after update: pool=%.0f room=%.0f\n", MIB(pool_reserved()), MIB(headroom()));
    if (preloaded() && !pool_reserved() && headroom() != baseline) failed = 1;
  }
  if (launch) {
    CHECK_DRV_API(cuGraphLaunch(exec, g_stream));
    CHECK_DRV_API(cuStreamSynchronize(g_stream));
    CHECK_DRV_API(cuMemsetD8(ptr, 73, 1));
  }
  if (scenario == UPLOAD_AGAIN) {
    CHECK_DRV_API(cuGraphUpload(exec, g_stream));
    CHECK_DRV_API(cuStreamSynchronize(g_stream));
  }
  CHECK_DRV_API(cuGraphExecDestroy(exec));
  CHECK_DRV_API(cuGraphDestroy(graph));
  size_t retained = pool_reserved();
  CHECK_DRV_API(cuDeviceGraphMemTrim(g_dev));
  size_t trimmed = pool_reserved(), room = headroom();
  if (!room) failed = 1;
  CUdeviceptr request = 0;
  size_t tight = baseline - bytes / 2;
  if (launch) {
    unsigned char value = 0;
    CHECK_DRV_API(cuMemcpyDtoH(&value, ptr, 1));
    if (value != 73 || trimmed < bytes || (preloaded() && room + trimmed != baseline)) failed = 1;
    if (preloaded() && cuMemAlloc(&request, tight) != CUDA_ERROR_OUT_OF_MEMORY) {
      if (request) CHECK_DRV_API(cuMemFree(request));
      failed = 1;
    }
    CHECK_DRV_API(cuMemFree(ptr));
    CHECK_DRV_API(cuDeviceGraphMemTrim(g_dev));
  }
  size_t final = headroom();
  printf("upload params=%d scenario=%d pool=%.0f/%.0f/%.0f/%.0f room=%.0f/%.0f/%.0f\n",
         instantiate, scenario, MIB(uploaded), MIB(retained), MIB(trimmed), MIB(pool_reserved()),
         MIB(baseline), MIB(room), MIB(final));
  if (pool_reserved() || (preloaded() && final != baseline)) failed = 1;
  if (preloaded()) {
    CHECK_DRV_API(cuMemAlloc(&request, tight));
    CHECK_DRV_API(cuMemFree(request));
  }
  return failed;
}

/* A graph whose only node frees dptr, allocated by another graph. */
static CUgraphExec freeing_graph(CUdeviceptr dptr) {
  CUgraph g = NULL;
  CUgraphExec ex = NULL;
  CUgraphNode fn = NULL;
  if (cuGraphCreate(&g, 0) != CUDA_SUCCESS) return NULL;
  if (cuGraphAddMemFreeNode(&fn, g, NULL, 0, dptr) != CUDA_SUCCESS ||
      cuGraphInstantiateWithFlags(&ex, g, 0) != CUDA_SUCCESS) {
    ex = NULL;
  }
  cuGraphDestroy(g);
  return ex;
}

/* Frees a block that a failed expectation may have left unallocated: no early return. */
static void free_quietly(CUdeviceptr p) {
  if (p != 0) cuMemFree(p);
}

static int expect_launch(const char *what, CUgraphExec ex, CUresult want) {
  CUresult r = launch_and_wait(ex);
  describe(what, r);
  if (r != want) {
    printf("  FAIL: expected %d\n", (int)want);
    return 1;
  }
  return 0;
}

/* Each unfreed graph found the pool already as big as it needed, so they added up past
 * the limit with nothing refused. */
static int held_blocks_count(void) {
  trim_pool();
  size_t x = headroom() * 2 / 3;
  printf("  pool %.0f MiB, headroom %.0f MiB\n", MIB(pool_reserved()), MIB(headroom()));
  int failed = 0;
  CUdeviceptr p1 = 0, p2 = 0, pa = 0;
  CUgraphExec u1 = unfreed_graph(x, 0, &p1), u2 = unfreed_graph(x, 0, &p2);
  if (u1 == NULL || u2 == NULL) { printf("  FAIL: could not build the graphs\n"); return 1; }

  failed += expect_launch("cuGraphLaunch (first unfreed graph)", u1, CUDA_SUCCESS);
  failed += expect_launch("cuGraphLaunch (second, the first's block held)", u2, CUDA_ERROR_OUT_OF_MEMORY);
  free_quietly(p1);
  failed += expect_launch("cuGraphLaunch (second, after cuMemFree)", u2, CUDA_SUCCESS);
  free_quietly(p2);

  failed += expect_launch("cuGraphLaunch (first again)", u1, CUDA_SUCCESS);
  cuMemFreeAsync(p1, g_stream);
  failed += expect_launch("cuGraphLaunch (second, after cuMemFreeAsync)", u2, CUDA_SUCCESS);
  free_quietly(p2);

  /* Given back by another graph's free node, when that graph runs. */
  failed += expect_launch("cuGraphLaunch (first again)", u1, CUDA_SUCCESS);
  CUgraphExec freer = freeing_graph(p1);
  if (freer == NULL) {
    printf("  FAIL: could not build the freeing graph\n");
    failed++;
    free_quietly(p1);
  } else {
    failed += expect_launch("cuGraphLaunch (second, before the free node ran)", u2, CUDA_ERROR_OUT_OF_MEMORY);
    failed += expect_launch("cuGraphLaunch (the graph freeing the first's block)", freer, CUDA_SUCCESS);
    failed += expect_launch("cuGraphLaunch (second, after it)", u2, CUDA_SUCCESS);
    free_quietly(p2);
    cuGraphExecDestroy(freer);
  }

  /* Freed in a capture: a free node, which gives the block back only when it runs. */
  failed += expect_launch("cuGraphLaunch (first again)", u1, CUDA_SUCCESS);
  CUgraph captured = NULL;
  CUgraphExec captured_freer = NULL;
  if (cuStreamBeginCapture(g_stream, CU_STREAM_CAPTURE_MODE_RELAXED) == CUDA_SUCCESS) {
    CUresult f = cuMemFreeAsync(p1, g_stream);
    if (cuStreamEndCapture(g_stream, &captured) != CUDA_SUCCESS || f != CUDA_SUCCESS ||
        cuGraphInstantiateWithFlags(&captured_freer, captured, 0) != CUDA_SUCCESS) {
      captured_freer = NULL;
    }
    if (captured != NULL) cuGraphDestroy(captured);
  }
  if (captured_freer == NULL) {
    printf("  FAIL: could not capture the free\n");
    failed++;
    free_quietly(p1);
  } else {
    failed += expect_launch("cuGraphLaunch (second, the free only captured)", u2, CUDA_ERROR_OUT_OF_MEMORY);
    failed += expect_launch("cuGraphLaunch (the captured free)", captured_freer, CUDA_SUCCESS);
    failed += expect_launch("cuGraphLaunch (second, after it ran)", u2, CUDA_SUCCESS);
    free_quietly(p2);
    cuGraphExecDestroy(captured_freer);
  }

  /* An upload maps the block but does not hold it: the pool still lends it out. */
  if (cuGraphUpload(u1, g_stream) != CUDA_SUCCESS) failed++;
  cuStreamSynchronize(g_stream);
  failed += expect_launch("cuGraphLaunch (second, the first only uploaded)", u2, CUDA_SUCCESS);
  free_quietly(p2);
  cuGraphExecDestroy(u1);
  cuGraphExecDestroy(u2);

  /* AUTO_FREE_ON_LAUNCH: relaunched, it gets its own block back first. */
  CUgraphExec af = unfreed_graph(x, CUDA_GRAPH_INSTANTIATE_FLAG_AUTO_FREE_ON_LAUNCH, &pa);
  if (af == NULL) {
    printf("  FAIL: could not build the auto-free graph\n");
    failed++;
  } else {
    failed += expect_launch("cuGraphLaunch (auto-free)", af, CUDA_SUCCESS);
    failed += expect_launch("cuGraphLaunch (auto-free, again)", af, CUDA_SUCCESS);
    free_quietly(pa);
    cuGraphExecDestroy(af);
  }

  /* The blocks of a context do not go with it: only a free gives them back. */
  CUcontext x_ctx = NULL, back = NULL, popped = NULL;
  CHECK_DRV_API(cuCtxGetCurrent(&back));
  CHECK_DRV_API(CUCTX_CREATE(&x_ctx, 0, g_dev));
  CUstream xs = NULL;
  CHECK_DRV_API(cuStreamCreate(&xs, CU_STREAM_NON_BLOCKING));
  CUdeviceptr px = 0;
  CUgraphExec ux = unfreed_graph(x, 0, &px);
  CUresult r = ux != NULL ? cuGraphLaunch(ux, xs) : CUDA_ERROR_UNKNOWN;
  cuStreamSynchronize(xs);
  describe("cuGraphLaunch (unfreed, in a context about to go)", r);
  CHECK_DRV_API(cuCtxPopCurrent(&popped));
  CHECK_DRV_API(cuCtxDestroy(x_ctx));
  CHECK_DRV_API(cuCtxSetCurrent(back));
  if (r != CUDA_SUCCESS) failed++;
  /* Even its alloc node is refused now: the pool has nothing to lend. */
  CUdeviceptr p3 = 0;
  CUgraphExec u3 = unfreed_graph(x, 0, &p3);
  if (u3 != NULL) {
    printf("  FAIL: an alloc node the held block leaves no room for was accepted\n");
    failed++;
    cuGraphExecDestroy(u3);
  } else {
    printf("  alloc node (that context gone, its block not)    -> refused\n");
  }
  free_quietly(px);
  u3 = unfreed_graph(x, 0, &p3);
  if (u3 == NULL) {
    printf("  FAIL: refused after the block was freed from this context\n");
    failed++;
  } else {
    failed += expect_launch("cuGraphLaunch (after its cuMemFree from this context)", u3, CUDA_SUCCESS);
    cuMemFree(p3);
    cuGraphExecDestroy(u3);
  }
  trim_pool();
  return failed;
}

/* Compare the same ordinary allocation through the hook and through libcuda.
 * Synchronize the external graph free through libcuda. Leave the pool intact:
 * the ordinary allocation must be able to trim what the free made idle. */
static int external_graph_free_after_context_destroy(CUcontext origin) {
  void *driver = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
  void *(*native_lookup)(void *, const char *) = NULL;
  const char *versions[] = {"GLIBC_2.34", "GLIBC_2.22", "GLIBC_2.17", "GLIBC_2.2.5"};
  for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]) && !native_lookup; i++) {
    native_lookup = dlvsym(RTLD_NEXT, "dlsym", versions[i]);
  }
  if (!driver || !native_lookup) {
    fprintf(stderr, "  FAIL: cannot resolve native CUDA entry points\n");
    if (driver) dlclose(driver);
    return 1;
  }
  CUresult (*native_sync)(CUstream) = native_lookup(driver, "cuStreamSynchronize");
  CUresult (*native_alloc)(CUdeviceptr *, size_t) = native_lookup(driver, "cuMemAlloc_v2");
  CUresult (*native_free)(CUdeviceptr) = native_lookup(driver, "cuMemFree_v2");
  CUresult (*native_mem_info)(size_t *, size_t *) = native_lookup(driver, "cuMemGetInfo_v2");

  CUcontext freeing_ctx = NULL;
  CUstream freeing_stream = NULL;
  CUgraphExec alloc_exec = NULL, free_exec = NULL;
  CUdeviceptr graph_ptr = 0, ordinary_ptr = 0, native_ptr = 0;
  int held = 0, verdict = 1;
  if (!native_sync || !native_alloc || !native_free || !native_mem_info) {
    fprintf(stderr, "  FAIL: missing native sync or memory entry point\n");
    goto cleanup;
  }

#define REQUIRE_CUDA(call) do { \
    CUresult status = (call); \
    if (status != CUDA_SUCCESS) { describe(#call, status); goto cleanup; } \
  } while (0)
  REQUIRE_CUDA(CUCTX_CREATE(&freeing_ctx, 0, g_dev));
  REQUIRE_CUDA(cuStreamCreate(&freeing_stream, CU_STREAM_NON_BLOCKING));
  REQUIRE_CUDA(cuCtxSetCurrent(origin));
  REQUIRE_CUDA(cuDeviceGraphMemTrim(g_dev));

  size_t room = headroom();
  size_t graph_bytes = (room / 3) * 2;
  size_t ordinary_bytes = room / 2;
  if (room < (64u << 20)) {
    fprintf(stderr, "  FAIL: only %.0f MiB of quota headroom after creating both contexts\n", MIB(room));
    goto cleanup;
  }
  size_t physical_free = 0, physical_total = 0;
  REQUIRE_CUDA(native_mem_info(&physical_free, &physical_total));
  if (physical_free < graph_bytes || physical_free - graph_bytes < ordinary_bytes) {
    printf("  SKIP: %.0f MiB physically free, need %.0f MiB for the graph and native control\n",
           MIB(physical_free), MIB(graph_bytes + ordinary_bytes));
    verdict = VGPU_TEST_RC_SKIP;
    goto cleanup;
  }
  printf("  headroom %.0f MiB, graph %.0f MiB, ordinary allocation %.0f MiB\n",
         MIB(room), MIB(graph_bytes), MIB(ordinary_bytes));
  alloc_exec = unfreed_graph(graph_bytes, 0, &graph_ptr);
  if (!alloc_exec) {
    fprintf(stderr, "  FAIL: cannot build the graph holding the allocation\n");
    goto cleanup;
  }
  REQUIRE_CUDA(cuGraphLaunch(alloc_exec, g_stream));
  held = 1;
  REQUIRE_CUDA(cuStreamSynchronize(g_stream));

  CUresult res = cuMemAlloc(&ordinary_ptr, ordinary_bytes);
  describe("hooked allocation with graph memory held", res);
  if (res != CUDA_ERROR_OUT_OF_MEMORY) goto cleanup;
  res = native_alloc(&native_ptr, ordinary_bytes);
  describe("native allocation with the same graph memory held", res);
  if (res != CUDA_SUCCESS) goto cleanup;
  REQUIRE_CUDA(native_free(native_ptr));
  native_ptr = 0;

  REQUIRE_CUDA(cuCtxSetCurrent(freeing_ctx));
  free_exec = freeing_graph(graph_ptr);
  if (!free_exec) {
    fprintf(stderr, "  FAIL: cannot build the external free graph\n");
    goto cleanup;
  }
  REQUIRE_CUDA(cuGraphLaunch(free_exec, freeing_stream));
  REQUIRE_CUDA(native_sync(freeing_stream));
  held = 0;
  REQUIRE_CUDA(cuCtxDestroy(freeing_ctx));
  freeing_ctx = NULL;
  REQUIRE_CUDA(cuCtxSetCurrent(origin));

  res = cuMemAlloc(&ordinary_ptr, ordinary_bytes);
  describe("hooked allocation after freeing context destruction (automatic trim)", res);
  if (res != CUDA_SUCCESS) goto cleanup;
  REQUIRE_CUDA(cuMemFree(ordinary_ptr));
  ordinary_ptr = 0;
  verdict = 0;

cleanup:
  if (freeing_ctx) {
    if (free_exec) cuGraphExecDestroy(free_exec);
    if (freeing_stream) cuStreamDestroy(freeing_stream);
    cuCtxDestroy(freeing_ctx);
  }
  cuCtxSetCurrent(origin);
  if (!freeing_ctx && free_exec) cuGraphExecDestroy(free_exec);
  if (native_ptr) native_free(native_ptr);
  if (ordinary_ptr) cuMemFree(ordinary_ptr);
  if (held) free_quietly(graph_ptr);
  if (alloc_exec) cuGraphExecDestroy(alloc_exec);
  trim_pool();
  dlclose(driver);
  return verdict;
#undef REQUIRE_CUDA
}

/* --------------------------------------------------------------------- [P] */
static volatile int g_release;
static void CUDA_CB hold_stream(void *arg) {
  (void)arg;
  for (int i = 0; !g_release && i < 30000; i++) usleep(1000);
}

static void hold(CUstream s) {
  g_release = 0;
  if (cuLaunchHostFunc(s, hold_stream, NULL) != CUDA_SUCCESS) g_release = 1;
}

/* An empty graph of the current context launched on s and waited for, right before s
 * is parked: the SM limit's idle-gap path (CUDA_CORE_LIMIT under 100) makes the first
 * launch after 200 ms idle wait for its stream to finish, which a parked stream does only
 * when hold_stream gives up after 30 s -- the graph launched there then done, not running.
 * A trim of the pool before can take that long. */
static void keep_busy_on(CUstream s) {
  CUgraph g = NULL;
  CUgraphNode n = NULL;
  CUgraphExec ex = NULL;
  if (cuGraphCreate(&g, 0) != CUDA_SUCCESS) return;
  if (cuGraphAddEmptyNode(&n, g, NULL, 0) == CUDA_SUCCESS && cuGraphInstantiateWithFlags(&ex, g, 0) == CUDA_SUCCESS) {
    cuGraphLaunch(ex, s);
    cuStreamSynchronize(s);
    cuGraphExecDestroy(ex);
  }
  cuGraphDestroy(g);
}

static void release(void) {
  g_release = 1;
  cuCtxSynchronize();
}

static void *release_soon(void *arg) {
  (void)arg;
  usleep(300 * 1000);
  g_release = 1;
  return NULL;
}

/* A graph on another stream that has not run yet keeps its pool memory: the next one
 * there needs its own. On the same stream, once the first is done, or for the same exec,
 * it is reused. Register both streams explicitly so the assertions also hold
 * when earlier cases have already used multiple streams on this device. */
static int running_graph_counts(void) {
  trim_pool();
  size_t x = headroom() * 2 / 3;
  printf("  pool %.0f MiB, headroom %.0f MiB\n", MIB(pool_reserved()), MIB(headroom()));
  size_t one[1] = {x};
  int failed = 0;
  CUstream other = NULL;
  CHECK_DRV_API(cuStreamCreate(&other, CU_STREAM_NON_BLOCKING));
  CUgraphExec a = sized_graph(one, 1, 1), b = sized_graph(one, 1, 1);
  if (a == NULL || b == NULL) { printf("  FAIL: could not build the graphs\n"); return 1; }
  CHECK_DRV_API(cuGraphLaunch(b, other));
  CHECK_DRV_API(cuStreamSynchronize(other));
  trim_pool();
  failed += expect_launch("cuGraphLaunch (first again, the pool back)", a, CUDA_SUCCESS);

  keep_busy_on(g_stream);
  hold(g_stream);
  CUresult r = cuGraphLaunch(a, g_stream);
  CUresult rb = cuGraphLaunch(b, other);
  release();
  describe("cuGraphLaunch (another stream, the first not run)", rb);
  if (r != CUDA_SUCCESS || rb != CUDA_ERROR_OUT_OF_MEMORY) { printf("  FAIL: expected it refused\n"); failed++; }
  rb = cuGraphLaunch(b, other);
  cuStreamSynchronize(other);
  describe("cuGraphLaunch (another stream, the first done)", rb);
  if (rb != CUDA_SUCCESS) failed++;

  keep_busy_on(g_stream);
  hold(g_stream);
  r = cuGraphLaunch(a, g_stream);
  rb = cuGraphLaunch(b, g_stream);
  release();
  describe("cuGraphLaunch (same stream, the first not run)", rb);
  if (r != CUDA_SUCCESS || rb != CUDA_SUCCESS) failed++;

  /* The driver can back two copies when the same exec is submitted on different
   * streams. Use a smaller graph and leave quota for one copy, with enough physical
   * memory for the driver to back both. Release the parked stream while the second
   * call is in progress. */
  trim_pool();
  size_t small[1] = {x / 2};
  CUgraphExec serial = sized_graph(small, 1, 1);
  CUdeviceptr filler = serial != NULL ? fill_leaving(small[0] * 3 / 2) : 0;
  if (filler == 0) {
    printf("  FAIL: could not set up the same-exec submission\n");
    failed++;
    goto cleanup;
  }
  keep_busy_on(g_stream);
  hold(g_stream);
  r = cuGraphLaunch(serial, g_stream);
  pthread_t releaser;
  pthread_create(&releaser, NULL, release_soon, NULL);
  rb = cuGraphLaunch(serial, other);
  pthread_join(releaser, NULL);
  release();
  describe("cuGraphLaunch (same exec on another stream, not run)", rb);
  if (r != CUDA_SUCCESS || rb != CUDA_SUCCESS) failed++;

cleanup:
  if (filler != 0) cuMemFree(filler);
  if (serial != NULL) cuGraphExecDestroy(serial);
  cuGraphExecDestroy(a);
  cuGraphExecDestroy(b);
  cuStreamDestroy(other);
  trim_pool();
  return failed;
}

/* Exercise both driver update ABIs while the old launch is parked. */
enum update_order { UPDATE_ALONE, UPDATE_FIRST, UPDATE_LAST, UPDATE_AFTER_SYNC };

static int update_pending(int legacy, enum update_order order) {
  typedef CUresult (*legacy_fn)(CUgraphExec, CUgraph, CUgraphNode *, CUgraphExecUpdateResult *);
  legacy_fn update = (legacy_fn)dlsym(RTLD_DEFAULT, "cuGraphExecUpdate");
  if (legacy && !update) return 1;
  trim_pool();
  const size_t bytes = 128UL << 20;
  CUstream other;
  CHECK_DRV_API(cuStreamCreate(&other, CU_STREAM_NON_BLOCKING));
  CUgraph g = captured_graph(bytes), larger = captured_graph(bytes * 2);
  if (!g || !larger) return 1;
  CUgraphExec x = NULL, y = sized_graph(&bytes, 1, 1);
  if (!y) return 1;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&x, g, 0));
  if (order == UPDATE_AFTER_SYNC) {
    CHECK_DRV_API(cuGraphLaunch(y, g_stream));
    CHECK_DRV_API(cuStreamSynchronize(g_stream));
    CHECK_DRV_API(cuDeviceGraphMemTrim(g_dev));
    order = UPDATE_ALONE;
  }
  /* Start cold: pre-launching on other would mask the first stream switch. */
  CUdeviceptr filler = preloaded() ? fill_leaving(bytes * 3 / 2) : 0;
  if (preloaded() && !filler) return 1;
  keep_busy_on(g_stream);
  hold(g_stream);
  CUresult first = cuGraphLaunch(order == UPDATE_LAST ? y : x, g_stream);
  CUresult peer = CUDA_SUCCESS;
  if (order != UPDATE_ALONE) peer = cuGraphLaunch(order == UPDATE_LAST ? x : y, g_stream);
  CUgraphExecUpdateResultInfo info = {0};
  CUgraphNode error = NULL;
  CUresult result = legacy ? update(x, g, &error, &info.result) : cuGraphExecUpdate(x, g, &info);
  CUgraphExecUpdateResult detail = info.result;
  CUresult pending = cuStreamQuery(g_stream);
  size_t before = pool_reserved();
  pthread_t releaser;
  if (pthread_create(&releaser, NULL, release_soon, NULL)) { release(); return 1; }
  CUresult second = cuGraphLaunch(x, other);
  size_t after = pool_reserved();
  pthread_join(releaser, NULL);
  release();
  CUresult retry = cuGraphLaunch(x, other);
  CHECK_DRV_API(cuStreamSynchronize(other));
  CUresult resize = legacy ? update(x, larger, &error, &info.result) : cuGraphExecUpdate(x, larger, &info);
  trim_pool();
  CUresult replay = launch_and_wait(x);
  if (filler) CHECK_DRV_API(cuMemFree(filler));
  printf("  replay after resize attempt=%d\n", replay);
  printf("update legacy=%d order=%d first=%d peer=%d update=%d pending=%d second=%d "
         "pool=%.0f->%.0f retry=%d resize=%d detail=%d\n",
         legacy, order, first, peer, result, pending, second, MIB(before), MIB(after), retry, resize, info.result);
  CHECK_DRV_API(cuGraphExecDestroy(x));
  CHECK_DRV_API(cuGraphExecDestroy(y));
  CHECK_DRV_API(cuGraphDestroy(g));
  CHECK_DRV_API(cuGraphDestroy(larger));
  CHECK_DRV_API(cuStreamDestroy(other));
  trim_pool();
  CUresult expected = preloaded() && order != UPDATE_ALONE ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS;
  CUresult expected_replay = preloaded() && resize == CUDA_SUCCESS ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS;
  return first || peer || result || detail != CU_GRAPH_EXEC_UPDATE_SUCCESS || before < bytes ||
         pending != CUDA_ERROR_NOT_READY || retry || second != expected ||
         (expected == CUDA_ERROR_OUT_OF_MEMORY && after != before) ||
         (resize != CUDA_SUCCESS && resize != CUDA_ERROR_GRAPH_EXEC_UPDATE_FAILURE) ||
         replay != expected_replay;
}

/* --------------------------------------------------------------------- [Q] */
/* Two allocations of x on parallel branches take 2x, though one after the other in node
 * order; chained, they take x. */
static int parallel_branches_count(void) {
  trim_pool();
  size_t x = headroom() * 2 / 3;
  printf("  pool %.0f MiB, headroom %.0f MiB\n", MIB(pool_reserved()), MIB(headroom()));
  int failed = 0;
  for (int round = 0; round < 4; round++) {
    int chained = round % 2, padded = round >= 2;
    trim_pool();   /* what the last round's launch left would count against these nodes */
    CUgraph g = NULL;
    CUgraphNode a0, f0, a1, f1;
    CUDA_MEM_ALLOC_NODE_PARAMS p0, p1;
    memset(&p0, 0, sizeof(p0));
    p0.poolProps.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
    p0.poolProps.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
    p0.poolProps.location.id = g_dev;
    p0.bytesize = x;
    p1 = p0;
    CHECK_DRV_API(cuGraphCreate(&g, 0));
    CHECK_DRV_API(cuGraphAddMemAllocNode(&a0, g, NULL, 0, &p0));
    CHECK_DRV_API(cuGraphAddMemFreeNode(&f0, g, &a0, 1, p0.dptr));
    CHECK_DRV_API(cuGraphAddMemAllocNode(&a1, g, chained ? &f0 : NULL, chained ? 1 : 0, &p1));
    CHECK_DRV_API(cuGraphAddMemFreeNode(&f1, g, &a1, 1, p1.dptr));
    /* A line of its own with 70 small blocks, more free nodes than one word of bits. After
     * the big nodes: their own checks would count these on some cards. */
    CUgraphNode prev = NULL;
    for (int k = 0; padded && k < 70; k++) {
      CUDA_MEM_ALLOC_NODE_PARAMS pk = p0;
      CUgraphNode ak, fk;
      pk.bytesize = 2u << 20;
      CHECK_DRV_API(cuGraphAddMemAllocNode(&ak, g, prev ? &prev : NULL, prev ? 1 : 0, &pk));
      CHECK_DRV_API(cuGraphAddMemFreeNode(&fk, g, &ak, 1, pk.dptr));
      prev = fk;
    }
    CUgraphExec ex = NULL;
    CHECK_DRV_API(cuGraphInstantiateWithFlags(&ex, g, 0));
    cuGraphDestroy(g);
    trim_pool();
    static const char *const what[4] = {"cuGraphLaunch (parallel branches)", "cuGraphLaunch (chained)",
                                        "cuGraphLaunch (parallel, 70 more free nodes)",
                                        "cuGraphLaunch (chained, 70 more free nodes)"};
    failed += expect_launch(what[round], ex, chained ? CUDA_SUCCESS : CUDA_ERROR_OUT_OF_MEMORY);
    cuGraphExecDestroy(ex);
  }
  trim_pool();
  return failed;
}

/* --------------------------------------------------------------------- [R] */
typedef struct {
  CUcontext ctx;
  CUstream stream;
  volatile int phase;   /* 1 capture open, 2 may end */
  CUresult alloc, end;
} capture_thread_t;

static void *capture_in_global_mode(void *arg) {
  capture_thread_t *t = (capture_thread_t *)arg;
  CUgraph g = NULL;
  CUdeviceptr d = 0;
  cuCtxSetCurrent(t->ctx);
  t->end = cuStreamBeginCapture(t->stream, CU_STREAM_CAPTURE_MODE_GLOBAL);
  if (t->end == CUDA_SUCCESS) {
    t->alloc = cuMemAllocAsync(&d, 1u << 20, t->stream);
    if (t->alloc == CUDA_SUCCESS) cuMemFreeAsync(d, t->stream);
  }
  t->phase = 1;
  for (int i = 0; t->phase != 2 && i < 20000; i++) usleep(1000);
  if (t->end == CUDA_SUCCESS) t->end = cuStreamEndCapture(t->stream, &g);
  if (g != NULL) cuGraphDestroy(g);
  return NULL;
}

/* With events in use on this device ([P] ran on two streams), a launch while another
 * thread captures in global mode must leave that capture intact. Querying an event is
 * among what a global capture forbids: without the check the other thread's end returned
 * 901 (RTX 2080 Ti, 595). A graph launched into a capture is refused by the
 * driver itself (900), library or not, so there is nothing of that to test. */
static int captures_left_alone(CUcontext ctx) {
  trim_pool();
  size_t one[1] = {headroom() / 8};
  int failed = 0;
  CUstream other = NULL, cap = NULL;
  CHECK_DRV_API(cuStreamCreate(&other, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamCreate(&cap, CU_STREAM_NON_BLOCKING));
  CUgraphExec a = sized_graph(one, 1, 1);
  if (a == NULL) { printf("  FAIL: could not build the graph\n"); return 1; }
  /* Records with events behind them, on two streams. */
  launch_and_wait(a);
  cuGraphLaunch(a, other);
  cuStreamSynchronize(other);

  capture_thread_t t;
  memset(&t, 0, sizeof(t));
  t.ctx = ctx;
  t.stream = cap;
  pthread_t th;
  pthread_create(&th, NULL, capture_in_global_mode, &t);
  for (int i = 0; t.phase != 1 && i < 20000; i++) usleep(1000);
  CUresult r1 = cuGraphLaunch(a, g_stream);
  t.phase = 2;
  pthread_join(th, NULL);
  cuCtxSynchronize();
  describe("cuGraphLaunch while another thread captures (global)", r1);
  describe("cuStreamEndCapture of that thread", t.end);
  if (t.alloc != CUDA_SUCCESS || t.end != CUDA_SUCCESS) {
    printf("  FAIL: the other thread's capture was broken\n");
    failed++;
  }

  /* The first launch after an idle gap, which the SM limit (CUDA_CORE_LIMIT under 100)
   * measures with an event it synchronizes on: not with a capture open elsewhere. */
  CUgraph eg = NULL;
  CUgraphNode en = NULL;
  CUgraphExec empty = NULL;
  if (cuGraphCreate(&eg, 0) == CUDA_SUCCESS && cuGraphAddEmptyNode(&en, eg, NULL, 0) == CUDA_SUCCESS &&
      cuGraphInstantiateWithFlags(&empty, eg, 0) == CUDA_SUCCESS) {
    memset(&t, 0, sizeof(t));
    t.ctx = ctx;
    t.stream = cap;
    pthread_create(&th, NULL, capture_in_global_mode, &t);
    for (int i = 0; t.phase != 1 && i < 20000; i++) usleep(1000);
    usleep(300 * 1000);   /* past the 200 ms gap threshold */
    CUresult r2 = cuGraphLaunch(empty, g_stream);
    t.phase = 2;
    pthread_join(th, NULL);
    cuCtxSynchronize();
    describe("cuGraphLaunch after an idle gap, a capture open", r2);
    describe("cuStreamEndCapture of that thread", t.end);
    if (r2 != CUDA_SUCCESS || t.alloc != CUDA_SUCCESS || t.end != CUDA_SUCCESS) {
      printf("  FAIL: the other thread's capture was broken\n");
      failed++;
    }
    cuGraphExecDestroy(empty);
  }
  if (eg != NULL) cuGraphDestroy(eg);

  cuGraphExecDestroy(a);
  cuStreamDestroy(other);
  cuStreamDestroy(cap);
  trim_pool();
  return failed;
}

/* --------------------------------------------------------------------- [S] */
typedef struct {
  CUcontext ctx;
  CUstream stream;
  volatile int stop;
  int captures, broken;
} capture_loop_t;

static void *capture_over_and_over(void *arg) {
  capture_loop_t *t = (capture_loop_t *)arg;
  cuCtxSetCurrent(t->ctx);
  while (!t->stop && t->captures < 2000) {
    CUgraph g = NULL;
    CUdeviceptr d = 0;
    if (cuStreamBeginCapture(t->stream, CU_STREAM_CAPTURE_MODE_GLOBAL) != CUDA_SUCCESS) {
      t->broken++;
      break;
    }
    if (cuMemAllocAsync(&d, 1u << 20, t->stream) == CUDA_SUCCESS) cuMemFreeAsync(d, t->stream);
    if (cuStreamEndCapture(t->stream, &g) != CUDA_SUCCESS) t->broken++;
    if (g != NULL) cuGraphDestroy(g);
    t->captures++;
  }
  return NULL;
}

static int captures_begun_during_launches(CUcontext ctx) {
  trim_pool();
  size_t one[1] = {headroom() / 16};
  int failed = 0;
  CUstream other = NULL, cap = NULL;
  CHECK_DRV_API(cuStreamCreate(&other, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamCreate(&cap, CU_STREAM_NON_BLOCKING));
  CUgraphExec a = sized_graph(one, 1, 1);
  if (a == NULL) { printf("  FAIL: could not build the graph\n"); return 1; }
  capture_loop_t t;
  memset(&t, 0, sizeof(t));
  t.ctx = ctx;
  t.stream = cap;
  pthread_t th;
  pthread_create(&th, NULL, capture_over_and_over, &t);
  int launches = 0;
  for (; launches < 4000 && t.captures < 2000; launches++) {
    /* No synchronize here: it is among what the other thread's global capture forbids. */
    cuGraphLaunch(a, launches & 1 ? other : g_stream);
  }
  t.stop = 1;
  pthread_join(th, NULL);
  cuCtxSynchronize();
  printf("  %d launches on two streams, %d captures alongside, %d broken\n", launches, t.captures, t.broken);
  if (t.broken != 0) {
    printf("  FAIL: captures were broken by launches on other streams\n");
    failed = 1;
  }
  cuGraphExecDestroy(a);
  cuStreamDestroy(other);
  cuStreamDestroy(cap);
  trim_pool();
  return failed;
}

/* --------------------------------------------------------------------- [T] */
static double now_s(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

typedef struct {
  CUcontext ctx;
  CUstream stream;
  CUgraphExec exec;
  volatile int done;
  CUresult r;
} launcher_t;

static void *launch_in_thread(void *arg) {
  launcher_t *l = (launcher_t *)arg;
  cuCtxSetCurrent(l->ctx);
  l->r = cuGraphLaunch(l->exec, l->stream);
  l->done = 1;
  return NULL;
}

/* Starts a global capture on another thread and waits up to limit_s for it to begin. */
static double begin_capture_elsewhere(capture_thread_t *t, pthread_t *th, CUcontext ctx,
                                      CUstream cap, double limit_s) {
  memset(t, 0, sizeof(*t));
  t->ctx = ctx;
  t->stream = cap;
  double t0 = now_s();
  pthread_create(th, NULL, capture_in_global_mode, t);
  while (t->phase != 1 && now_s() - t0 < limit_s) usleep(1000);
  return now_s() - t0;
}

/* T1 makes the first launch after an idle gap on a parked stream, and waits for it (the
 * SM limit's measurement); T2 then begins a global capture; T3 launches a graph with
 * memory and only then lets the stream go. Waiting with the capture gate held, T2 waited
 * for the stream, and T3 behind T2 (writers first): the three stuck until the host
 * function gave up. Now none waits on another, and the capture survives. */
static int gap_wait_holds_nothing(CUcontext ctx) {
  const char *lim = getenv("CUDA_CORE_LIMIT");
  if (lim == NULL || atoi(lim) <= 0 || atoi(lim) >= 100) {
    printf("  SKIP (needs CUDA_CORE_LIMIT under 100: the gap path is not taken otherwise)\n");
    return -1;
  }
  trim_pool();
  size_t one[1] = {headroom() / 8};
  int failed = 0;
  CUstream other = NULL, cap = NULL;
  CHECK_DRV_API(cuStreamCreate(&other, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamCreate(&cap, CU_STREAM_NON_BLOCKING));
  CUgraphExec a = sized_graph(one, 1, 1);
  CUgraph eg = NULL;
  CUgraphNode en = NULL;
  CUgraphExec empty = NULL;
  if (a == NULL || cuGraphCreate(&eg, 0) != CUDA_SUCCESS ||
      cuGraphAddEmptyNode(&en, eg, NULL, 0) != CUDA_SUCCESS ||
      cuGraphInstantiateWithFlags(&empty, eg, 0) != CUDA_SUCCESS) {
    printf("  FAIL: could not build the graphs\n");
    return 1;
  }
  launch_and_wait(a);
  cuGraphLaunch(a, other);
  cuStreamSynchronize(other);

  hold(g_stream);
  usleep(300 * 1000);   /* past the 200 ms gap threshold */
  launcher_t t1 = {ctx, g_stream, empty, 0, CUDA_SUCCESS};
  pthread_t th1, th2;
  pthread_create(&th1, NULL, launch_in_thread, &t1);
  usleep(200 * 1000);   /* T1 waits for its parked stream */
  capture_thread_t t2;
  double began = begin_capture_elsewhere(&t2, &th2, ctx, cap, 5.0);
  double t0 = now_s();
  CUresult r3 = cuGraphLaunch(a, other);
  double took = now_s() - t0;
  g_release = 1;   /* not release(): no synchronize while T2 captures */
  for (double w = now_s(); t2.phase != 1 && now_s() - w < 40.0;) usleep(1000);
  t2.phase = 2;
  pthread_join(th2, NULL);
  pthread_join(th1, NULL);
  cuCtxSynchronize();
  printf("  capture began after %.3f s, the launch behind it took %.3f s\n", began, took);
  describe("cuGraphLaunch (T1, after the idle gap)", t1.r);
  describe("cuGraphLaunch (T3, during the wait)", r3);
  describe("cuStreamEndCapture (T2)", t2.end);
  if (began > 2.0 || took > 2.0) {
    printf("  FAIL: the capture or the launch waited for T1's stream\n");
    failed++;
  }
  if (t1.r != CUDA_SUCCESS || r3 != CUDA_SUCCESS || t2.alloc != CUDA_SUCCESS || t2.end != CUDA_SUCCESS) {
    printf("  FAIL: a launch failed or the capture was broken\n");
    failed++;
  }
  cuGraphExecDestroy(empty);
  cuGraphDestroy(eg);
  cuGraphExecDestroy(a);
  cuStreamDestroy(other);
  cuStreamDestroy(cap);
  trim_pool();
  return failed;
}

/* --------------------------------------------------------------------- [U] */
typedef struct {
  CUcontext ctx;
  CUstream stream;
  CUdeviceptr buf;
  volatile int filled, stop;
} filler_t;

static void *fill_stream(void *arg) {
  filler_t *f = (filler_t *)arg;
  cuCtxSetCurrent(f->ctx);
  while (!f->stop && cuMemsetD8Async(f->buf, 1, 4096, f->stream) == CUDA_SUCCESS) f->filled++;
  return NULL;
}

/* In a context of its own, so that no event of an earlier case is there to reuse:
 * F fills a parked stream until the driver blocks it (about 1000 operations, driver 595);
 * T1 then launches a graph with memory on a new stream, whose event has to be made
 * (cuEventCreate waits while F is blocked); T2 begins a global capture (so does
 * cuStreamBeginCapture); T3 launches a graph with memory on a third, parked stream and
 * then lets the streams go. T1 made the event with g_graph_use_lock held, and T2 began
 * with the capture gate held for writing: either kept T3 out until the host function gave
 * up. */
static int full_stream_holds_nothing(void) {
  CUcontext ctx2 = NULL, prev = NULL;
  int failed = 0;
  cuCtxGetCurrent(&prev);
  CHECK_DRV_API(CUCTX_CREATE(&ctx2, 0, g_dev));
  trim_pool();
  size_t one[1] = {headroom() / 8};
  CUstream s1 = NULL, s3 = NULL, s4 = NULL, cap = NULL;
  CHECK_DRV_API(cuStreamCreate(&s1, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamCreate(&s3, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamCreate(&s4, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamCreate(&cap, CU_STREAM_NON_BLOCKING));
  CUdeviceptr buf = 0;
  CHECK_DRV_API(cuMemAlloc(&buf, 4096));
  CUgraphExec a1 = sized_graph(one, 1, 1), a3 = sized_graph(one, 1, 1);
  if (a1 == NULL || a3 == NULL) { printf("  FAIL: could not build the graphs\n"); return 1; }

  /* T3's stream parked with a launch behind it, its record busy so T1 cannot take it. */
  keep_busy_on(s3);
  hold(s1);
  if (cuLaunchHostFunc(s3, hold_stream, NULL) != CUDA_SUCCESS) g_release = 1;
  CUresult warm = cuGraphLaunch(a3, s3);
  filler_t f = {ctx2, s1, buf, 0, 0};
  pthread_t thf, th1, th2;
  pthread_create(&thf, NULL, fill_stream, &f);
  for (int last = -1, i = 0; i < 100 && f.filled != last; i++) { last = f.filled; usleep(100 * 1000); }
  printf("  %d operations queued on the parked stream before the driver blocked the next\n", f.filled);

  launcher_t t1 = {ctx2, s4, a1, 0, CUDA_SUCCESS};
  pthread_create(&th1, NULL, launch_in_thread, &t1);
  usleep(300 * 1000);
  capture_thread_t t2;
  double began = begin_capture_elsewhere(&t2, &th2, ctx2, cap, 0.3);
  double t0 = now_s();
  CUresult r3 = cuGraphLaunch(a3, s3);
  double took = now_s() - t0;
  int t1_waiting = !t1.done;
  g_release = 1;
  f.stop = 1;
  for (double w = now_s(); t2.phase != 1 && now_s() - w < 40.0;) usleep(1000);
  t2.phase = 2;
  pthread_join(th2, NULL);
  pthread_join(th1, NULL);
  pthread_join(thf, NULL);
  cuCtxSynchronize();
  printf("  T1 %s, capture %s, T3's launch took %.3f s\n",
         t1_waiting ? "was still in its launch" : "had returned",
         began < 0.3 ? "began at once" : "waited for the stream (the driver)", took);
  describe("cuGraphLaunch (T1, new stream)", t1.r);
  describe("cuGraphLaunch (T3, while the stream is full)", r3);
  describe("cuStreamEndCapture (T2)", t2.end);
  if (took > 2.0) {
    printf("  FAIL: T3's launch waited for the full stream\n");
    failed++;
  }
  if (warm != CUDA_SUCCESS || t1.r != CUDA_SUCCESS || r3 != CUDA_SUCCESS ||
      t2.alloc != CUDA_SUCCESS || t2.end != CUDA_SUCCESS) {
    printf("  FAIL: a launch failed or the capture was broken\n");
    failed++;
  }
  cuGraphExecDestroy(a1);
  cuGraphExecDestroy(a3);
  cuMemFree(buf);
  cuStreamDestroy(s1);
  cuStreamDestroy(s3);
  cuStreamDestroy(s4);
  cuStreamDestroy(cap);
  trim_pool();
  cuCtxSetCurrent(prev);
  cuCtxDestroy(ctx2);
  return failed;
}

/* --------------------------------------------------------------------- [V] */
/* As in [U], F blocks enqueuing on a full stream of a context of its own; no capture
 * begins. T1 launches a graph on a new stream: the driver maps its memory and then holds
 * the call (or the library's cuEventCreate does), so T1 is still in its launch. T3, on
 * another stream, launches a graph as large: it cannot reuse T1's memory, and what is
 * left of the headroom does not hold it -- refused, at once. Claimed only after the
 * driver returned, T1's record was not there yet: T3 went through and the pool grew past
 * the limit (docs 6.17). */
static int launch_counts_from_admission(void) {
  CUcontext ctx3 = NULL, prev = NULL;
  int failed = 0;
  cuCtxGetCurrent(&prev);
  CHECK_DRV_API(CUCTX_CREATE(&ctx3, 0, g_dev));
  trim_pool();
  /* The headroom taken down to 1.5 graphs: T1's fits, T3's only by reusing T1's. */
  size_t room = headroom(), x = room / 8, tiny[1] = {2u << 20}, big[1] = {x};
  CUdeviceptr hog = 0, buf = 0;
  CHECK_DRV_API(cuMemAlloc(&hog, room - x * 3 / 2 - (64u << 20)));
  CHECK_DRV_API(cuMemAlloc(&buf, 4096));
  CUstream s1 = NULL, s3 = NULL, s4 = NULL;
  CHECK_DRV_API(cuStreamCreate(&s1, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamCreate(&s3, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamCreate(&s4, CU_STREAM_NON_BLOCKING));
  CUgraphExec warm = sized_graph(tiny, 1, 1), a1 = sized_graph(big, 1, 1), a3 = sized_graph(big, 1, 1);
  if (warm == NULL || a1 == NULL || a3 == NULL) { printf("  FAIL: could not build the graphs\n"); return 1; }

  keep_busy_on(s3);
  hold(s1);
  if (cuLaunchHostFunc(s3, hold_stream, NULL) != CUDA_SUCCESS) g_release = 1;
  CUresult rw = cuGraphLaunch(warm, s3);   /* s3's record busy: T1 cannot take its event */
  size_t before = pool_reserved();
  filler_t f = {ctx3, s1, buf, 0, 0};
  pthread_t thf, th1;
  pthread_create(&thf, NULL, fill_stream, &f);
  for (int last = -1, i = 0; i < 100 && f.filled != last; i++) { last = f.filled; usleep(100 * 1000); }
  launcher_t t1 = {ctx3, s4, a1, 0, CUDA_SUCCESS};
  pthread_create(&th1, NULL, launch_in_thread, &t1);
  for (int i = 0; i < 2000 && pool_reserved() < before + x; i++) usleep(1000);
  usleep(100 * 1000);
  int mapped = pool_reserved() >= before + x;
  int t1_waiting = !t1.done;
  double t0 = now_s();
  CUresult r3 = cuGraphLaunch(a3, s3);
  double took = now_s() - t0;
  g_release = 1;
  f.stop = 1;
  pthread_join(th1, NULL);
  pthread_join(thf, NULL);
  cuCtxSynchronize();
  printf("  pool %.0f MiB, T1 %s, T3's launch took %.3f s\n", MIB(pool_reserved()),
         !mapped ? "did not map" : t1_waiting ? "was still in its launch" : "had returned", took);
  describe("cuGraphLaunch (T1, new stream)", t1.r);
  describe("cuGraphLaunch (T3, another stream, as large)", r3);
  if (rw != CUDA_SUCCESS || !mapped || t1.r != CUDA_SUCCESS) {
    printf("  FAIL: T1's graph did not go through as set up\n");
    failed++;
  } else if (!t1_waiting) {
    printf("  (T1 was not held up on this driver: its graph done, nothing to check)\n");
  } else if (took > 2.0 || r3 != CUDA_ERROR_OUT_OF_MEMORY) {
    printf("  FAIL: expected T3 refused at once, T1 counted as running from its admission\n");
    failed++;
  }
  cuGraphExecDestroy(warm);
  cuGraphExecDestroy(a1);
  cuGraphExecDestroy(a3);
  cuMemFree(hog);
  cuMemFree(buf);
  cuStreamDestroy(s1);
  cuStreamDestroy(s3);
  cuStreamDestroy(s4);
  trim_pool();
  cuCtxSetCurrent(prev);
  cuCtxDestroy(ctx3);
  return failed;
}

/* A launch on g_stream, waited for: the SM limit's idle-gap path (CUDA_CORE_LIMIT under
 * 100) makes the first launch after 200 ms idle wait for its stream to finish, which a
 * parked stream never does. Launching onto one right after this keeps clear of it. */
static void keep_busy(void) {
  static CUgraphExec empty;
  if (empty == NULL) {
    CUgraph g = NULL;
    CUgraphNode n = NULL;
    if (cuGraphCreate(&g, 0) != CUDA_SUCCESS) return;
    if (cuGraphAddEmptyNode(&n, g, NULL, 0) == CUDA_SUCCESS) cuGraphInstantiateWithFlags(&empty, g, 0);
    cuGraphDestroy(g);
  }
  if (empty != NULL) launch_and_wait(empty);
}

/* --------------------------------------------------------------------- [W] */
typedef struct {
  CUcontext ctx;
  CUgraphExec ex;
  volatile int phase;   /* 1 launched, 2 launch again, 3 again done, 4 may end */
  CUresult r1, r2;
} ptds_thread_t;

static void *launch_on_own_ptds(void *arg) {
  ptds_thread_t *p = (ptds_thread_t *)arg;
  cuCtxSetCurrent(p->ctx);
  if (cuLaunchHostFunc(CU_STREAM_PER_THREAD, hold_stream, NULL) != CUDA_SUCCESS) g_release = 1;
  p->r1 = cuGraphLaunch(p->ex, CU_STREAM_PER_THREAD);
  p->phase = 1;
  for (int i = 0; p->phase != 2 && i < 30000; i++) usleep(1000);
  p->r2 = cuGraphLaunch(p->ex, CU_STREAM_PER_THREAD);
  p->phase = 3;
  for (int i = 0; p->phase != 4 && i < 30000; i++) usleep(1000);
  cuStreamSynchronize(CU_STREAM_PER_THREAD);
  return NULL;
}

/* T's per-thread stream is parked with a graph launched on it; this thread's per-thread
 * stream is another stream. A graph as large launched there cannot reuse T's memory, and
 * the headroom left holds half of it: refused. T launching its own again reuses it. The
 * per-thread stream was not tracked before: one handle for as many streams as threads. */
static int per_thread_stream_counts(CUcontext ctx) {
  trim_pool();
  size_t x = headroom() / 4, one[1] = {x};
  int failed = 0;
  CUgraphExec a = sized_graph(one, 1, 1), b = sized_graph(one, 1, 1);
  if (a == NULL || b == NULL) { printf("  FAIL: could not build the graphs\n"); return 1; }
  g_release = 0;
  ptds_thread_t t;
  memset(&t, 0, sizeof(t));
  t.ctx = ctx;
  t.ex = a;
  pthread_t th;
  keep_busy();
  pthread_create(&th, NULL, launch_on_own_ptds, &t);
  for (int i = 0; t.phase != 1 && i < 20000; i++) usleep(1000);
  CUdeviceptr filler = fill_leaving(x / 2);
  CUresult rb = cuGraphLaunch(b, CU_STREAM_PER_THREAD);
  t.phase = 2;
  for (int i = 0; t.phase != 3 && i < 20000; i++) usleep(1000);
  g_release = 1;
  t.phase = 4;
  pthread_join(th, NULL);
  cuCtxSynchronize();
  if (filler) cuMemFree(filler);
  describe("cuGraphLaunch (T, its per-thread stream parked)", t.r1);
  describe("cuGraphLaunch (this thread's per-thread stream)", rb);
  describe("cuGraphLaunch (T again, its own stream)", t.r2);
  if (t.r1 != CUDA_SUCCESS || rb != CUDA_ERROR_OUT_OF_MEMORY || t.r2 != CUDA_SUCCESS) {
    printf("  FAIL: expected T's through, this thread's refused, T's again through\n");
    failed++;
  }
  cuGraphExecDestroy(a);
  cuGraphExecDestroy(b);
  trim_pool();
  return failed;
}

/* --------------------------------------------------------------------- [X] */
/* S1 runs a large graph and is synchronized; then, parked, a small one. A stream keeps
 * counting the largest graph it ran while busy (the driver reuses its blocks only on that
 * stream), until something shows it finished: the synchronize does. So a graph on S2 can
 * reuse all but the small one, and goes through with the headroom taken. */
typedef CUresult (CUDAAPI *ctx_sync_explicit_t)(CUcontext);

static int sync_settles(int whole_ctx, ctx_sync_explicit_t explicit_sync) {
  CUcontext target = NULL, caller = NULL;
  if (explicit_sync) {
    CHECK_DRV_API(cuCtxGetCurrent(&target));
    CHECK_DRV_API(CUCTX_CREATE(&caller, 0, g_dev));
    CHECK_DRV_API(cuCtxSetCurrent(target));
  }
  trim_pool();
  size_t room = headroom(), big[1] = {room / 2}, small[1] = {room / 8}, mid[1] = {room / 4};
  int failed = 0;
  CUstream s1 = NULL, s2 = NULL;
  CHECK_DRV_API(cuStreamCreate(&s1, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamCreate(&s2, CU_STREAM_NON_BLOCKING));
  CUgraphExec gb = sized_graph(big, 1, 1), gs = sized_graph(small, 1, 1), gm = sized_graph(mid, 1, 1);
  if (gb == NULL || gs == NULL || gm == NULL) { printf("  FAIL: could not build the graphs\n"); return 1; }
  if (explicit_sync) {
    /* Allocation graphs on two streams make the target launch event-backed. */
    CHECK_DRV_API(cuGraphLaunch(gs, s2));
    CHECK_DRV_API(cuStreamSynchronize(s2));
    CHECK_DRV_API(cuDeviceGraphMemTrim(g_dev));
  }
  keep_busy();
  hold(s1);
  CUresult r1 = cuGraphLaunch(gb, s1);
  g_release = 1;
  CUresult rs;
  if (explicit_sync) {
    CHECK_DRV_API(cuCtxSetCurrent(caller));
    rs = explicit_sync(target);
    CUcontext current;
    CHECK_DRV_API(cuCtxGetCurrent(&current));
    failed |= current != caller;
    CHECK_DRV_API(cuCtxSetCurrent(target));
  } else {
    rs = whole_ctx ? cuCtxSynchronize() : cuStreamSynchronize(s1);
  }
  hold(s1);
  CUresult r2 = cuGraphLaunch(gs, s1);
  CUdeviceptr filler = fill_leaving(mid[0] / 2);
  CUresult r3 = cuGraphLaunch(gm, s2);
  g_release = 1;
  cuStreamSynchronize(s1);
  cuStreamSynchronize(s2);
  if (filler) cuMemFree(filler);
  describe(whole_ctx ? "cuCtxSynchronize (after the large graph)" : "cuStreamSynchronize (after the large graph)", rs);
  describe("cuGraphLaunch (S2, S1 busy with the small one)", r3);
  if (r1 != CUDA_SUCCESS || rs != CUDA_SUCCESS || r2 != CUDA_SUCCESS || r3 != CUDA_SUCCESS) {
    printf("  FAIL: expected all through, S1 counting only its small graph\n");
    failed++;
  }
  cuGraphExecDestroy(gb);
  cuGraphExecDestroy(gs);
  cuGraphExecDestroy(gm);
  cuStreamDestroy(s1);
  cuStreamDestroy(s2);
  if (caller) CHECK_DRV_API(cuCtxDestroy(caller));
  trim_pool();
  return failed;
}

static int synchronize_settles(void) {
  int failed = 0;
  printf("  (stream)\n");
  failed += sync_settles(0, NULL);
  printf("  (context)\n");
  failed += sync_settles(1, NULL);
  return failed;
}

/* --------------------------------------------------------------------- [Y] */
#define MANY_STREAMS 70
/* 70 parked streams, each with a graph of its own launched on it (execs differ: a graph
 * relaunched is not counted against itself). With the headroom then taken, a 71st on a
 * stream of its own cannot reuse any of theirs: refused. A table of 32 records dropped
 * the oldest, and lent their memory out. 70 is past the 64 records kept before an idle
 * one is recycled, too: running ones never are. */
static int many_streams_count(void) {
  trim_pool();
  size_t one[1] = {32u << 20};
  int failed = 0, made = 0;
  CUstream st[MANY_STREAMS + 1];
  CUgraphExec ex[MANY_STREAMS + 1];
  memset(st, 0, sizeof(st));
  memset(ex, 0, sizeof(ex));
  for (int i = 0; i <= MANY_STREAMS; i++) {
    if (cuStreamCreate(&st[i], CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS || (ex[i] = sized_graph(one, 1, 1)) == NULL) break;
    made++;
  }
  if (made <= MANY_STREAMS || headroom() < (MANY_STREAMS + 8) * one[0]) {
    printf("  FAIL: could not set up %d streams and graphs\n", MANY_STREAMS + 1);
    failed = 1;
  } else {
    keep_busy();
    g_release = 0;
    int through = 0;
    for (int i = 0; i < MANY_STREAMS; i++) {
      if (cuLaunchHostFunc(st[i], hold_stream, NULL) != CUDA_SUCCESS) g_release = 1;
      through += cuGraphLaunch(ex[i], st[i]) == CUDA_SUCCESS;
    }
    CUdeviceptr filler = fill_leaving(one[0] / 2);
    CUresult r = cuGraphLaunch(ex[MANY_STREAMS], st[MANY_STREAMS]);
    g_release = 1;
    cuCtxSynchronize();
    if (filler) cuMemFree(filler);
    printf("  %d of %d launched on parked streams\n", through, MANY_STREAMS);
    describe("cuGraphLaunch (one stream more, the headroom taken)", r);
    if (through != MANY_STREAMS || r != CUDA_ERROR_OUT_OF_MEMORY) {
      printf("  FAIL: expected all of them through and the last refused\n");
      failed = 1;
    }
  }
  for (int i = 0; i <= MANY_STREAMS; i++) {
    if (ex[i] != NULL) cuGraphExecDestroy(ex[i]);
    if (st[i] != NULL) cuStreamDestroy(st[i]);
  }
  trim_pool();
  return failed;
}

/* --------------------------------------------------------------------- [Z] */
/* A graph allocating sizes[i] on devs[i], each freed after. */
static CUgraphExec devices_graph(const CUdevice *devs, const size_t *sizes, int n) {
  CUgraph g = NULL;
  CUgraphNode prev = NULL;
  CUgraphExec ex = NULL;
  if (cuGraphCreate(&g, 0) != CUDA_SUCCESS) return NULL;
  for (int i = 0; i < n; i++) {
    CUDA_MEM_ALLOC_NODE_PARAMS ap;
    memset(&ap, 0, sizeof(ap));
    ap.poolProps.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
    ap.poolProps.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
    ap.poolProps.location.id = devs[i];
    ap.bytesize = sizes[i];
    CUgraphNode an = NULL, fn = NULL;
    if (cuGraphAddMemAllocNode(&an, g, prev ? &prev : NULL, prev ? 1 : 0, &ap) != CUDA_SUCCESS ||
        cuGraphAddMemFreeNode(&fn, g, &an, 1, ap.dptr) != CUDA_SUCCESS) {
      cuGraphDestroy(g);
      return NULL;
    }
    prev = fn;
  }
  if (cuGraphInstantiateWithFlags(&ex, g, 0) != CUDA_SUCCESS) ex = NULL;
  cuGraphDestroy(g);
  return ex;
}

/* With another context current, a graph launched on this context's parked stream S1: its
 * event has to be of S1's context. Then, this context current again, a graph as large on
 * S2 with the headroom taken: refused. Made in the current context, the event did not take
 * on S1, and the launch went uncounted. On two devices, a graph allocating a little on the
 * first and much on the second, parked; then one as large on the second, on another
 * stream, with that device's headroom taken: refused. Only the first device was counted.
 * Contexts are made and headroom taken before parking: either takes long enough to make
 * the next launch one after an idle gap (see keep_busy). */
static int other_context_count(CUcontext ctx, CUstream s1, CUstream s2, int failed_destroy) {
  int failed = 0;
  trim_pool();
  size_t x = headroom() / 4, one[1] = {x};
  CUgraphExec a = sized_graph(one, 1, 1), b = sized_graph(one, 1, 1);
  if (a == NULL || b == NULL) { printf("  FAIL: could not build the graphs\n"); return 1; }
  CUcontext other = NULL;
  CHECK_DRV_API(CUCTX_CREATE(&other, 0, g_dev));
  cuCtxSetCurrent(ctx);
  if (failed_destroy) {
    /* The running-pool tracker starts recording events after a second stream
     * uses the device. This isolated case has no earlier Graph launches. */
    CHECK_DRV_API(cuGraphLaunch(b, s2));
    CHECK_DRV_API(cuStreamSynchronize(s2));
    trim_pool();
  }
  CUdeviceptr filler = fill_leaving(x * 3 / 2);   /* a's x, then half of b's */
  keep_busy();
  hold(s1);
  cuCtxSetCurrent(other);
  double t0 = now_s();
  CUresult ra = cuGraphLaunch(a, s1);
  double took = now_s() - t0;
  CUresult destroy = CUDA_SUCCESS;
  if (failed_destroy) {
    CUresult (*legacy_destroy)(CUcontext) = dlsym(RTLD_DEFAULT, "cuCtxDestroy");
    destroy = legacy_destroy == NULL ? CUDA_ERROR_NOT_FOUND : legacy_destroy(ctx);
    if (destroy != CUDA_ERROR_INVALID_CONTEXT) {
      g_release = 1;
      printf("  FAIL: legacy destroy of a non-current context returned %d\n", destroy);
      return 1;
    }
  }
  cuCtxSetCurrent(ctx);
  CUresult rb = cuGraphLaunch(b, s2);
  g_release = 1;
  cuCtxSynchronize();
  if (filler) cuMemFree(filler);
  describe("cuGraphLaunch (S1 of this context, another current)", ra);
  describe("cuGraphLaunch (S2, this context current, headroom taken)", rb);
  if (ra != CUDA_SUCCESS) {
    printf("  (the driver refuses a launch on another context's stream: nothing to check)\n");
  } else if (took > 2.0) {
    printf("  FAIL: the launch on the parked stream waited %.1f s: not set up as meant\n", took);
    failed++;
  } else if (rb != CUDA_ERROR_OUT_OF_MEMORY) {
    printf("  FAIL: expected it refused, the graph on S1 counted\n");
    failed++;
  }
  if (failed_destroy && ra != CUDA_SUCCESS) failed++;
  cuCtxDestroy(other);
  cuCtxSetCurrent(ctx);
  cuGraphExecDestroy(a);
  cuGraphExecDestroy(b);
  trim_pool();
  return failed;
}

static int other_context_and_device_count(CUcontext ctx, int dual_only) {
  CUstream s1 = NULL, s2 = NULL;
  CHECK_DRV_API(cuStreamCreate(&s1, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuStreamCreate(&s2, CU_STREAM_NON_BLOCKING));
  int failed = dual_only ? 0 : other_context_count(ctx, s1, s2, 0);
  int count = 0;
  cuDeviceGetCount(&count);
  if (count < 2) {
    printf("  (second device: SKIP, needs 2 devices, have %d)\n", count);
  } else {
    CUdevice dev1;
    CHECK_DRV_API(cuDeviceGet(&dev1, g_dev == 0 ? 1 : 0));
    CUcontext octx = NULL, popped = NULL;
    CHECK_DRV_API(cuDevicePrimaryCtxRetain(&octx, dev1));
    cuDeviceGraphMemTrim(dev1);
    CHECK_DRV_API(cuCtxPushCurrent(octx));
    size_t y = headroom() / 4;
    CUdeviceptr filler1 = fill_leaving(y * 3 / 2);   /* g2's y, then half of g3's */
    CHECK_DRV_API(cuCtxPopCurrent(&popped));
    CUdevice both[2] = {g_dev, dev1}, second[1] = {dev1};
    size_t both_sizes[2] = {32u << 20, y}, second_sizes[1] = {y};
    CUgraphExec g2 = devices_graph(both, both_sizes, 2), g3 = devices_graph(second, second_sizes, 1);
    if (!filler1 || g2 == NULL || g3 == NULL) {
      printf("  FAIL: could not squeeze the peer or build the two-device graphs\n");
      failed++;
    } else {
      keep_busy();
      hold(s1);
      double t0 = now_s();
      CUresult r2 = cuGraphLaunch(g2, s1);
      double took = now_s() - t0;
      CUresult r3 = cuGraphLaunch(g3, s2);
      g_release = 1;
      CUresult sync = cuCtxSynchronize();
      describe("cuGraphLaunch (S1: a little on this device, much on the other)", r2);
      describe("cuGraphLaunch (S2: as much on the other, its headroom taken)", r3);
      if (took > 2.0) {
        printf("  FAIL: the launch on the parked stream waited %.1f s: not set up as meant\n", took);
        failed++;
      } else if (r2 != CUDA_SUCCESS || r3 != CUDA_ERROR_OUT_OF_MEMORY || sync != CUDA_SUCCESS) {
        printf("  FAIL: expected the first through and the second refused\n");
        failed++;
      } else {
        puts("dual graph peer reservation: PASS");
      }
    }
    CHECK_DRV_API(cuCtxPushCurrent(octx));
    if (filler1) cuMemFree(filler1);
    CHECK_DRV_API(cuCtxPopCurrent(&popped));
    if (g2 != NULL) cuGraphExecDestroy(g2);
    if (g3 != NULL) cuGraphExecDestroy(g3);
    cuDeviceGraphMemTrim(dev1);
    cuDevicePrimaryCtxRelease(dev1);
  }
  cuStreamDestroy(s1);
  cuStreamDestroy(s2);
  trim_pool();
  return failed;
}

typedef struct {
  CUcontext ctx;
  CUstream stream;
  size_t request;
  CUdeviceptr ptr;
  cuuint64_t reserved, used, after;
  int default_mode;
  CUresult result;
  int failed;
} trim_probe_t;

static int probe_pool(trim_probe_t *p) {
  CHECK_DRV_API(cuDeviceGetGraphMemAttribute(g_dev, CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT, &p->reserved));
  CHECK_DRV_API(cuDeviceGetGraphMemAttribute(g_dev, CU_GRAPH_MEM_ATTR_USED_MEM_CURRENT, &p->used));
  CUstreamCaptureMode mode = CU_STREAM_CAPTURE_MODE_RELAXED;
  CHECK_DRV_API(cuThreadExchangeStreamCaptureMode(&mode));
  if (preloaded()) {
    if (p->default_mode) CHECK_DRV_API(cuThreadExchangeStreamCaptureMode(&mode));
    p->result = cuMemAllocAsync(&p->ptr, p->request, p->stream);
    CUstreamCaptureMode check = CU_STREAM_CAPTURE_MODE_RELAXED;
    CHECK_DRV_API(cuThreadExchangeStreamCaptureMode(&check));
    if (check != (p->default_mode ? CU_STREAM_CAPTURE_MODE_GLOBAL : CU_STREAM_CAPTURE_MODE_RELAXED)) p->failed = 1;
    if (p->default_mode) mode = check;
  } else {
    p->result = cuDeviceGraphMemTrim(g_dev);
  }
  CHECK_DRV_API(cuThreadExchangeStreamCaptureMode(&mode));
  CHECK_DRV_API(cuDeviceGetGraphMemAttribute(g_dev, CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT, &p->after));
  return 0;
}

static void *probe_other_thread(void *arg) {
  trim_probe_t *p = arg;
  if (cuCtxSetCurrent(p->ctx) != CUDA_SUCCESS || probe_pool(p)) p->failed = 1;
  return NULL;
}

/* Exercise the driver directly without preload, and quota admission with it.
 * No synchronization on the capture stream until its graph has been ended. */
static int capture_trim_case(CUcontext ctx, CUstreamCaptureMode mode, int same, int pending, int default_mode) {
  trim_pool();
  const size_t bytes = 128u << 20;
  CUgraph warm = captured_graph(bytes), graph = NULL;
  CUgraphExec exec, replay;
  if (!warm) return 1;
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&exec, warm, 0));
  CHECK_DRV_API(cuGraphDestroy(warm));
  CHECK_DRV_API(launch_and_wait(exec));
  if (!pending) CHECK_DRV_API(cuGraphExecDestroy(exec));
  trim_probe_t p = {.ctx = ctx, .default_mode = default_mode};
  CHECK_DRV_API(cuStreamCreate(&p.stream, CU_STREAM_NON_BLOCKING));
  CUstream cap;
  CHECK_DRV_API(cuStreamCreate(&cap, CU_STREAM_NON_BLOCKING));
  CUdeviceptr filler = preloaded() ? fill_leaving(32u << 20) : 0;
  if (preloaded() && !filler) return 1;
  p.request = 80u << 20;
  if (pending) {
    hold(g_stream);
    CHECK_DRV_API(cuGraphLaunch(exec, g_stream));
  }
  CUdeviceptr tmp;
  CHECK_DRV_API(cuStreamBeginCapture(cap, mode));
  CHECK_DRV_API(cuMemAllocAsync(&tmp, 4u << 20, cap));
  CHECK_DRV_API(cuMemsetD8Async(tmp, 7, 4u << 20, cap));
  if (same) {
    if (probe_pool(&p)) p.failed = 1;
  } else {
    pthread_t thread;
    if (pthread_create(&thread, NULL, probe_other_thread, &p) != 0 || pthread_join(thread, NULL) != 0) abort();
  }
  CHECK_DRV_API(cuMemFreeAsync(tmp, cap));
  CHECK_DRV_API(cuStreamEndCapture(cap, &graph));
  printf("trim mode=%d same=%d pending=%d default=%d reserved=%llu used=%llu after=%llu result=%d\n",
         mode, same, pending, default_mode, (unsigned long long)p.reserved, (unsigned long long)p.used,
         (unsigned long long)p.after, p.result);
  int keep = preloaded() && (same || pending || default_mode);
  int failed = p.failed || p.reserved < bytes || p.result != (keep ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS) ||
               (keep ? p.after != p.reserved : p.after >= p.reserved);
  if (pending) {
    if (cuStreamQuery(g_stream) != CUDA_ERROR_NOT_READY) failed = 1;
    release();
    CHECK_DRV_API(cuGraphExecDestroy(exec));
  }
  if (p.ptr) CHECK_DRV_API(cuMemFreeAsync(p.ptr, p.stream));
  CHECK_DRV_API(cuStreamSynchronize(p.stream));
  if (filler) CHECK_DRV_API(cuMemFree(filler));
  CHECK_DRV_API(cuGraphInstantiateWithFlags(&replay, graph, 0));
  CHECK_DRV_API(launch_and_wait(replay));
  CHECK_DRV_API(cuGraphExecDestroy(replay));
  CHECK_DRV_API(cuGraphDestroy(graph));
  CHECK_DRV_API(cuStreamDestroy(cap));
  CHECK_DRV_API(cuStreamDestroy(p.stream));
  return failed;
}

static int capture_trim_cases(CUcontext ctx) {
  int failed = 0;
  for (int m = 0; m <= 2; m++) {
    failed += capture_trim_case(ctx, (CUstreamCaptureMode)m, 0, 0, 0);
    failed += capture_trim_case(ctx, (CUstreamCaptureMode)m, 1, 0, 0);
    if (preloaded()) {
      failed += capture_trim_case(ctx, (CUstreamCaptureMode)m, 0, 1, 0);
      failed += capture_trim_case(ctx, (CUstreamCaptureMode)m, 0, 0, 1);
    }
  }
  trim_pool();
  return failed;
}

int main(int argc, char **argv) {
  int trim_only = argc == 2 && strcmp(argv[1], "--capture-trim") == 0;
  int update_only = argc == 2 && strcmp(argv[1], "--update-pending") == 0;
  int sync_only = argc == 2 && strcmp(argv[1], "--update-after-sync") == 0;
  int lifetime_only = argc == 2 && strcmp(argv[1], "--upload-lifetime") == 0;
  int context_free_only = argc == 2 && strcmp(argv[1], "--context-free") == 0;
  int dual_only = argc == 2 && strcmp(argv[1], "--dual") == 0;
  int explicit_sync_only = argc == 2 && strcmp(argv[1], "--explicit-sync") == 0;
  int instantiate_upload_only = argc == 2 && strcmp(argv[1], "--instantiate-upload") == 0;
  int mixed_only = argc == 2 && strcmp(argv[1], "--mixed") == 0;
  int failed_destroy_only = argc == 2 && strcmp(argv[1], "--failed-legacy-destroy") == 0;
  if (argc != 1 && !trim_only && !update_only && !sync_only && !lifetime_only &&
      !context_free_only && !dual_only && !explicit_sync_only &&
      !instantiate_upload_only && !mixed_only && !failed_destroy_only) {
    fprintf(stderr, "Usage: %s [--context-free|--dual|--explicit-sync|--instantiate-upload|--mixed|"
                    "--failed-legacy-destroy|--update-pending|--update-after-sync|--upload-lifetime|--capture-trim]\n", argv[0]);
    return 1;
  }
  if (!preloaded() && !trim_only && !update_only && !sync_only && !lifetime_only) {
    printf("SKIP (needs LD_PRELOAD=libvgpu-control.so and a memory limit)\n");
    return VGPU_TEST_RC_SKIP;
  }
  CHECK_DRV_API(cuInit(0));
  if (dual_only) {
    int count;
    CHECK_DRV_API(cuDeviceGetCount(&count));
    if (count != 2) {
      puts("SKIP (requires exactly two visible GPUs)");
      return VGPU_TEST_RC_SKIP;
    }
  }
  CHECK_DRV_API(cuDeviceGet(&g_dev, TEST_DEVICE_ID));
  CUcontext ctx;
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, g_dev));
  CHECK_DRV_API(cuStreamCreate(&g_stream, CU_STREAM_NON_BLOCKING));
  if (trim_only) {
    int failed = capture_trim_cases(ctx);
    CHECK_DRV_API(cuStreamDestroy(g_stream));
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return vgpu_test_verdict(failed, 0);
  }
  if (lifetime_only) {
    int failed = 0;
    for (int params = 0; params <= 1; params++) {
      for (int i = 0; i < 3; i++) failed += upload_lifetime(params, UPLOAD_ONLY);
      for (int scenario = UPLOAD_UPDATE; scenario <= UPLOAD_AGAIN; scenario++) {
        failed += upload_lifetime(params, scenario);
      }
    }
    CHECK_DRV_API(cuStreamDestroy(g_stream));
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return vgpu_test_verdict(failed, 0);
  }
  if (sync_only) {
    int failed = update_pending(0, UPDATE_AFTER_SYNC);
    CHECK_DRV_API(cuStreamDestroy(g_stream));
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return vgpu_test_verdict(failed, 0);
  }
  if (update_only) {
    int failed = 0;
    for (int legacy = 0; legacy <= 1; legacy++) {
      for (int order = UPDATE_LAST; order >= UPDATE_ALONE; order--) failed += update_pending(legacy, order);
    }
    CHECK_DRV_API(cuStreamDestroy(g_stream));
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return vgpu_test_verdict(failed, 0);
  }
  if (failed_destroy_only) {
    CUstream peer_stream;
    CHECK_DRV_API(cuStreamCreate(&peer_stream, CU_STREAM_NON_BLOCKING));
    int failed = other_context_count(ctx, g_stream, peer_stream, 1);
    CHECK_DRV_API(cuStreamDestroy(peer_stream));
    CHECK_DRV_API(cuStreamDestroy(g_stream));
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return vgpu_test_verdict(failed, 0);
  }
  if (instantiate_upload_only || mixed_only) {
    int failed = mixed_only ? mixed_graph_admission() : instantiate_upload_admission();
    CHECK_DRV_API(cuStreamDestroy(g_stream));
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return vgpu_test_verdict(failed, 0);
  }
  if (explicit_sync_only) {
    void *driver = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!driver || !dlsym(driver, "cuCtxSynchronize_v2")) {
      puts("SKIP (driver does not export cuCtxSynchronize_v2)");
      return VGPU_TEST_RC_SKIP;
    }
    ctx_sync_explicit_t sync = dlsym(RTLD_DEFAULT, "cuCtxSynchronize_v2");
    if (!sync) sync = dlsym(driver, "cuCtxSynchronize_v2");
    printf("[X] explicit synchronize with another context current\n");
    int failed = sync_settles(1, sync);
    CHECK_DRV_API(cuStreamDestroy(g_stream));
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return vgpu_test_verdict(failed, 0);
  }
  if (dual_only) {
    int failures = multi_device_checked();
    failures += other_context_and_device_count(ctx, 1);
    trim_pool();
    CHECK_DRV_API(cuStreamDestroy(g_stream));
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return vgpu_test_verdict(failures != 0, 0);
  }

  printf("[AA] a graph free survives destruction of the freeing context\n");
  int context_free_result = external_graph_free_after_context_destroy(ctx);
  int skipped = context_free_result == VGPU_TEST_RC_SKIP;
  int failures = context_free_result != 0 && !skipped;
  int rc;
#define RUN_CASE(title, call) do { printf(title "\n"); rc = (call); failures += rc > 0 ? rc : 0; } while (0)
  if (context_free_only) goto done;
  RUN_CASE("[A] launch refused while the headroom is taken, accepted once freed", launch_admission());
  RUN_CASE("[B] a replay of an already-mapped graph is never refused", steady_replay_not_refused());
  RUN_CASE("[C] cuGraphUpload refused / accepted", upload_admission());
  RUN_CASE("[C] upload-only backing is reclaimable", upload_lifetime(0, UPLOAD_ONLY));
  RUN_CASE("[C] reupload preserves one live output", upload_lifetime(1, UPLOAD_AGAIN));
  RUN_CASE("[D] instantiate with the UPLOAD flag refused / accepted", instantiate_upload_admission());
  RUN_CASE("[AB] mixed alloc/memset/kernel/memcpy graph admission", mixed_graph_admission());
  RUN_CASE("[E] a hand-built alloc-node graph's launch refused / accepted", hand_built_admission());
  RUN_CASE("[F] only the pool's growth is checked", growth_only());
  RUN_CASE("[G] a trim makes the next launch checked again", trim_rechecks());
  RUN_CASE("[H] a graph allocating on two devices is checked on each", multi_device_checked());
  RUN_CASE("[I] graphs past what a fixed table of 256 held are still checked", many_live_graphs());
  RUN_CASE("[J] graphs stay checked in a process cycling contexts and execs", context_teardown_frees_records(ctx));
  RUN_CASE("[K] an update under another context leaves the exec's record", update_keeps_owner());
  static const struct { CUstreamCaptureMode mode; const char *name; } modes[] = {
    {CU_STREAM_CAPTURE_MODE_GLOBAL, "global"},
    {CU_STREAM_CAPTURE_MODE_THREAD_LOCAL, "thread-local"},
    {CU_STREAM_CAPTURE_MODE_RELAXED, "relaxed"},
  };
  for (int m = 0; m < 3; m++) {
    g_mode = modes[m].mode;
    printf("(capture mode %s)\n", modes[m].name);
    RUN_CASE("[L] an idle pool counts for what is captured next", idle_pool_counts());
    RUN_CASE("[N] what one capture already charged counts as held by the pool", capture_charges_in_pool());
  }
  g_mode = CU_STREAM_CAPTURE_MODE_RELAXED;
  RUN_CASE("[M] temporaries reused inside a graph are not checked as their sum", temporaries_are_reused());
  RUN_CASE("[P] the pool memory of a graph running on another stream is not lent out", running_graph_counts());
  RUN_CASE("[P] an updated exec cannot borrow another exec's pending peak", update_pending(0, UPDATE_LAST));
  RUN_CASE("[O] blocks a graph leaves allocated are not lent out again", held_blocks_count());
  RUN_CASE("[Q] parallel branches do not reuse each other's blocks", parallel_branches_count());
  RUN_CASE("[R] an open capture is left alone", captures_left_alone(ctx));
  RUN_CASE("[R] reclaim a retired pool beside another thread's capture", capture_trim_cases(ctx));
  RUN_CASE("[S] captures begun while launches go on are left alone", captures_begun_during_launches(ctx));
  RUN_CASE("[T] an idle-gap launch waiting for its stream holds nothing off", gap_wait_holds_nothing(ctx));
  RUN_CASE("[U] a full stream elsewhere holds no launch off", full_stream_holds_nothing());
  RUN_CASE("[V] a launch counts as running from its admission on", launch_counts_from_admission());
  RUN_CASE("[W] the per-thread default stream is a stream of its own per thread", per_thread_stream_counts(ctx));
  RUN_CASE("[X] a synchronize settles what it waited for", synchronize_settles());
  RUN_CASE("[Y] graphs running on more than 32 streams are all counted", many_streams_count());
  RUN_CASE("[Z] another context's stream, and a graph's second device, are counted", other_context_and_device_count(ctx, 0));
#undef RUN_CASE
done:
  trim_pool();
  cuStreamDestroy(g_stream);
  cuCtxDestroy(ctx);
  int verdict = vgpu_test_verdict(failures, skipped);
  return verdict;
}
