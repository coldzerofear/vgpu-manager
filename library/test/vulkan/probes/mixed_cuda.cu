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

/* The CUDA half of vk_mixed_probe.c: ~ms ms spin kernels back to back until
 * *stop is set, *counter counting the finished ones. */
#include <cuda_runtime.h>
#include <stdio.h>

__global__ void spin(long long cycles) {
  long long start = clock64();
  while (clock64() - start < cycles) {
  }
}

extern "C" void mixed_cuda_loop(unsigned long ms, int device, volatile int *stop,
                                unsigned long *counter) {
  int sms = 0, khz = 0;
  cudaDeviceProp props;
  if (cudaSetDevice(device) != cudaSuccess || cudaGetDeviceProperties(&props, device) != cudaSuccess ||
      cudaDeviceGetAttribute(&sms, cudaDevAttrMultiProcessorCount, device) != cudaSuccess ||
      cudaDeviceGetAttribute(&khz, cudaDevAttrClockRate, device) != cudaSuccess) return;
  const unsigned char *u = reinterpret_cast<const unsigned char *>(props.uuid.bytes);
  printf("ENV cuda_ordinal=%d cuda_uuid=GPU-%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n",
         device, u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
  long long cycles = (long long)khz * (long long)ms;
  while (!__atomic_load_n(stop, __ATOMIC_RELAXED)) {
    spin<<<sms * 4, 128>>>(cycles);
    if (cudaDeviceSynchronize() != cudaSuccess) return;
    __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED);
  }
}
