/*
 * A large local frame can grow the context stack during the first launch.
 * Run without preload for residency, or with preload and "quota" for admission.
 */
#include <cuda.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "test_utils.h"

static const char ptx[] =
    ".version 6.0\n.target sm_30\n.address_size 64\n"
    ".visible .entry stack_probe(.param .u64 output) {\n"
    ".local .align 16 .b8 frame[65536];\n"
    ".reg .u32 t, v; .reg .u64 p, q;\n"
    "mov.u32 t, %tid.x; cvt.u64.u32 q, t; shl.b64 q, q, 2;\n"
    "mov.u64 p, frame; add.u64 p, p, q;\n"
    "st.local.u32 [p], t; ld.local.u32 v, [p];\n"
    "add.u32 v, v, 1; ld.param.u64 p, [output]; add.u64 p, p, q;\n"
    "st.global.u32 [p], v; ret; }\n";

static CUresult sample(const char *stage, size_t *room, size_t *stack) {
  size_t total;
  CHECK_DRV_API(cuMemGetInfo(room, &total));
  CHECK_DRV_API(cuCtxGetLimit(stack, CU_LIMIT_STACK_SIZE));
  printf("%s: free=%zu stack=%zu\n", stage, *room, *stack);
  return CUDA_SUCCESS;
}

static CUresult instantiate(CUgraphExec *exec, CUgraph graph, CUstream stream) {
  if (getenv("VGPU_PROBE_INSTANTIATE_PARAMS") == NULL) {
    return cuGraphInstantiateWithFlags(exec, graph, 0);
  }
  CUDA_GRAPH_INSTANTIATE_PARAMS params = {0};
  if (getenv("VGPU_PROBE_INSTANTIATE_UPLOAD") != NULL) {
    params.flags = CUDA_GRAPH_INSTANTIATE_FLAG_UPLOAD;
    params.hUploadStream = stream;
  }
  CUresult ret = cuGraphInstantiateWithParams(exec, graph, &params);
  if (ret == CUDA_ERROR_OUT_OF_MEMORY && params.result_out == CUDA_GRAPH_INSTANTIATE_SUCCESS) {
    fprintf(stderr, "instantiate returned OOM with a success status\n");
    return CUDA_ERROR_UNKNOWN;
  }
  return ret;
}

