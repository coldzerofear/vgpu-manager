/* Probe graph kernel/child ownership paths that may hide the affected context. */
#include <cuda.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "test_utils.h"

static const char ptx_format[] =
    ".version 6.0\n.target sm_30\n.address_size 64\n"
    ".visible .entry stack_probe(.param .u64 output) {\n"
    ".local .align 16 .b8 frame[%zu];\n"
    ".reg .u32 t, v; .reg .u64 p, q;\n"
    "mov.u32 t, %%tid.x; cvt.u64.u32 q, t; shl.b64 q, q, 2;\n"
    "mov.u64 p, frame; add.u64 p, p, q;\n"
    "st.local.u32 [p], t; ld.local.u32 v, [p];\n"
    "add.u32 v, v, 1; ld.param.u64 p, [output]; add.u64 p, p, q;\n"
    "st.global.u32 [p], v; ret; }\n";

static CUresult sample(const char *stage, size_t *room, size_t *stack) {
  size_t total;
  CUresult ret = cuMemGetInfo(&room[0], &total);
  if (ret != CUDA_SUCCESS) { printf("%s: cuMemGetInfo ret=%d\n", stage, ret); return ret; }
  ret = cuCtxGetLimit(&stack[0], CU_LIMIT_STACK_SIZE);
  printf("%s: free=%zu stack=%zu\n", stage, room[0], ret == CUDA_SUCCESS ? stack[0] : 0);
  return ret;
}

static CUresult add_kernel_graph(CUgraph graph, CUfunction fn, CUdeviceptr dst,
                                 CUgraphNode *out) {
  void *args[] = {&dst};
  CUDA_KERNEL_NODE_PARAMS p;
  memset(&p, 0, sizeof(p));
  p.func = fn;
  p.gridDimX = p.gridDimY = p.gridDimZ = 1;
  p.blockDimX = 128; p.blockDimY = 1; p.blockDimZ = 1;
  p.kernelParams = args;
  CUgraphNode node = NULL;
  return cuGraphAddKernelNode(out ? out : &node, graph, NULL, 0, &p);
}

static int inspect_node(const char *label, CUgraphNode node) {
  CUgraphNodeType type = (CUgraphNodeType)-1;
  CUresult tr = cuGraphNodeGetType(node, &type);
  CUDA_KERNEL_NODE_PARAMS kp;
  memset(&kp, 0, sizeof(kp));
  CUresult kr = cuGraphKernelNodeGetParams(node, &kp);
  printf("%s type_ret=%d type=%d kernel_get_ret=%d ctx=%p func=%p kern=%p\n",
         label, tr, (int)type, kr, (void *)kp.ctx, (void *)kp.func, (void *)kp.kern);
  return 0;
}

static int check_output(const char *label, CUdeviceptr dst) {
  unsigned int out[128];
  memset(out, 0, sizeof(out));
  CUresult ret = cuMemcpyDtoH(out, dst, sizeof(out));
  int ok = ret == CUDA_SUCCESS;
  for (unsigned int i = 0; ok && i < 128; i++) {
    if (out[i] != i + 1) ok = 0;
  }
  printf("%s output_ok=%d ret=%d out0=%u out127=%u\n", label, ok, ret, out[0], out[127]);
  return !ok;
}

static int check_zero(const char *label, CUdeviceptr dst) {
  unsigned int out[128];
  memset(out, 0, sizeof(out));
  CUresult ret = cuMemcpyDtoH(out, dst, sizeof(out));
  int ok = ret == CUDA_SUCCESS;
  for (unsigned int i = 0; ok && i < 128; i++) {
    if (out[i] != 0) ok = 0;
  }
  printf("%s output_zero=%d ret=%d\n", label, ok, ret);
  return !ok;
}

