/* Probe conditional graph node support, growth stage, lifecycle cleanup, and quota admission. */
#include <cuda.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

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
  CUresult ret = cuMemGetInfo(&room[0], &total);
  if (ret != CUDA_SUCCESS) { printf("%s: cuMemGetInfo ret=%d\n", stage, ret); return ret; }
  ret = cuCtxGetLimit(&stack[0], CU_LIMIT_STACK_SIZE);
  printf("%s: free=%zu stack=%zu\n", stage, room[0], ret == CUDA_SUCCESS ? stack[0] : 0);
  return ret;
}

static CUresult add_kernel(CUgraph graph, CUfunction fn, CUdeviceptr dst,
                           CUgraphNode *out_node) {
  void *args[] = {&dst};
  CUDA_KERNEL_NODE_PARAMS p;
  memset(&p, 0, sizeof(p));
  p.func = fn;
  p.gridDimX = p.gridDimY = p.gridDimZ = 1;
  p.blockDimX = 128; p.blockDimY = 1; p.blockDimZ = 1;
  p.kernelParams = args;
  CUgraphNode node = NULL;
  return cuGraphAddKernelNode(out_node ? out_node : &node, graph, NULL, 0, &p);
}

static int check_output(const char *label, CUdeviceptr dst, unsigned int expected_first) {
  unsigned int out[128];
  memset(out, 0, sizeof(out));
  CUresult ret = cuMemcpyDtoH(out, dst, sizeof(out));
  if (ret != CUDA_SUCCESS) { printf("%s read ret=%d\n", label, ret); return 1; }
  int ok = 1;
  for (unsigned int i = 0; i < 128; i++) {
    unsigned int want = expected_first ? i + 1 : 0;
    if (out[i] != want) { ok = 0; if (i < 4 || i > 124) printf("%s out[%u]=%u want=%u\n", label, i, out[i], want); }
  }
  printf("%s output_ok=%d\n", label, ok);
  return !ok;
}

static int check_expected_outputs(const char *prefix, const char *kind, unsigned int def,
                                  unsigned int size, CUdeviceptr dst, CUdeviceptr dst2) {
  int dst_expected = 0, dst2_expected = 0;
  int two = !strcmp(kind, "ifelse") || !strcmp(kind, "switch");
  if (!strcmp(kind, "if") || !strcmp(kind, "while") || !strcmp(kind, "nested") ||
      !strcmp(kind, "nested-child") || !strcmp(kind, "child") ||
      !strcmp(kind, "capture-body") || !strcmp(kind, "destroy-graph") ||
      !strcmp(kind, "restrict")) {
    dst_expected = def != 0;
  } else if (!strcmp(kind, "ifelse")) {
    dst_expected = def != 0;
    dst2_expected = def == 0;
  } else if (!strcmp(kind, "switch")) {
    int branch = def < size ? (int)def : -1;
    dst_expected = branch == 0;
    dst2_expected = branch == 1;
  }
  char label[64];
  snprintf(label, sizeof(label), "%s-dst", prefix);
  int failed = check_output(label, dst, dst_expected);
  if (two) {
    snprintf(label, sizeof(label), "%s-dst2", prefix);
    failed |= check_output(label, dst2, dst2_expected);
  }
  return failed;
}

static void inspect_graph(const char *label, CUgraph graph) {
  size_t count = 0;
  CUresult r = cuGraphGetNodes(graph, NULL, &count);
  printf("%s nodes r=%d count=%zu\n", label, r, count);
  if (r != CUDA_SUCCESS || count == 0) return;
  CUgraphNode *nodes = calloc(count, sizeof(*nodes));
  size_t got = count;
  r = cuGraphGetNodes(graph, nodes, &got);
  printf("%s get r=%d got=%zu\n", label, r, got);
  for (size_t i = 0; i < got && i < 8; i++) {
    CUgraphNodeType type = (CUgraphNodeType)-1;
    CUresult tr = cuGraphNodeGetType(nodes[i], &type);
    CUDA_KERNEL_NODE_PARAMS kp;
    memset(&kp, 0, sizeof(kp));
    CUresult kr = cuGraphKernelNodeGetParams(nodes[i], &kp);
    printf("%s node[%zu] type_ret=%d type=%d kernel_get_ret=%d ctx=%p\n",
           label, i, tr, (int)type, kr, (void *)kp.ctx);
  }
  free(nodes);
  fflush(stdout);
}