static int run_graph(CUfunction fn, CUdeviceptr dst, int quota, int foreign) {
  size_t room, stack, initial_room, initial_stack;
  CHECK_DRV_API(cuMemsetD32(dst, 0, 128));
  CHECK_DRV_API(cuCtxSynchronize());
  CUstream stream;
  CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(sample("before capture", &room, &stack));
  CHECK_DRV_API(cuStreamBeginCapture(stream, CU_STREAM_CAPTURE_MODE_GLOBAL));
  CUdeviceptr scratch = 0;
  if (getenv("VGPU_PROBE_CAPTURE_ALLOC") != NULL) {
    CHECK_DRV_API(cuMemAllocAsync(&scratch, (size_t)8 << 20, stream));
  }
  void *params[] = {&dst};
  CHECK_DRV_API(cuLaunchKernel(fn, 1, 1, 1, 128, 1, 1, 0, stream, params, NULL));
  if (scratch != 0) CHECK_DRV_API(cuMemFreeAsync(scratch, stream));
  CUgraph graph;
  CHECK_DRV_API(cuStreamEndCapture(stream, &graph));
  if (getenv("VGPU_PROBE_CHILD_GRAPH") != NULL) {
    CUgraph parent;
    CUgraphNode node;
    CHECK_DRV_API(cuGraphCreate(&parent, 0));
    CHECK_DRV_API(cuGraphAddChildGraphNode(&node, parent, NULL, 0, graph));
    CHECK_DRV_API(cuGraphDestroy(graph));
    graph = parent;
  }
  CHECK_DRV_API(sample("after capture", &initial_room, &initial_stack));
  CUcontext owner = NULL, other = NULL;
  CUdevice dev;
  CHECK_DRV_API(cuCtxGetDevice(&dev));
  if (foreign) {
    CHECK_DRV_API(cuCtxGetCurrent(&owner));
    CHECK_DRV_API(CUCTX_CREATE(&other, 0, dev));
    CHECK_DRV_API(sample("other context before instantiate", &room, &stack));
  }
  int failed = 0;
  CUgraphExec exec = NULL;
  if (quota) {
    if (foreign) {
      CHECK_DRV_API(cuCtxSetCurrent(owner));
      CHECK_DRV_API(sample("owner after creating the second context", &initial_room, &initial_stack));
    }
    const size_t leave = (size_t)400 << 20;
    CUdeviceptr filler;
    if (initial_room <= leave || cuMemAlloc(&filler, initial_room - leave) != CUDA_SUCCESS) {
      printf("SKIP (could not fill the graph context quota)\n");
      CHECK_DRV_API(cuGraphDestroy(graph));
      CHECK_DRV_API(cuStreamDestroy(stream));
      return VGPU_TEST_RC_SKIP;
    }
    CHECK_DRV_API(sample("before limited instantiate", &initial_room, &initial_stack));
    cuuint64_t pool_before = 0;
    if (scratch != 0) {
      CHECK_DRV_API(cuDeviceGetGraphMemAttribute(dev, CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT, &pool_before));
    }
    if (foreign) CHECK_DRV_API(cuCtxSetCurrent(other));
    CUresult ret = instantiate(&exec, graph, stream);
    if (foreign) {
      CUcontext current;
      CHECK_DRV_API(cuCtxGetCurrent(&current));
      failed |= current != other;
      CHECK_DRV_API(cuCtxGetLimit(&stack, CU_LIMIT_STACK_SIZE));
      size_t other_stack = stack;
      CHECK_DRV_API(cuCtxSetCurrent(owner));
      CHECK_DRV_API(cuCtxGetLimit(&stack, CU_LIMIT_STACK_SIZE));
      printf("foreign stack=%zu owner stack=%zu\n", other_stack, stack);
      failed |= other_stack != initial_stack;
    }
    CHECK_DRV_API(sample("after limited instantiate", &room, &stack));
    printf("limited instantiate=%d, exec=%p\n", ret, (void *)exec);
    if (scratch != 0 && ret == CUDA_ERROR_OUT_OF_MEMORY && exec == NULL) {
      cuuint64_t pool_after = 0, pool_used = 0;
      CHECK_DRV_API(cuStreamSynchronize(stream));
      CHECK_DRV_API(cuDeviceGetGraphMemAttribute(dev, CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT, &pool_after));
      CHECK_DRV_API(cuDeviceGetGraphMemAttribute(dev, CU_GRAPH_MEM_ATTR_USED_MEM_CURRENT, &pool_used));
      printf("graph pool reserved before=%llu after=%llu used=%llu\n",
             (unsigned long long)pool_before, (unsigned long long)pool_after, (unsigned long long)pool_used);
      failed |= room < initial_room &&
                 (pool_after < pool_before || initial_room - room > pool_after - pool_before);
      CHECK_DRV_API(cuDeviceGraphMemTrim(dev));
      CHECK_DRV_API(sample("after trimming the idle graph pool", &room, &stack));
      CHECK_DRV_API(cuDeviceGetGraphMemAttribute(dev, CU_GRAPH_MEM_ATTR_USED_MEM_CURRENT, &pool_used));
      failed |= pool_used != 0;
    }
    failed |= ret != CUDA_ERROR_OUT_OF_MEMORY || exec != NULL || stack != initial_stack ||
             (room < initial_room && initial_room - room > ((size_t)16 << 20));
    if (ret == CUDA_SUCCESS) {
      CHECK_DRV_API(cuGraphExecDestroy(exec));
      CHECK_DRV_API(sample("after destroying the unexpected exec", &room, &stack));
      CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_STACK_SIZE, initial_stack));
      CHECK_DRV_API(sample("after restoring the stack", &room, &stack));
      exec = NULL;
    }
    CHECK_DRV_API(cuMemFree(filler));
    if (foreign) CHECK_DRV_API(cuCtxSetCurrent(other));
  }
  CHECK_DRV_API(instantiate(&exec, graph, stream));
  if (foreign) {
    CHECK_DRV_API(sample("other context after instantiate", &room, &stack));
    CHECK_DRV_API(cuCtxSetCurrent(owner));
  }
  CHECK_DRV_API(sample("after instantiate", &room, &stack));
  CHECK_DRV_API(cuGraphUpload(exec, stream));
  CHECK_DRV_API(sample("after upload", &room, &stack));
  CHECK_DRV_API(cuStreamSynchronize(stream));
  CHECK_DRV_API(sample("after upload synchronize", &room, &stack));
  CHECK_DRV_API(cuGraphLaunch(exec, stream));
  CHECK_DRV_API(sample("after graph launch", &room, &stack));
  CHECK_DRV_API(cuStreamSynchronize(stream));
  CHECK_DRV_API(sample("after graph synchronize", &room, &stack));
  unsigned int output[128];
  CHECK_DRV_API(cuMemcpyDtoH(output, dst, sizeof(output)));
  CHECK_DRV_API(cuGraphExecDestroy(exec));
  CHECK_DRV_API(cuGraphDestroy(graph));
  CHECK_DRV_API(cuStreamDestroy(stream));
  if (other != NULL) CHECK_DRV_API(cuCtxDestroy(other));
  for (unsigned int i = 0; i < 128; i++) {
    if (output[i] != i + 1) {
      fprintf(stderr, "invalid graph output[%u]=%u\n", i, output[i]);
      return 1;
    }
  }
  return failed;
}

