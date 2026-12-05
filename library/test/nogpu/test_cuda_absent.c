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

extern entry_t cuda_library_entry[];
extern void load_cuda_libraries(void);
extern char driver_version[];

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
  fprintf(stderr, "test_cuda_absent: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