typedef struct {
  CUgraph root;
  CUgraph *bodies;
  CUgraphNode cond_node;
  unsigned int size;
} cond_case_t;

static int build_case(cond_case_t *c, const char *kind, unsigned int def, int use_v2,
                      CUcontext ctx, CUfunction fn, CUdeviceptr dst, CUdeviceptr dst2) {
  memset(c, 0, sizeof(*c));
  memset(&c->root, 0, sizeof(c->root));
  CUgraphConditionalNodeType ctype = CU_GRAPH_COND_TYPE_IF;
  unsigned int size = 1;
  if (!strcmp(kind, "ifelse")) size = 2;
  if (!strcmp(kind, "while")) ctype = CU_GRAPH_COND_TYPE_WHILE;
  if (!strcmp(kind, "switch")) { ctype = CU_GRAPH_COND_TYPE_SWITCH; size = 2; }
  c->size = size;

  CUgraph root;
  CHECK_DRV_API(cuGraphCreate(&root, 0));
  c->root = root;

  CUgraphConditionalHandle handle = 0;
  CUresult hret = cuGraphConditionalHandleCreate(&handle, root, ctx, def, CU_GRAPH_COND_ASSIGN_DEFAULT);
  printf("handle create ret=%d handle=%llu\n", hret, (unsigned long long)handle);
  if (hret != CUDA_SUCCESS) {
    printf("RESULT conditional handle unsupported ret=%d\n", hret);
    cuGraphDestroy(root);
    c->root = NULL;
    return 1;
  }

  CUgraph *bodies = NULL;
  CUgraphNodeParams np;
  memset(&np, 0, sizeof(np));
  np.type = CU_GRAPH_NODE_TYPE_CONDITIONAL;
  np.conditional.handle = handle;
  np.conditional.type = ctype;
  np.conditional.size = size;
  np.conditional.phGraph_out = bodies;
  np.conditional.ctx = ctx;
  CUgraphNode cond_node = NULL;
  CUresult nret = use_v2 ? cuGraphAddNode_v2(&cond_node, root, NULL, NULL, 0, &np)
                         : cuGraphAddNode(&cond_node, root, NULL, 0, &np);
  bodies = np.conditional.phGraph_out;
  c->bodies = bodies;
  c->cond_node = cond_node;
  printf("add conditional ret=%d node=%p out=%p body0=%p body1=%p body2=%p body3=%p\n",
         nret, (void *)cond_node, (void *)bodies,
         bodies ? (void *)bodies[0] : NULL, size > 1 && bodies ? (void *)bodies[1] : NULL,
         size > 2 && bodies ? (void *)bodies[2] : NULL,
         size > 3 && bodies ? (void *)bodies[3] : NULL);
  if (nret != CUDA_SUCCESS) {
    printf("RESULT conditional add failed ret=%d\n", nret);
    cuGraphDestroy(root);
    c->root = NULL;
    return 1;
  }

  int failed = 0;
  if (bodies == NULL) {
    printf("conditional node returned null body array\n");
    failed = 1;
  } else if (!strcmp(kind, "nested") || !strcmp(kind, "nested-child")) {
    if (bodies[0] == NULL) { failed = 1; }
    else {
      CUgraphConditionalHandle inner = 0;
      CUresult ir = cuGraphConditionalHandleCreate(&inner, root, ctx, def, CU_GRAPH_COND_ASSIGN_DEFAULT);
      printf("inner handle ret=%d\n", ir);
      if (ir != CUDA_SUCCESS) { failed = 1; }
      else {
        CUgraphNodeParams in;
        memset(&in, 0, sizeof(in));
        in.type = CU_GRAPH_NODE_TYPE_CONDITIONAL;
        in.conditional.handle = inner;
        in.conditional.type = CU_GRAPH_COND_TYPE_IF;
        in.conditional.size = 1;
        in.conditional.phGraph_out = NULL;
        in.conditional.ctx = ctx;
        CUgraphNode inner_node = NULL;
        ir = use_v2 ? cuGraphAddNode_v2(&inner_node, bodies[0], NULL, NULL, 0, &in)
                    : cuGraphAddNode(&inner_node, bodies[0], NULL, 0, &in);
        CUgraph *inner_bodies = in.conditional.phGraph_out;
        printf("add inner conditional ret=%d out=%p body0=%p\n", ir, (void *)inner_bodies,
               inner_bodies ? (void *)inner_bodies[0] : NULL);
        if (ir != CUDA_SUCCESS || inner_bodies == NULL || inner_bodies[0] == NULL) failed = 1;
        else if (!strcmp(kind, "nested-child")) {
          CUgraph child;
          CHECK_DRV_API(cuGraphCreate(&child, 0));
          CUresult cr = add_kernel(child, fn, dst, NULL);
          printf("inner child kernel ret=%d\n", cr);
          failed |= cr != CUDA_SUCCESS;
          CUgraphNode child_node = NULL;
          cr = cuGraphAddChildGraphNode(&child_node, inner_bodies[0], NULL, 0, child);
          printf("add child in inner body ret=%d\n", cr);
          failed |= cr != CUDA_SUCCESS;
          cuGraphDestroy(child);
        } else {
          ir = add_kernel(inner_bodies[0], fn, dst, NULL);
          printf("add inner kernel ret=%d\n", ir);
          failed |= ir != CUDA_SUCCESS;
        }
      }
      inspect_graph("outer body", bodies[0]);
    }
  } else if (!strcmp(kind, "child")) {
    if (bodies[0] == NULL) { failed = 1; }
    else {
      CUgraph child;
      CHECK_DRV_API(cuGraphCreate(&child, 0));
      CUresult cr = add_kernel(child, fn, dst, NULL);
      printf("child kernel ret=%d\n", cr);
      failed |= cr != CUDA_SUCCESS;
      CUgraphNode child_node = NULL;
      cr = cuGraphAddChildGraphNode(&child_node, bodies[0], NULL, 0, child);
      printf("add child in body ret=%d\n", cr);
      failed |= cr != CUDA_SUCCESS;
      cuGraphDestroy(child);
    }
  } else if (!strcmp(kind, "capture-body")) {
    if (bodies[0] == NULL) { failed = 1; }
    else {
      CUstream stream = NULL;
      CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
      CUresult br = cuStreamBeginCaptureToGraph(stream, bodies[0], NULL, NULL, 0,
                                               CU_STREAM_CAPTURE_MODE_GLOBAL);
      printf("capture body begin ret=%d\n", br);
      failed |= br != CUDA_SUCCESS;
      CUresult lr = br == CUDA_SUCCESS
          ? cuLaunchKernel(fn, 1, 1, 1, 128, 1, 1, 0, stream, (void *[]){&dst}, NULL)
          : br;
      printf("capture body launch ret=%d\n", lr);
      failed |= lr != CUDA_SUCCESS;
      CUgraph captured = NULL;
      CUresult er = br == CUDA_SUCCESS ? cuStreamEndCapture(stream, &captured) : br;
      printf("capture body end ret=%d captured=%p body0=%p same=%d\n",
             er, (void *)captured, (void *)bodies[0], captured == bodies[0]);
      failed |= er != CUDA_SUCCESS;
      cuStreamDestroy(stream);
    }
  } else {
    CUresult kr = add_kernel(bodies[0], fn, dst, NULL);
    printf("body0 kernel ret=%d\n", kr);
    failed |= kr != CUDA_SUCCESS;
    if (size == 2 && bodies[1] != NULL) {
      kr = add_kernel(bodies[1], fn, dst2, NULL);
      printf("body1 kernel ret=%d\n", kr);
      failed |= kr != CUDA_SUCCESS;
    }
  }

  if (!strcmp(kind, "destroy-node")) {
    CUresult dr = cuGraphDestroyNode(cond_node);
    printf("destroy conditional node ret=%d\n", dr);
    failed |= dr != CUDA_SUCCESS;
    c->cond_node = NULL;
    c->bodies = NULL;
    if (dr == CUDA_SUCCESS) {
      CUresult kr = add_kernel(root, fn, dst, NULL);
      printf("root kernel after destroy ret=%d\n", kr);
      failed |= kr != CUDA_SUCCESS;
    }
  } else if (!strcmp(kind, "restrict")) {
    CUgraph parent = NULL;
    CHECK_DRV_API(cuGraphCreate(&parent, 0));
    CUgraphNode child_node = NULL;
    CUresult cr = cuGraphAddChildGraphNode(&child_node, parent, NULL, 0, root);
    printf("add conditional graph as child ret=%d\n", cr);
    failed |= cr == CUDA_SUCCESS;
    CUgraphNodeParams gnp;
    memset(&gnp, 0, sizeof(gnp));
    gnp.type = CU_GRAPH_NODE_TYPE_GRAPH;
    gnp.graph.graph = root;
    gnp.graph.ownership = CU_GRAPH_CHILD_GRAPH_OWNERSHIP_CLONE;
    CUresult nr = cuGraphAddNode(&child_node, parent, NULL, 0, &gnp);
    printf("add conditional graph node ret=%d\n", nr);
    failed |= nr == CUDA_SUCCESS;
    CUgraph clone = NULL;
    CUresult cl = cuGraphClone(&clone, root);
    printf("clone conditional graph ret=%d clone=%p\n", cl, (void *)clone);
    failed |= cl == CUDA_SUCCESS;
    if (clone != NULL) cuGraphDestroy(clone);
    cuGraphDestroy(parent);
  }

  inspect_graph("root", root);
  for (unsigned int i = 0; bodies != NULL && strcmp(kind, "destroy-node") != 0 && i < size; i++) {
    /* For destroy-graph the body is still inspected before the caller destroys the root. */
    char label[32]; snprintf(label, sizeof(label), "body%u", i);
    inspect_graph(label, bodies[i]);
  }
  return failed;
}

