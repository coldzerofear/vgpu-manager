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
 * through the driver API. Each SEC line carries the kernels completed that
 * second and the longest vkQueueSubmit call (what the SM limiter's wait looks
 * like to the application); SUMMARY has the p50 / p99 / max of the submit call.
 *
 *   MIXED_CUDA_MS  length of one CUDA kernel, 0 = no CUDA thread (default 5)
 *   MIXED_CUDA_DEV CUDA device ordinal                           (default 0)
 *   + the vk_sm_probe.c variables. */
#include <dlfcn.h>
#include <pthread.h>

typedef int CUresult;
typedef int CUdevice;
typedef void *CUcontext;
typedef void *CUmodule;
typedef void *CUfunction;
typedef void *CUstream;

static const char k_ptx[] =
    ".version 6.0\n.target sm_50\n.address_size 64\n"
    ".visible .entry spin(.param .u64 cycles)\n{\n"
    "  .reg .u64 %rd<6>;\n  .reg .pred %p;\n"
    "  ld.param.u64 %rd1, [cycles];\n  mov.u64 %rd2, %clock64;\n"
    "L: mov.u64 %rd3, %clock64;\n  sub.u64 %rd4, %rd3, %rd2;\n"
    "  setp.lt.u64 %p, %rd4, %rd1;\n  @%p bra L;\n  ret;\n}\n";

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

#define CUFN(h, name) ((__typeof__(&name##_t))dlsym((h), #name))
typedef CUresult (*cuInit_t)(unsigned);
typedef CUresult (*cuDeviceGet_t)(CUdevice *, int);
typedef CUresult (*cuDeviceGetAttribute_t)(int *, int, CUdevice);
typedef CUresult (*cuDevicePrimaryCtxRetain_t)(CUcontext *, CUdevice);
typedef CUresult (*cuCtxSetCurrent_t)(CUcontext);
typedef CUresult (*cuModuleLoadData_t)(CUmodule *, const void *);
typedef CUresult (*cuModuleGetFunction_t)(CUfunction *, CUmodule, const char *);
typedef CUresult (*cuLaunchKernel_t)(CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned,
                                     unsigned, unsigned, CUstream, void **, void **);
typedef CUresult (*cuCtxSynchronize_t)(void);

static void *cuda_thread(void *arg) {
  unsigned long ms = (unsigned long)(uintptr_t)arg;
  int dev_ord = (int)env_ul("MIXED_CUDA_DEV", 0);
  void *h = dlopen("libcuda.so.1", RTLD_NOW | RTLD_GLOBAL);
  if (h == NULL) DIE("no libcuda");
#define L(name) name##_t name = (name##_t)dlsym(h, #name); if (name == NULL) DIE("no %s", #name)
  L(cuInit); L(cuDeviceGet); L(cuDeviceGetAttribute); L(cuDevicePrimaryCtxRetain);
  L(cuCtxSetCurrent); L(cuModuleLoadData); L(cuModuleGetFunction); L(cuLaunchKernel);
  L(cuCtxSynchronize);
#undef L
  CUdevice dev;
  CUcontext ctx;
  CUmodule mod;
  CUfunction fn;
  int sms = 0, khz = 0;
  if (cuInit(0) || cuDeviceGet(&dev, dev_ord) || cuDevicePrimaryCtxRetain(&ctx, dev) ||
      cuCtxSetCurrent(ctx))
    DIE("cuda init");
  cuDeviceGetAttribute(&sms, 16 /* MULTIPROCESSOR_COUNT */, dev);
  cuDeviceGetAttribute(&khz, 13 /* CLOCK_RATE */, dev);
  if (cuModuleLoadData(&mod, k_ptx) || cuModuleGetFunction(&fn, mod, "spin")) DIE("cuda module");
  unsigned long long cycles = (unsigned long long)khz * ms;
  void *params[] = {&cycles};
  while (!g_cuda_stop) {
    if (cuLaunchKernel(fn, (unsigned)sms * 4, 1, 1, 128, 1, 1, 0, NULL, params, NULL) ||
        cuCtxSynchronize())
      DIE("cuda launch");
    __atomic_add_fetch(&g_kernels, 1, __ATOMIC_RELAXED);
  }
  return NULL;
}

int main(void) {
  unsigned long ms = env_ul("MIXED_CUDA_MS", 5);
  pthread_t t;
  if (ms > 0) {
    pthread_create(&t, NULL, cuda_thread, (void *)(uintptr_t)ms);
    usleep(500000); /* let the context come up before the first Vulkan submit */
  }
  int rc = vk_sm_main();
  g_cuda_stop = 1;
  if (ms > 0) pthread_join(t, NULL);
  printf("RESULT MIXED kernels=%lu\n", __atomic_load_n(&g_kernels, __ATOMIC_RELAXED));
  return rc;
}