static int run_mixed_graph(CUfunction fn, CUdeviceptr dst) {
  CUcontext first, second;
  CUdevice dev;
  CHECK_DRV_API(cuCtxGetCurrent(&first));
  CHECK_DRV_API(cuCtxGetDevice(&dev));
  CHECK_DRV_API(CUCTX_CREATE(&second, 0, dev));
  CUmodule mod;
  CUfunction second_fn;
  CUjit_option jit = CU_JIT_OPTIMIZATION_LEVEL;
  void *level = NULL;
  CHECK_DRV_API(cuModuleLoadDataEx(&mod, ptx, 1, &jit, &level));
  CHECK_DRV_API(cuModuleGetFunction(&second_fn, mod, "stack_probe"));
  CUdeviceptr second_dst;
  CHECK_DRV_API(cuMemAlloc(&second_dst, 128 * sizeof(unsigned int)));
  CUgraph graph;
  CHECK_DRV_API(cuGraphCreate(&graph, 0));
  CUgraphNode nodes[2];
  const CUcontext contexts[] = {first, second};
  const CUfunction functions[] = {fn, second_fn};
  CUdeviceptr outputs[] = {dst, second_dst};
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuCtxSetCurrent(contexts[i]));
    void *args[] = {&outputs[i]};
    CUDA_KERNEL_NODE_PARAMS params = {
      .func = functions[i], .gridDimX = 1, .gridDimY = 1, .gridDimZ = 1,
      .blockDimX = 128, .blockDimY = 1, .blockDimZ = 1, .kernelParams = args
    };
    CHECK_DRV_API(cuGraphAddKernelNode(&nodes[i], graph, i ? nodes : NULL, i != 0, &params));
  }
  size_t room, stack, old_stack[2];
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuCtxSetCurrent(contexts[i]));
    CHECK_DRV_API(cuMemsetD32(outputs[i], 0, 128));
    CHECK_DRV_API(cuCtxSynchronize());
    CHECK_DRV_API(cuCtxGetLimit(&old_stack[i], CU_LIMIT_STACK_SIZE));
  }
  CHECK_DRV_API(sample("before filling", &room, &stack));
  const size_t leave = (size_t)1200 << 20;
  CUdeviceptr filler;
  if (room <= leave || cuMemAlloc(&filler, room - leave) != CUDA_SUCCESS) {
    printf("SKIP (could not fill the mixed-context quota)\n");
    return VGPU_TEST_RC_SKIP;
  }
  size_t before;
  CHECK_DRV_API(sample("before limited mixed instantiate", &before, &stack));
  CUgraphExec exec = NULL;
  CUresult ret = instantiate(&exec, graph, NULL);
  printf("mixed instantiate=%d, exec=%p\n", ret, (void *)exec);
  CHECK_DRV_API(sample("after limited mixed instantiate", &room, &stack));
  int failed = ret != CUDA_ERROR_OUT_OF_MEMORY || exec != NULL || room < before;
  if (ret == CUDA_SUCCESS) CHECK_DRV_API(cuGraphExecDestroy(exec));
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuCtxSetCurrent(contexts[i]));
    CHECK_DRV_API(cuCtxGetLimit(&stack, CU_LIMIT_STACK_SIZE));
    printf("context %d stack before=%zu after=%zu\n", i, old_stack[i], stack);
    failed |= stack != old_stack[i];
    if (ret == CUDA_SUCCESS) CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_STACK_SIZE, old_stack[i]));
  }
  CHECK_DRV_API(cuMemFree(filler));
  CHECK_DRV_API(instantiate(&exec, graph, NULL));
  CHECK_DRV_API(cuGraphLaunch(exec, NULL));
  CHECK_DRV_API(cuCtxSynchronize());
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuCtxSetCurrent(contexts[i]));
    unsigned int output[128];
    CHECK_DRV_API(cuMemcpyDtoH(output, outputs[i], sizeof(output)));
    for (unsigned int j = 0; j < 128; j++) {
      if (output[j] != j + 1) {
        fprintf(stderr, "wrong retry output in context %d at %u\n", i, j);
        failed = 1;
        break;
      }
    }
  }
  printf("mixed graph retry output checked for both contexts\n");
  CHECK_DRV_API(cuGraphExecDestroy(exec));
  CHECK_DRV_API(cuGraphDestroy(graph));
  CHECK_DRV_API(cuMemFree(second_dst));
  CHECK_DRV_API(cuModuleUnload(mod));
  CHECK_DRV_API(cuCtxDestroy(second));
  CHECK_DRV_API(cuCtxSetCurrent(first));
  return failed;
}