int main(int argc, char **argv) {
  const char *kind = argc > 1 ? argv[1] : "kern-null";
  int tight = argc > 2 && strcmp(argv[2], "tight") == 0;
  int dual = !strcmp(kind, "cond-dual");
  int conditional = dual || !strcmp(kind, "cond-cross");
  /* Keep the dual-device retry inside both quotas, with growth above the
   * 400 MiB left on the tight GPU. */
  size_t expected_stack = dual ? 8192 : 65536;
  char ptx[sizeof(ptx_format) + 16];
  snprintf(ptx, sizeof(ptx), ptx_format, expected_stack);
  setvbuf(stdout, NULL, _IONBF, 0);
  printf("case=%s tight=%d\n", kind, tight);
  if (tight) VGPU_REQUIRE_PRELOAD();
  CHECK_DRV_API(cuInit(0));
  CUdevice dev, other_dev;
  CUcontext ctx, other = NULL;
  CHECK_DRV_API(cuDeviceGet(&dev, TEST_DEVICE_ID));
  other_dev = dev;
  if (dual) {
    int count;
    CHECK_DRV_API(cuDeviceGetCount(&count));
    if (count != 2) {
      puts("SKIP (cond-dual requires exactly two visible GPUs)");
      return VGPU_TEST_RC_SKIP;
    }
    CHECK_DRV_API(cuDeviceGet(&other_dev, TEST_DEVICE_ID == 0 ? 1 : 0));
    printf("conditional devices: root=%d body=%d\n", dev, other_dev);
  }
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, dev));
  CUdeviceptr dst = 0, dst2 = 0, dst_other = 0;
  CHECK_DRV_API(cuMemAlloc(&dst, 128 * sizeof(unsigned int)));
  CHECK_DRV_API(cuMemsetD32(dst, 0, 128));
  CUmodule mod;
  CUjit_option jit = CU_JIT_OPTIMIZATION_LEVEL;
  void *level = NULL;
  CHECK_DRV_API(cuModuleLoadDataEx(&mod, ptx, 1, &jit, &level));
  CUfunction fn;
  CHECK_DRV_API(cuModuleGetFunction(&fn, mod, "stack_probe"));
  int local = 0;
  CHECK_DRV_API(cuFuncGetAttribute(&local, CU_FUNC_ATTRIBUTE_LOCAL_SIZE_BYTES, fn));
  printf("local bytes=%d\n", local);

  CUlibrary lib = NULL;
  CUkernel kernel = NULL;
  CUfunction lib_fn = NULL;
  if (!strncmp(kind, "kern", 4) || !strcmp(kind, "func-ctx-null")) {
    CHECK_DRV_API(cuLibraryLoadData(&lib, ptx, NULL, NULL, 0, NULL, NULL, 0));
    CHECK_DRV_API(cuLibraryGetKernel(&kernel, lib, "stack_probe"));
    CHECK_DRV_API(cuKernelGetFunction(&lib_fn, kernel));
  }

  size_t room, stack, initial_room, initial_stack;
  CHECK_DRV_API(sample("before graph", &room, &stack));
  initial_room = room; initial_stack = stack;

  CUgraph root;
  CHECK_DRV_API(cuGraphCreate(&root, 0));
  CUgraphNode top_node = NULL;
  int failed = 0;

  if (!strncmp(kind, "kern", 4) || !strcmp(kind, "func-ctx-null")) {
    void *args[] = {&dst};
    CUgraphNodeParams np;
    memset(&np, 0, sizeof(np));
    np.type = CU_GRAPH_NODE_TYPE_KERNEL;
    np.kernel.gridDimX = np.kernel.gridDimY = np.kernel.gridDimZ = 1;
    np.kernel.blockDimX = 128; np.kernel.blockDimY = 1; np.kernel.blockDimZ = 1;
    np.kernel.kernelParams = args;
    if (!strcmp(kind, "func-ctx-null")) {
      np.kernel.func = fn;
      np.kernel.kern = NULL;
      np.kernel.ctx = NULL;
    } else {
      np.kernel.func = NULL;
      np.kernel.kern = kernel;
      if (!strcmp(kind, "kern-null")) np.kernel.ctx = NULL;
      else {
        CHECK_DRV_API(CUCTX_CREATE(&other, 0, dev));
        CHECK_DRV_API(cuCtxSetCurrent(other));
        np.kernel.ctx = other;
      }
    }
    CUresult r = cuGraphAddNode(&top_node, root, NULL, 0, &np);
    if (other != NULL) CHECK_DRV_API(cuCtxSetCurrent(ctx));
    printf("add node ret=%d node=%p\n", r, (void *)top_node);
    failed |= r != CUDA_SUCCESS;
  } else if (!strcmp(kind, "graph-move") || !strcmp(kind, "graph-clone")) {
    CUgraph child;
    CHECK_DRV_API(cuGraphCreate(&child, 0));
    CHECK_DRV_API(add_kernel_graph(child, fn, dst, NULL));
    CUgraphNodeParams np;
    memset(&np, 0, sizeof(np));
    np.type = CU_GRAPH_NODE_TYPE_GRAPH;
    np.graph.graph = child;
    np.graph.ownership = !strcmp(kind, "graph-move") ? CU_GRAPH_CHILD_GRAPH_OWNERSHIP_MOVE
                                                    : CU_GRAPH_CHILD_GRAPH_OWNERSHIP_CLONE;
    CUresult r = cuGraphAddNode(&top_node, root, NULL, 0, &np);
    printf("add graph node ret=%d node=%p\n", r, (void *)top_node);
    failed |= r != CUDA_SUCCESS;
    CUgraph got = NULL;
    CUresult gr = cuGraphChildGraphNodeGetGraph(top_node, &got);
    printf("child get ret=%d got=%p original=%p\n", gr, (void *)got, (void *)child);
    if (strcmp(kind, "graph-move")) CHECK_DRV_API(cuGraphDestroy(child));
    else if (gr == CUDA_SUCCESS && got != NULL) {
      size_t count = 0;
      CUresult nr = cuGraphGetNodes(got, NULL, &count);
      printf("moved child nodes ret=%d count=%zu\n", nr, count);
    }
  } else if (conditional) {
    CHECK_DRV_API(CUCTX_CREATE(&other, 0, other_dev));
    CHECK_DRV_API(cuCtxSetCurrent(other));
    CHECK_DRV_API(cuMemAlloc(&dst_other, 128 * sizeof(unsigned int)));
    CHECK_DRV_API(cuMemsetD32(dst_other, 0, 128));
    CUmodule mod2;
    CHECK_DRV_API(cuModuleLoadDataEx(&mod2, ptx, 1, &jit, &level));
    CUfunction fn2;
    CHECK_DRV_API(cuModuleGetFunction(&fn2, mod2, "stack_probe"));
    /* Top-level kernel in ctx. */
    CHECK_DRV_API(cuCtxSetCurrent(ctx));
    CHECK_DRV_API(add_kernel_graph(root, fn, dst, &top_node));
    /* Conditional node and body kernel in other context. */
    CUgraphConditionalHandle handle = 0;
    CUresult hret = cuGraphConditionalHandleCreate(&handle, root, other, 1,
                                                   CU_GRAPH_COND_ASSIGN_DEFAULT);
    printf("handle create ret=%d handle=%llu\n", hret, (unsigned long long)handle);
    failed |= hret != CUDA_SUCCESS;
    CUgraphNodeParams np;
    memset(&np, 0, sizeof(np));
    np.type = CU_GRAPH_NODE_TYPE_CONDITIONAL;
    np.conditional.handle = handle;
    np.conditional.type = CU_GRAPH_COND_TYPE_IF;
    np.conditional.size = 1;
    np.conditional.phGraph_out = NULL;
    np.conditional.ctx = other;
    CUgraphNode cond_node = NULL;
    CUresult nr = cuGraphAddNode(&cond_node, root, NULL, 0, &np);
    CUgraph *bodies = np.conditional.phGraph_out;
    printf("add conditional ret=%d node=%p bodies=%p body0=%p\n", nr, (void *)cond_node,
           (void *)bodies, bodies ? (void *)bodies[0] : NULL);
    failed |= nr != CUDA_SUCCESS || bodies == NULL || bodies[0] == NULL;
    if (bodies && bodies[0]) {
      CHECK_DRV_API(cuCtxSetCurrent(other));
      CUresult kr = add_kernel_graph(bodies[0], fn2, dst_other, NULL);
      printf("body kernel ret=%d\n", kr);
      failed |= kr != CUDA_SUCCESS;
      CHECK_DRV_API(cuCtxSetCurrent(ctx));
    }
    CUgraphNodeType t1 = (CUgraphNodeType)-1, t2 = (CUgraphNodeType)-1;
    inspect_node("top-node", top_node);
    inspect_node("cond-node", cond_node);
    (void)t1; (void)t2;
  } else {
    fprintf(stderr, "unknown case\n");
    return 1;
  }

  if (top_node != NULL) inspect_node("top-node", top_node);

  CHECK_DRV_API(sample("before instantiate", &room, &stack));
  size_t before_room = room, before_stack = stack;
  size_t before_other_room = 0, before_other_stack = 0;
  size_t initial_other_room = 0;
  CUdeviceptr filler = 0;
  if (dual) {
    CHECK_DRV_API(cuCtxSetCurrent(other));
    CHECK_DRV_API(sample("before body device fill", &before_other_room, &before_other_stack));
    initial_other_room = before_other_room;
    CHECK_DRV_API(cuCtxSetCurrent(ctx));
  }
  if (tight) {
    const size_t leave = (size_t)(conditional && !dual ? 1200 : 400) << 20;
    size_t fill_room = dual ? before_other_room : before_room;
    if (dual) CHECK_DRV_API(cuCtxSetCurrent(other));
    if (fill_room <= leave || cuMemAlloc(&filler, fill_room - leave) != CUDA_SUCCESS) {
      printf("SKIP could not fill quota\n");
      return VGPU_TEST_RC_SKIP;
    }
    if (dual) {
      CHECK_DRV_API(sample("after body device fill", &before_other_room, &before_other_stack));
      CHECK_DRV_API(cuCtxSetCurrent(ctx));
    } else {
      CHECK_DRV_API(sample("after filling", &before_room, &before_stack));
    }
  }
  CUgraphExec exec = NULL;
  CUresult iret = cuGraphInstantiateWithFlags(&exec, root, 0);
  CHECK_DRV_API(sample("after instantiate", &room, &stack));
  size_t room_delta = before_room > room ? before_room - room : 0;
  printf("instantiate ret=%d exec=%p room_delta=%zu stack_delta=%ld\n",
         iret, (void *)exec, room_delta, (long)stack - (long)before_stack);
  if (tight) {
    int refused_ok = iret == CUDA_ERROR_OUT_OF_MEMORY && exec == NULL &&
                     room == before_room && stack == before_stack;
    printf("tight admission ok=%d\n", refused_ok);
    failed |= !refused_ok;
    if (exec != NULL) {
      cuGraphExecDestroy(exec);
      exec = NULL;
    }
    if (other != NULL) {
      size_t other_stack = 0;
      CHECK_DRV_API(cuCtxSetCurrent(other));
      CHECK_DRV_API(sample("other context after refusal", &room, &other_stack));
      failed |= dual ? other_stack != before_other_stack || room != before_other_room : other_stack != 1024;
      CHECK_DRV_API(cuCtxSetCurrent(ctx));
    }
    failed |= check_zero("dst-refused", dst);
    if (dst_other != 0) {
      CHECK_DRV_API(cuCtxSetCurrent(other));
      failed |= check_zero("dst2-refused", dst_other);
      CHECK_DRV_API(cuCtxSetCurrent(ctx));
    }
    if (filler) {
      if (dual) CHECK_DRV_API(cuCtxSetCurrent(other));
      CHECK_DRV_API(cuMemFree(filler));
      if (dual) CHECK_DRV_API(cuCtxSetCurrent(ctx));
      filler = 0;
      CHECK_DRV_API(sample("after free filler", &room, &stack));
    }
    CHECK_DRV_API(cuMemsetD32(dst, 0, 128));
    if (dst_other != 0) {
      CHECK_DRV_API(cuCtxSetCurrent(other));
      CHECK_DRV_API(cuMemsetD32(dst_other, 0, 128));
      CHECK_DRV_API(cuCtxSetCurrent(ctx));
    }
    exec = NULL;
    iret = cuGraphInstantiateWithFlags(&exec, root, 0);
    CHECK_DRV_API(sample("retry after free filler", &room, &stack));
    printf("retry instantiate ret=%d exec=%p stack=%zu\n", iret, (void *)exec, stack);
    if (iret == CUDA_SUCCESS && exec != NULL) {
      CHECK_DRV_API(cuGraphUpload(exec, NULL));
      CUresult lret = cuGraphLaunch(exec, NULL);
      CHECK_DRV_API(cuCtxSynchronize());
      printf("retry launch ret=%d\n", lret);
      failed |= lret != CUDA_SUCCESS;
      if (lret == CUDA_SUCCESS) {
        CHECK_DRV_API(cuCtxSetCurrent(ctx));
        failed |= check_output("dst", dst);
        if (dst_other != 0) {
          CHECK_DRV_API(cuCtxSetCurrent(other));
          failed |= check_output("dst2", dst_other);
          CHECK_DRV_API(cuCtxSetCurrent(ctx));
        }
      }
      CHECK_DRV_API(cuGraphExecDestroy(exec));
      CHECK_DRV_API(sample("retry after exec destroy", &room, &stack));
    } else {
      failed = 1;
    }
  } else if (iret == CUDA_SUCCESS && exec != NULL) {
    CHECK_DRV_API(cuGraphUpload(exec, NULL));
    CUresult lret = cuGraphLaunch(exec, NULL);
    CHECK_DRV_API(cuCtxSynchronize());
    printf("launch ret=%d\n", lret);
    failed |= lret != CUDA_SUCCESS;
    if (lret == CUDA_SUCCESS) {
      CHECK_DRV_API(cuCtxSetCurrent(ctx));
      failed |= check_output("dst", dst);
      if (dst_other != 0) {
        CHECK_DRV_API(cuCtxSetCurrent(other));
        failed |= check_output("dst2", dst_other);
        CHECK_DRV_API(cuCtxSetCurrent(ctx));
      }
    }
    CHECK_DRV_API(cuGraphExecDestroy(exec));
    CHECK_DRV_API(sample("after exec destroy", &room, &stack));
  } else {
    printf("RESULT instantiate failed ret=%d\n", iret);
    failed = 1;
  }
  if (filler) {
    CHECK_DRV_API(cuMemFree(filler));
    CHECK_DRV_API(sample("after free filler", &room, &stack));
  }
  if (stack != initial_stack) {
    CUresult sr = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, initial_stack);
    printf("restore stack ret=%d\n", sr);
    CHECK_DRV_API(sample("after restore", &room, &stack));
  }
  if (dual && tight) failed |= room != before_room || stack != before_stack;
  if (other != NULL) {
    size_t other_stack = 0;
    CHECK_DRV_API(cuCtxSetCurrent(other));
    CHECK_DRV_API(sample("other context after", &room, &other_stack));
    if (tight && iret == CUDA_SUCCESS && other_stack != expected_stack) {
      printf("other context stack after retry=%zu expected %zu\n", other_stack, expected_stack);
      failed = 1;
    }
    size_t restore = dual ? before_other_stack : 1024;
    if (other_stack != restore) CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_STACK_SIZE, restore));
    if (dual && tight) {
      CHECK_DRV_API(sample("body device after restore", &room, &other_stack));
      failed |= room != initial_other_room || other_stack != restore;
    }
    if (dst_other != 0) CHECK_DRV_API(cuMemFree(dst_other));
    CHECK_DRV_API(cuCtxSetCurrent(ctx));
  }
  CHECK_DRV_API(cuGraphDestroy(root));
  CHECK_DRV_API(cuCtxSynchronize());
  CHECK_DRV_API(cuModuleUnload(mod));
  if (other != NULL) {
    CHECK_DRV_API(cuCtxDestroy(other));
  }
  if (lib != NULL) CHECK_DRV_API(cuLibraryUnload(lib));
  CHECK_DRV_API(cuMemFree(dst));
  if (dst2 != 0) CHECK_DRV_API(cuMemFree(dst2));
  CHECK_DRV_API(cuCtxDestroy(ctx));
  printf("RESULT kind=%s tight=%d failed=%d\n", kind, tight, failed);
  return failed;
}
