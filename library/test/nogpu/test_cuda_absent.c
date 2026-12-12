/*
 * Copyright 2026 coldzerofear
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* A container with NVIDIA_DRIVER_CAPABILITIES=graphics,utility has NVML and
 * the Vulkan driver but no libcuda. The library is preloaded there all the
 * same, and every NVML hook and the Vulkan layer load the CUDA entry table on
 * the way: a libcuda that cannot be opened must leave the process running --
 * NVML tools and Vulkan keep working, CUDA calls fail with
 * CUDA_ERROR_NOT_FOUND -- and must be tried once, not on every hook entry.
 *
 * The driver version is set to one no host has, so libcuda.so.<version>
 * cannot be opened: the test is the same with or without a GPU. */
#include <stdio.h>
#include <string.h>

#include "include/cuda-helper.h"
#include "include/hook.h"
#include "include/migration_query_gate.h"

extern entry_t cuda_library_entry[];
extern void load_cuda_libraries(void);
extern char driver_version[];
extern CUresult cuMemGetInfo(size_t *free, size_t *total);
extern CUresult cuMemGetInfo_v2(size_t *free, size_t *total);
extern nvmlReturn_t nvmlDeviceGetMemoryInfo(nvmlDevice_t device, nvmlMemory_t *memory);
extern nvmlReturn_t nvmlDeviceGetMemoryInfo_v2(nvmlDevice_t device, nvmlMemory_v2_t *memory);

static int checks, failures;
#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    checks++;                                                                  \
    if (!(cond)) {                                                             \
      failures++;                                                              \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fprintf(stderr, "\n");                                                   \
    }                                                                          \
  } while (0)

int main(void) {
  strcpy(driver_version, "0.0.absent");
  load_cuda_libraries(); /* exited the process with FATAL before */
  CHECK(CUDA_FIND_ENTRY(cuda_library_entry, cuInit) == NULL, "cuInit found without libcuda");
  CUresult r = CUDA_INTERNAL_CALL(cuda_library_entry, cuInit, 0);
  CHECK(r == CUDA_ERROR_NOT_FOUND, "cuInit without libcuda returned %d", r);
  CHECK(cuda_library_open_attempts() == 1, "libcuda tried %lu times", cuda_library_open_attempts());
  load_cuda_libraries();
  load_cuda_libraries();
  CHECK(cuda_library_open_attempts() == 1, "libcuda tried again: %lu times", cuda_library_open_attempts());
  CHECK(vgpu_memory_query_close(), "cannot close an idle memory query gate");
  size_t free_bytes = 123, total_bytes = 456;
  CHECK(cuMemGetInfo_v2(&free_bytes, &total_bytes) == CUDA_ERROR_NOT_READY, "CUDA v2 bypassed the gate");
  CHECK(cuMemGetInfo(&free_bytes, &total_bytes) == CUDA_ERROR_NOT_READY, "CUDA v1 bypassed the gate");
  CHECK(free_bytes == 123 && total_bytes == 456, "closed CUDA query changed its outputs");
  nvmlMemory_t memory = {.total = 456};
  nvmlMemory_v2_t memory_v2 = {.total = 456};
  CHECK(nvmlDeviceGetMemoryInfo(NULL, &memory) == NVML_ERROR_NOT_READY, "NVML v1 bypassed the gate");
  CHECK(nvmlDeviceGetMemoryInfo_v2(NULL, &memory_v2) == NVML_ERROR_NOT_READY, "NVML v2 bypassed the gate");
  CHECK(memory.total == 456 && memory_v2.total == 456, "closed NVML query changed its outputs");
  CHECK(vgpu_memory_query_open(), "cannot reopen a drained memory query gate");
  CHECK(cuMemGetInfo_v2(&free_bytes, &total_bytes) == CUDA_ERROR_NOT_FOUND, "CUDA did not resume normal errors");
  fprintf(stderr, "test_cuda_absent: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