enum launch_mode { LAUNCH_STANDARD, LAUNCH_EXTENDED, LAUNCH_COOPERATIVE };

static CUresult submit(CUfunction fn, unsigned int threads, CUstream stream,
                       void **params, enum launch_mode mode, unsigned int shared) {
  if (mode == LAUNCH_COOPERATIVE) {
    return cuLaunchCooperativeKernel(fn, 1, 1, 1, threads, 1, 1, shared, stream, params);
  }
  if (mode == LAUNCH_EXTENDED) {
    CUlaunchConfig config = {
        .gridDimX = 1, .gridDimY = 1, .gridDimZ = 1,
        .blockDimX = threads, .blockDimY = 1, .blockDimZ = 1,
        .sharedMemBytes = shared,
        .hStream = stream,
    };
    return cuLaunchKernelEx(&config, fn, params, NULL);
  }
  return cuLaunchKernel(fn, 1, 1, 1, threads, 1, 1, shared, stream, params, NULL);
}

static double elapsed_us(struct timespec start, struct timespec end) {
  return (end.tv_sec - start.tv_sec) * 1e6 + (end.tv_nsec - start.tv_nsec) / 1e3;
}

static int run(CUfunction fn, CUdeviceptr dst, int quota, int preflight, int local,
               CUstream stream, enum launch_mode mode, CUcontext caller) {
  const size_t margin = (size_t)16 << 20;
  size_t initial_room, initial_stack, room, stack;
  CHECK_DRV_API(cuMemsetD32(dst, 0, 128));
  CHECK_DRV_API(cuCtxSynchronize());
  CHECK_DRV_API(sample("before launch", &initial_room, &initial_stack));
  CUdeviceptr filler = 0;
  if (quota) {
    size_t leave = (size_t)400 << 20;
    const char *headroom = getenv("VGPU_PROBE_LAUNCH_HEADROOM_MIB");
    if (headroom != NULL) {
      char *end;
      unsigned long long mib = strtoull(headroom, &end, 10);
      if (*headroom < '0' || *headroom > '9' || *end != '\0' || mib == 0 || mib > (SIZE_MAX >> 20)) {
        fprintf(stderr, "invalid VGPU_PROBE_LAUNCH_HEADROOM_MIB\n");
        return 2;
      }
      leave = (size_t)mib << 20;
    }
    if (initial_room <= leave || cuMemAlloc(&filler, initial_room - leave) != CUDA_SUCCESS) {
      printf("SKIP (could not fill the context quota)\n");
      return VGPU_TEST_RC_SKIP;
    }
    CHECK_DRV_API(sample("after filling", &initial_room, &initial_stack));
  }
  if (preflight) {
    CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_STACK_SIZE, (size_t)local));
    CHECK_DRV_API(sample("after explicit raise", &room, &stack));
    CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_STACK_SIZE, initial_stack));
    CHECK_DRV_API(sample("after explicit restore", &room, &stack));
    if (stack != initial_stack || (room < initial_room && initial_room - room > margin)) return 1;
  }
  void *params[] = {&dst};
  int max_threads;
  CHECK_DRV_API(cuFuncGetAttribute(&max_threads, CU_FUNC_ATTRIBUTE_MAX_THREADS_PER_BLOCK, fn));
  const unsigned int invalid_blocks[] = {0, (unsigned int)max_threads + 1};
  for (size_t i = 0; i < sizeof(invalid_blocks) / sizeof(invalid_blocks[0]); i++) {
    CUresult invalid = submit(fn, invalid_blocks[i], stream, params, mode, 0);
    CHECK_DRV_API(sample("after invalid launch", &room, &stack));
    printf("invalid launch (%u threads)=%d\n", invalid_blocks[i], invalid);
    if (invalid != CUDA_ERROR_INVALID_VALUE || stack != initial_stack ||
        (room < initial_room && initial_room - room > margin)) {
      if (filler) CHECK_DRV_API(cuMemFree(filler));
      return 1;
    }
  }
  CUresult invalid = submit(fn, 128, stream, params, mode, 1u << 30);
  CHECK_DRV_API(sample("after invalid dynamic shared memory", &room, &stack));
  CHECK_DRV_API(cuCtxSynchronize());
  unsigned int result[128];
  CHECK_DRV_API(cuMemcpyDtoH(result, dst, sizeof(result)));
  printf("invalid dynamic shared memory=%d\n", invalid);
  CUresult expected_invalid = mode == LAUNCH_COOPERATIVE ? CUDA_ERROR_COOPERATIVE_LAUNCH_TOO_LARGE
                                                         : CUDA_ERROR_INVALID_VALUE;
  int failed = invalid != expected_invalid || stack != initial_stack || room != initial_room;
  for (size_t i = 0; i < sizeof(result) / sizeof(result[0]); i++) {
    failed |= result[i] != 0;
  }
  size_t caller_stack = 0;
  if (caller != NULL) {
    CHECK_DRV_API(cuCtxPushCurrent(caller));
    CHECK_DRV_API(cuCtxGetLimit(&caller_stack, CU_LIMIT_STACK_SIZE));
  }
  struct timespec start, end;
  clock_gettime(CLOCK_MONOTONIC, &start);
  CUresult launch = submit(fn, 128, stream, params, mode, 0);
  clock_gettime(CLOCK_MONOTONIC, &end);
  printf("first_submit_us=%.3f\n", elapsed_us(start, end));
  int caller_preserved = 1;
  if (caller != NULL) {
    CUcontext popped;
    size_t after;
    CHECK_DRV_API(cuCtxGetLimit(&after, CU_LIMIT_STACK_SIZE));
    CHECK_DRV_API(cuCtxPopCurrent(&popped));
    caller_preserved = popped == caller && after == caller_stack;
    printf("caller stack before=%zu after=%zu preserved=%d\n", caller_stack, after, caller_preserved);
  }
  CHECK_DRV_API(sample("after launch", &room, &stack));
  CHECK_DRV_API(cuCtxSynchronize());
  CHECK_DRV_API(sample("after synchronize", &room, &stack));
  CHECK_DRV_API(cuMemcpyDtoH(result, dst, sizeof(result)));
  printf("launch=%d output[0]=%u output[127]=%u\n", launch, result[0], result[127]);
  int wrote = 1, untouched = 1;
  for (unsigned int i = 0; i < 128; i++) {
    wrote &= result[i] == i + 1;
    untouched &= result[i] == 0;
  }

  if (!quota) {
    if (launch == CUDA_SUCCESS && getenv("VGPU_PROBE_LAUNCH_TIMING") != NULL) {
      const int repeats = 1000;
      clock_gettime(CLOCK_MONOTONIC, &start);
      for (int i = 0; i < repeats; i++) {
        CHECK_DRV_API(submit(fn, 128, stream, params, mode, 0));
      }
      clock_gettime(CLOCK_MONOTONIC, &end);
      CHECK_DRV_API(cuCtxSynchronize());
      printf("repeat_submit_us=%.3f count=%d\n", elapsed_us(start, end) / repeats, repeats);
    }
    return failed || launch != CUDA_SUCCESS || !wrote || !caller_preserved ||
           stack <= initial_stack || room >= initial_room;
  }

  failed |= launch != CUDA_ERROR_OUT_OF_MEMORY || !untouched || !caller_preserved ||
                stack != initial_stack || room != initial_room;
  CHECK_DRV_API(cuMemFree(filler));
  CHECK_DRV_API(sample("after releasing filler", &room, &stack));
  CHECK_DRV_API(cuMemsetD32(dst, 0, 128));
  CHECK_DRV_API(cuCtxSynchronize());
  if (caller != NULL) CHECK_DRV_API(cuCtxPushCurrent(caller));
  CUresult retry = submit(fn, 128, stream, params, mode, 0);
  if (caller != NULL) {
    CUcontext popped;
    size_t after;
    CHECK_DRV_API(cuCtxGetLimit(&after, CU_LIMIT_STACK_SIZE));
    CHECK_DRV_API(cuCtxPopCurrent(&popped));
    failed |= popped != caller || after != caller_stack;
  }
  CHECK_DRV_API(retry);
  CHECK_DRV_API(cuCtxSynchronize());
  CHECK_DRV_API(cuMemcpyDtoH(result, dst, sizeof(result)));
  printf("retry output[0]=%u output[127]=%u\n", result[0], result[127]);
  for (unsigned int i = 0; i < 128; i++) {
    if (result[i] != i + 1) return 1;
  }
  return failed;
}

