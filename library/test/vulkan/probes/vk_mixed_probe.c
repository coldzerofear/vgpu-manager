/*
 * Copyright (c) 2026, vgpu-manager authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* One process with a CUDA kernel loop and Vulkan submits on the same card
 * (Isaac Sim, Blender with CUDA denoising: Q-34, docs/vulkan_sm_limit_design.md
 * 9). vk_sm_probe.c is the Vulkan side, paced by GAP_US (DEPTH=1: one submit,
 * then the gap); a thread runs ~MIXED_CUDA_MS ms spin kernels back to back
 * through the CUDA runtime. Each SEC line carries the kernels completed that
 * second and the longest vkQueueSubmit call (what the SM limiter's wait looks
 * like to the application); SUMMARY has the p50 / p99 / max of the submit call.
 *
 *   MIXED_CUDA_MS  length of one CUDA kernel, 0 = no CUDA thread (default 5)
 *   MIXED_CUDA_DEV CUDA device ordinal                           (default 0)
 *   + the vk_sm_probe.c variables. */
#include <pthread.h>

/* The CUDA loop is a CUDA runtime program (mixed_cuda.cu), linked in: an
 * application reaches the driver through the runtime, and only that path ends
 * in the preloaded library. dlsym() on a dlopen'ed libcuda handle does not. */
extern void mixed_cuda_loop(unsigned long ms, int device, volatile int *stop,
                            unsigned long *counter);

static unsigned long g_kernels, g_kernels_seen;
static volatile int g_cuda_stop;

static unsigned long mixed_cuda_second(void) {
  unsigned long now = __atomic_load_n(&g_kernels, __ATOMIC_RELAXED);
  unsigned long d = now - g_kernels_seen;
  g_kernels_seen = now;
  return d;
}
#define PROBE_EXTRA_SEC() mixed_cuda_second()

#define main vk_sm_main
#include "vk_sm_probe.c"
#undef main

static void *cuda_thread(void *arg) {
  mixed_cuda_loop((unsigned long)(uintptr_t)arg, (int)env_ul("MIXED_CUDA_DEV", 0), &g_cuda_stop,
                  &g_kernels);
  return NULL;
}

int main(void) {
  unsigned long ms = env_ul("MIXED_CUDA_MS", 5);
  pthread_t t;
  if (ms > 0) {
    if (pthread_create(&t, NULL, cuda_thread, (void *)(uintptr_t)ms)) return 1;
    usleep(500000); /* let the context come up before the first Vulkan submit */
  }
  int rc = vk_sm_main();
  __atomic_store_n(&g_cuda_stop, 1, __ATOMIC_RELAXED);
  if (ms > 0) pthread_join(t, NULL);
  printf("RESULT MIXED kernels=%lu\n", __atomic_load_n(&g_kernels, __ATOMIC_RELAXED));
  return rc;
}
