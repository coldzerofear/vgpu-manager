/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cuda.h>
#include <stdbool.h>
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

int main(int argc, char **argv) {
  if (argc < 4 || argc > 5 ||
      (strcmp(argv[2], "used") && strcmp(argv[2], "used64") && strcmp(argv[2], "unused")) ||
      (argc == 5 && strcmp(argv[4], "within") && strcmp(argv[4], "over"))) {
    fprintf(stderr, "usage: %s cubin used|used64|unused GPU-uuid [within|over]\n", argv[0]);
    return 2;
  }
  bool uses_heap = strcmp(argv[2], "unused") != 0;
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
  size_t base, set, loaded, resolved, launched, synced, unloaded, destroyed, room, quota;
  if (sample(gpu, "before setter", &base)) return 1;
  size_t original_limit, effective_limit;
  const size_t requested_limit = 512 * MIB;
  CHECK_DRV_API(cuCtxGetLimit(&original_limit, CU_LIMIT_MALLOC_HEAP_SIZE));
  CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, requested_limit));
  CHECK_DRV_API(cuCtxGetLimit(&effective_limit, CU_LIMIT_MALLOC_HEAP_SIZE));
  printf("heap limit: original=%zu requested=%zu effective=%zu\n",
         original_limit, requested_limit, effective_limit);
  if (sample(gpu, "after setter", &set)) return 1;
  CUmodule module;
  CHECK_DRV_API(cuModuleLoad(&module, argv[1]));
  if (sample(gpu, "after load", &loaded)) return 1;
  CUfunction fn;
  CHECK_DRV_API(cuModuleGetFunction(&fn, module, uses_heap ? "heap_used" : "heap_unused"));
  if (sample(gpu, "after get function", &resolved)) return 1;
  size_t bytes = strcmp(argv[2], "used64") == 0 ? 64 : 4 * MIB;
  void *params[] = {&out, &bytes};
  CHECK_DRV_API(cuLaunchKernel(fn, 1, 1, 1, 1, 1, 1, 0, NULL, params, NULL));
  if (sample(gpu, "after launch", &launched)) return 1;
  CHECK_DRV_API(cuCtxSynchronize());
  if (sample(gpu, "after sync", &synced)) return 1;
  unsigned value;
  CHECK_DRV_API(cuMemcpyDtoH(&value, out, sizeof(value)));
  CHECK_DRV_API(cuMemGetInfo(&room, &quota));
  bool exceeded = synced > quota;
  printf("result: value=%u room=%zu total=%zu exceeded=%d\n", value, room, quota, exceeded);
  CHECK_DRV_API(cuModuleUnload(module));
  if (sample(gpu, "after unload", &unloaded)) return 1;
  CHECK_DRV_API(cuCtxDestroy(ctx));
  if (sample(gpu, "after destroy", &destroyed) || nvmlShutdown() != NVML_SUCCESS) return 1;
  if (argc == 5 && exceeded != (strcmp(argv[4], "over") == 0)) {
    fprintf(stderr, "expected residency %s quota, observed %zu bytes against %zu bytes\n",
            argv[4], synced, quota);
    return 1;
  }
  return value != 73 || base == 0 || destroyed != 0;
}