int main(int argc, char **argv) {
  int quota = argc == 2 && strcmp(argv[1], "quota") == 0;
  int preflight = argc == 2 && strcmp(argv[1], "preflight") == 0;
  int graph = argc == 2 && strcmp(argv[1], "graph") == 0;
  int mixed_quota = argc == 2 && strcmp(argv[1], "graph-mixed-quota") == 0;
  int foreign_quota = argc == 2 && strcmp(argv[1], "graph-foreign-quota") == 0;
  int graph_quota = foreign_quota || (argc == 2 && strcmp(argv[1], "graph-quota") == 0);
  int foreign = foreign_quota || (argc == 2 && strcmp(argv[1], "graph-foreign") == 0);
  if (argc > 2 || (argc == 2 && !quota && !preflight && !graph && !graph_quota && !foreign && !mixed_quota)) {
    fprintf(stderr, "usage: %s [quota|preflight|graph|graph-quota|graph-foreign|graph-foreign-quota|graph-mixed-quota]\n", argv[0]);
    return 1;
  }
  if (quota || graph_quota || mixed_quota) {
    VGPU_REQUIRE_PRELOAD();
  }
  CHECK_DRV_API(cuInit(0));
  CUdevice dev;
  CUcontext ctx;
  CHECK_DRV_API(cuDeviceGet(&dev, TEST_DEVICE_ID));
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, dev));
  CUdeviceptr dst;
  CHECK_DRV_API(cuMemAlloc(&dst, 128 * sizeof(unsigned int)));
  CUmodule mod;
  CUjit_option jit = CU_JIT_OPTIMIZATION_LEVEL;
  void *level = NULL;   /* Keep the local frame even if the JIT can fold the load. */
  CHECK_DRV_API(cuModuleLoadDataEx(&mod, ptx, 1, &jit, &level));
  CUfunction fn;
  CHECK_DRV_API(cuModuleGetFunction(&fn, mod, "stack_probe"));
  int local;
  CHECK_DRV_API(cuFuncGetAttribute(&local, CU_FUNC_ATTRIBUTE_LOCAL_SIZE_BYTES, fn));
  printf("local bytes=%d\n", local);
  CUstream stream = NULL;
  CUcontext caller = NULL;
  int foreign_launch = getenv("VGPU_PROBE_LAUNCH_FOREIGN") != NULL;
  if (!graph && !graph_quota && !foreign && !mixed_quota &&
      (foreign_launch || getenv("VGPU_PROBE_LAUNCH_STREAM") != NULL)) {
    CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
    if (foreign_launch) {
      CUcontext popped;
      CHECK_DRV_API(CUCTX_CREATE(&caller, 0, dev));
      CHECK_DRV_API(cuCtxPopCurrent(&popped));
      if (popped != caller) return 1;
    }
  }
  enum launch_mode mode = LAUNCH_STANDARD;
  if (getenv("VGPU_PROBE_LAUNCH_EX") != NULL) mode = LAUNCH_EXTENDED;
  if (getenv("VGPU_PROBE_LAUNCH_COOPERATIVE") != NULL) mode = LAUNCH_COOPERATIVE;
  int verdict = mixed_quota ? run_mixed_graph(fn, dst) :
                (graph || graph_quota || foreign) ? run_graph(fn, dst, graph_quota, foreign)
                                                 : run(fn, dst, quota, preflight, local, stream, mode, caller);
  if (caller != NULL) CHECK_DRV_API(cuCtxDestroy(caller));
  if (stream != NULL) CHECK_DRV_API(cuStreamDestroy(stream));
  CHECK_DRV_API(cuModuleUnload(mod));
  CHECK_DRV_API(cuMemFree(dst));
  CHECK_DRV_API(cuCtxDestroy(ctx));
  return verdict;
}