static int stress_graphs(int rounds, int use_v2, CUcontext ctx, CUfunction fn,
                         CUdeviceptr dst) {
  for (int i = 0; i < rounds; i++) {
    CUgraph root = NULL;
    CUresult r = cuGraphCreate(&root, 0);
    if (r != CUDA_SUCCESS) return 1;
    CUgraphConditionalHandle handle = 0;
    r = cuGraphConditionalHandleCreate(&handle, root, ctx, 1, CU_GRAPH_COND_ASSIGN_DEFAULT);
    if (r != CUDA_SUCCESS) { cuGraphDestroy(root); return 1; }
    CUgraphNodeParams np;
    memset(&np, 0, sizeof(np));
    np.type = CU_GRAPH_NODE_TYPE_CONDITIONAL;
    np.conditional.handle = handle;
    np.conditional.type = CU_GRAPH_COND_TYPE_IF;
    np.conditional.size = 1;
    np.conditional.ctx = ctx;
    CUgraphNode node = NULL;
    r = use_v2 ? cuGraphAddNode_v2(&node, root, NULL, NULL, 0, &np)
               : cuGraphAddNode(&node, root, NULL, 0, &np);
    if (r != CUDA_SUCCESS || np.conditional.phGraph_out == NULL ||
        np.conditional.phGraph_out[0] == NULL) {
      cuGraphDestroy(root);
      return 1;
    }
    r = add_kernel(np.conditional.phGraph_out[0], fn, dst, NULL);
    if (r != CUDA_SUCCESS) { cuGraphDestroy(root); return 1; }
    if (i % 2 == 0) {
      r = cuGraphDestroyNode(node);
      if (r != CUDA_SUCCESS) { cuGraphDestroy(root); return 1; }
    }
    r = cuGraphDestroy(root);
    if (r != CUDA_SUCCESS) return 1;
  }
  printf("destroy stress rounds=%d ok=1\n", rounds);
  return 0;
}

