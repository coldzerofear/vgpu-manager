/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda.h>
#include <unistd.h>
#include "test_utils.h"

#define MIB ((size_t)1 << 20)

static int sample(nvmlDevice_t gpu, const char *stage, size_t *used) {
  nvmlProcessInfo_t processes[128];
  unsigned count = sizeof(processes) / sizeof(processes[0]);
  nvmlReturn_t rc = nvmlDeviceGetComputeRunningProcesses_v2(gpu, &count, processes);
  if (rc != NVML_SUCCESS) {
    fprintf(stderr, "%s: NVML query failed: %d\n", stage, rc);
    return 1;
  }
  *used = 0;
  for (unsigned i = 0; i < count; i++) {
    if (processes[i].pid != (unsigned)getpid()) continue;
    if (processes[i].usedGpuMemory == NVML_VALUE_NOT_AVAILABLE) return 1;
    *used = processes[i].usedGpuMemory;
    break;
  }
  printf("%s: pid_bytes=%zu\n", stage, *used);
  return 0;
}

static int verify_tight_setter(nvmlDevice_t gpu) {
  const size_t request = 512 * MIB;
  size_t room, quota, old, limit, before, after;
  CUdeviceptr filler;
  CHECK_DRV_API(cuCtxGetLimit(&old, CU_LIMIT_MALLOC_HEAP_SIZE));
  CHECK_DRV_API(cuMemGetInfo(&room, &quota));
  if (room <= request) return 1;
  CHECK_DRV_API(cuMemAlloc(&filler, room - request / 2));
  CHECK_DRV_API(cuMemGetInfo(&room, &quota));
  if (room >= request || sample(gpu, "before tight setter", &before)) return 1;
  CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, old));
  CUresult ret = cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, request);
  CHECK_DRV_API(cuCtxGetLimit(&limit, CU_LIMIT_MALLOC_HEAP_SIZE));
  if (sample(gpu, "after tight setter", &after)) return 1;
  printf("tight setter: rc=%d old=%zu limit=%zu room=%zu\n", ret, old, limit, room);
  CHECK_DRV_API(cuMemFree(filler));
  return ret != CUDA_ERROR_OUT_OF_MEMORY || limit != old || before != after;
}

int main(int argc, char **argv) {
  int graph = argc == 5 && !strcmp(argv[4], "preflight-graph");
  int preflight = graph || (argc == 5 && !strcmp(argv[4], "preflight"));
  if ((argc != 4 && !preflight) || (strcmp(argv[2], "used") && strcmp(argv[2], "unused"))) {
    fprintf(stderr, "usage: %s cubin used|unused GPU-uuid [preflight|preflight-graph]\n", argv[0]);
    return 2;
  }
  int uses_heap = !strcmp(argv[2], "used");
  CHECK_DRV_API(cuInit(0));
  int count;
  CHECK_DRV_API(cuDeviceGetCount(&count));
  if (count != 1) return VGPU_TEST_RC_SKIP;
  nvmlDevice_t gpu;
  if (nvmlInit() != NVML_SUCCESS || nvmlDeviceGetHandleByUUID(argv[3], &gpu) != NVML_SUCCESS) return 1;
  CUcontext ctx;
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, 0));
  CUdeviceptr out;
  CHECK_DRV_API(cuMemAlloc(&out, sizeof(unsigned)));
  if (preflight && verify_tight_setter(gpu)) return 1;
  size_t base, set, loaded, resolved, launched, synced, unloaded, destroyed, room, quota;
  if (sample(gpu, "before setter", &base)) return 1;
  CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, 512 * MIB));
  if (sample(gpu, "after setter", &set)) return 1;
  if (preflight) {
    size_t limit;
    CHECK_DRV_API(cuCtxGetLimit(&limit, CU_LIMIT_MALLOC_HEAP_SIZE));
    if (limit != 512 * MIB || set != base) return 1;
  }
  CUmodule module;
  CHECK_DRV_API(cuModuleLoad(&module, argv[1]));
  if (sample(gpu, "after load", &loaded)) return 1;
  CUfunction fn;
  CHECK_DRV_API(cuModuleGetFunction(&fn, module, uses_heap ? "heap_used" : "heap_unused"));
  if (sample(gpu, "after get function", &resolved)) return 1;
  size_t bytes = 4 * MIB;
  void *params[] = {&out, &bytes};
  if (graph) {
    CUstream stream;
    CUgraph captured;
    CUgraphExec exec;
    CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
    CHECK_DRV_API(cuStreamBeginCapture(stream, CU_STREAM_CAPTURE_MODE_GLOBAL));
    CHECK_DRV_API(cuLaunchKernel(fn, 1, 1, 1, 1, 1, 1, 0, stream, params, NULL));
    CHECK_DRV_API(cuStreamEndCapture(stream, &captured));
    CHECK_DRV_API(cuGraphInstantiateWithFlags(&exec, captured, 0));
    CHECK_DRV_API(cuGraphLaunch(exec, stream));
    CHECK_DRV_API(cuStreamSynchronize(stream));
    CHECK_DRV_API(cuGraphExecDestroy(exec));
    CHECK_DRV_API(cuGraphDestroy(captured));
    CHECK_DRV_API(cuStreamDestroy(stream));
  } else {
    CHECK_DRV_API(cuLaunchKernel(fn, 1, 1, 1, 1, 1, 1, 0, NULL, params, NULL));
  }
  if (sample(gpu, "after launch", &launched)) return 1;
  CHECK_DRV_API(cuCtxSynchronize());
  if (sample(gpu, "after sync", &synced)) return 1;
  unsigned value;
  CHECK_DRV_API(cuMemcpyDtoH(&value, out, sizeof(value)));
  CHECK_DRV_API(cuMemGetInfo(&room, &quota));
  printf("result: value=%u room=%zu total=%zu exceeded=%d\n", value, room, quota, synced > quota);
  CHECK_DRV_API(cuModuleUnload(module));
  if (sample(gpu, "after unload", &unloaded)) return 1;
  CHECK_DRV_API(cuCtxDestroy(ctx));
  if (sample(gpu, "after destroy", &destroyed) || nvmlShutdown() != NVML_SUCCESS) return 1;
  return value != 73 || base == 0 || destroyed != 0 || (preflight && synced > quota);
}
