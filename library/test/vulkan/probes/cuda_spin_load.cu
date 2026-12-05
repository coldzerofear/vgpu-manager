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

/* CUDA side of the mixed-load measurements (Vulkan SM limiting, B1/B4): back to
 * back ~5 ms busy kernels for <seconds>, reporting how many completed. The
 * rate drops when the SM limiter throttles the process.
 * Usage: cuda_spin_load [seconds] [ms per kernel] */
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include <cuda_runtime.h>

__global__ void spin(long long cycles) {
  long long start = clock64();
  while (clock64() - start < cycles) {
  }
}

int main(int argc, char **argv) {
  int seconds = argc > 1 ? atoi(argv[1]) : 30;
  int ms = argc > 2 ? atoi(argv[2]) : 5;
  int sms = 0, khz = 0;
  cudaDeviceGetAttribute(&sms, cudaDevAttrMultiProcessorCount, 0);
  cudaDeviceGetAttribute(&khz, cudaDevAttrClockRate, 0);
  long long cycles = (long long)khz * ms;
  auto t0 = std::chrono::steady_clock::now();
  auto sec0 = t0;
  long n = 0, sec_n = 0;
  int sec = 0;
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < seconds) {
    spin<<<sms * 4, 128>>>(cycles);
    if (cudaDeviceSynchronize() != cudaSuccess) {
      printf("ERROR\n");
      return 1;
    }
    n++;
    sec_n++;
    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - sec0).count() >= 1.0) {
      printf("SEC t=%d kernels=%ld\n", sec++, sec_n);
      fflush(stdout);
      sec_n = 0;
      sec0 = now;
    }
  }
  double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  printf("RESULT CUDA_LOAD kernels=%ld seconds=%.1f per_s=%.1f\n", n, el, n / el);
  return 0;
}