static int run_exec(CUgraphExec exec, const char *prefix, const char *kind, unsigned int def,
                    unsigned int size, CUdeviceptr dst, CUdeviceptr dst2) {
  int failed = 0;
  CUresult r = cuGraphUpload(exec, NULL);
  printf("%s upload ret=%d\n", prefix, r);
  failed |= r != CUDA_SUCCESS;
  CUresult lr = cuGraphLaunch(exec, NULL);
  printf("%s launch ret=%d\n", prefix, lr);
  failed |= lr != CUDA_SUCCESS;
  cuCtxSynchronize();
  if (lr != CUDA_SUCCESS) return 1;
  failed |= check_expected_outputs(prefix, kind, def, size, dst, dst2);
  return failed;
}

int main(int argc, char **argv) {
  const char *kind = argc > 1 ? argv[1] : "if";
  unsigned int def = argc > 2 ? (unsigned int)strtoul(argv[2], NULL, 0) : 1;
  int tight = argc > 3 && strcmp(argv[3], "tight") == 0;
  int use_v2 = argc > 4 && strcmp(argv[4], "v2") == 0;
  setvbuf(stdout, NULL, _IONBF, 0);
  printf("case=%s default=%u tight=%d v2=%d\n", kind, def, tight, use_v2);
  if (tight) VGPU_REQUIRE_PRELOAD();
  CHECK_DRV_API(cuInit(0));
  CUdevice dev;
  CUcontext ctx;
  CHECK_DRV_API(cuDeviceGet(&dev, TEST_DEVICE_ID));
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, dev));
  CUdeviceptr dst = 0, dst2 = 0;
  CHECK_DRV_API(cuMemAlloc(&dst, 128 * sizeof(unsigned int)));
  CHECK_DRV_API(cuMemAlloc(&dst2, 128 * sizeof(unsigned int)));
  CHECK_DRV_API(cuMemsetD32(dst, 0, 128));
  CHECK_DRV_API(cuMemsetD32(dst2, 0, 128));
  CUmodule mod;
  CUjit_option jit = CU_JIT_OPTIMIZATION_LEVEL;
  void *level = NULL;
  CHECK_DRV_API(cuModuleLoadDataEx(&mod, ptx, 1, &jit, &level));
  CUfunction fn;
  CHECK_DRV_API(cuModuleGetFunction(&fn, mod, "stack_probe"));
  int local = 0;
  CHECK_DRV_API(cuFuncGetAttribute(&local, CU_FUNC_ATTRIBUTE_LOCAL_SIZE_BYTES, fn));
  printf("local bytes=%d\n", local);

  size_t room, stack, initial_room, initial_stack;
  CHECK_DRV_API(sample("before graph", &room, &stack));
  initial_room = room; initial_stack = stack;

  cond_case_t test;
  memset(&test, 0, sizeof(test));
  int failed = 0;
  const char *run_kind = kind;
  if (!strcmp(kind, "destroy-stress")) {
    failed |= stress_graphs(200, use_v2, ctx, fn, dst);
    if (!failed) {
      failed |= build_case(&test, "if", def, use_v2, ctx, fn, dst, dst2);
      run_kind = "if";
    }
  } else {
    failed |= build_case(&test, kind, def, use_v2, ctx, fn, dst, dst2);
  }
  if (!failed && (!strcmp(kind, "destroy-graph") || !strcmp(kind, "destroy-node"))) {
    CUresult dr = cuGraphDestroy(test.root);
    printf("destroy conditional root ret=%d\n", dr);
    failed |= dr != CUDA_SUCCESS;
    test.root = NULL;
    if (dr == CUDA_SUCCESS) {
      failed |= build_case(&test, "if", def, use_v2, ctx, fn, dst, dst2);
      run_kind = "if";
    }
  }
  if (failed || test.root == NULL) {
    if (test.root != NULL) cuGraphDestroy(test.root);
    cuModuleUnload(mod);
    cuMemFree(dst); cuMemFree(dst2);
    cuCtxDestroy(ctx);
    printf("RESULT kind=%s default=%u tight=%d failed=1\n", kind, def, tight);
    return 1;
  }

  size_t before_room = 0, before_stack = 0;
  CHECK_DRV_API(sample("before instantiate", &before_room, &before_stack));
  CUdeviceptr filler = 0;
  if (tight) {
    const size_t leave = (size_t)400 << 20;
    if (before_room <= leave || cuMemAlloc(&filler, before_room - leave) != CUDA_SUCCESS) {
      printf("SKIP could not fill quota\n");
      cuGraphDestroy(test.root);
      cuModuleUnload(mod);
      cuMemFree(dst); cuMemFree(dst2);
      cuCtxDestroy(ctx);
      return VGPU_TEST_RC_SKIP;
    }
    CHECK_DRV_API(sample("after filling", &before_room, &before_stack));
  }
  CUgraphExec exec = NULL;
  CUresult iret = cuGraphInstantiateWithFlags(&exec, test.root, 0);
  CHECK_DRV_API(sample("after instantiate", &room, &stack));
  size_t room_delta = before_room > room ? before_room - room : 0;
  printf("instantiate ret=%d exec=%p room_delta=%zu stack_delta=%ld\n",
         iret, (void *)exec, room_delta, (long)stack - (long)before_stack);
  if (tight) {
    int refused_ok = iret == CUDA_ERROR_OUT_OF_MEMORY && exec == NULL &&
                     room_delta == 0 && stack == before_stack;
    printf("tight admission ok=%d\n", refused_ok);
    failed |= !refused_ok;
    if (exec != NULL) {
      cuGraphExecDestroy(exec);
      exec = NULL;
    }
    /* The refused instantiation must not have executed anything. */
    failed |= check_output("refused-dst", dst, 0);
    failed |= check_output("refused-dst2", dst2, 0);
    if (filler) {
      CHECK_DRV_API(cuMemFree(filler));
      filler = 0;
      CHECK_DRV_API(sample("after free filler", &room, &stack));
    }
    CHECK_DRV_API(cuMemsetD32(dst, 0, 128));
    CHECK_DRV_API(cuMemsetD32(dst2, 0, 128));
    exec = NULL;
    iret = cuGraphInstantiateWithFlags(&exec, test.root, 0);
    CHECK_DRV_API(sample("retry after free filler", &room, &stack));
    printf("retry instantiate ret=%d exec=%p stack=%zu\n", iret, (void *)exec, stack);
    if (iret == CUDA_SUCCESS && exec != NULL) {
      failed |= run_exec(exec, "retry", run_kind, def, test.size, dst, dst2);
      CHECK_DRV_API(cuGraphExecDestroy(exec));
      CHECK_DRV_API(sample("retry after exec destroy", &room, &stack));
    } else {
      failed = 1;
    }
  } else if (iret == CUDA_SUCCESS && exec != NULL) {
    failed |= run_exec(exec, "run", run_kind, def, test.size, dst, dst2);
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
  CHECK_DRV_API(cuGraphDestroy(test.root));
  CHECK_DRV_API(cuStreamSynchronize(NULL));
  CHECK_DRV_API(cuModuleUnload(mod));
  CHECK_DRV_API(cuMemFree(dst));
  CHECK_DRV_API(cuMemFree(dst2));
  CHECK_DRV_API(cuCtxDestroy(ctx));
  printf("RESULT kind=%s default=%u tight=%d failed=%d\n", kind, def, tight, failed);
  return failed;
}
