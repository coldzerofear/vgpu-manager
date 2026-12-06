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

/* Launch overhead of the preloaded library (docs/vulkan_sm_limit_design.md 9.3):
 * N back-to-back launches of an empty kernel, ns per launch, ROUNDS rounds.
 * Usage: cuda_launch_bench [launches] [rounds] [threads]
 * With threads > 1 each thread launches on its own stream. */
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include <cuda_runtime.h>

__global__ void empty() {}

int main(int argc, char **argv) {
  long n = argc > 1 ? atol(argv[1]) : 200000;
  int rounds = argc > 2 ? atoi(argv[2]) : 5;
  int threads = argc > 3 ? atoi(argv[3]) : 1;
  for (int r = 0; r < rounds + 1; r++) { /* round 0 warms up */
    std::vector<std::thread> ts;
    auto t0 = std::chrono::steady_clock::now();
    for (int t = 0; t < threads; t++) {
      ts.emplace_back([=] {
        cudaStream_t s;
        cudaStreamCreate(&s);
        for (long i = 0; i < n; i++) empty<<<1, 1, 0, s>>>();
        cudaStreamSynchronize(s);
      });
    }
    for (auto &t : ts) t.join();
    double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
    if (r > 0) printf("ROUND %d ns_per_launch=%.1f\n", r, ns / (double)(n * threads));
  }
  return 0;
}
