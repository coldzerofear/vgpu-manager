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

/* NVML-only observer: no Vulkan, no CUDA.
 *
 *   nvml_probe watch               one snapshot
 *   nvml_probe time <iterations>   G0-7
 *
 * With libvgpu-control.so preloaded and a memory limit configured,
 * nvmlDeviceGetMemoryInfo is the library's hook: its `used` is what
 * get_used_gpu_memory_by_device attributed to this container (plus vmem), and
 * its latency is that function's plus the device lock and the raw query. The
 * process lists are not hooked and stay raw.
 */
#include "probe_nvml.h"

static int cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static void report(const char *what, uint64_t *ns, int n, unsigned int ng, unsigned int nc) {
  qsort(ns, (size_t)n, sizeof(*ns), cmp_u64);
  uint64_t sum = 0;
  for (int i = 0; i < n; i++) sum += ns[i];
  printf("RESULT G0-7 what=%s iterations=%d graphics_procs=%u compute_procs=%u avg_us=%.1f "
         "p50_us=%.1f p90_us=%.1f p99_us=%.1f max_us=%.1f\n",
         what, n, ng, nc, sum / 1e3 / n, ns[n / 2] / 1e3, ns[(int)(n * 0.90)] / 1e3,
         ns[(int)(n * 0.99)] / 1e3, ns[n - 1] / 1e3);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char *cmd = argc > 1 ? argv[1] : "";
  probe_env_header("nvml_probe");
  probe_nvml_t n;
  probe_nvml_open(&n, NULL);
  static probe_snapshot_t s;
  probe_snapshot(&n, &s);
  if (strcmp(cmd, "watch") == 0) {
    probe_dump("watch", &s);
    probe_print_gpu_libs("nvml_only_process");
    nvmlMemory_t m;
    memset(&m, 0, sizeof(m));
    nvmlReturn_t r = n.meminfo(n.dev, &m);
    printf("MEMINFO ret=%d total=%llu used=%llu free=%llu\n", r, (unsigned long long)m.total,
           (unsigned long long)m.used, (unsigned long long)m.free);
    return 0;
  }
  if (strcmp(cmd, "time") == 0 && argc > 2) {
    int it = atoi(argv[2]);
    if (it < 100) it = 100;
    uint64_t *lists = calloc((size_t)it, sizeof(uint64_t));
    uint64_t *mi = calloc((size_t)it, sizeof(uint64_t));
    if (!lists || !mi) DIE("oom");
    nvmlMemory_t m;
    memset(&m, 0, sizeof(m));
    if (n.meminfo(n.dev, &m) != NVML_SUCCESS) DIE("meminfo");
    printf("MEMINFO total=%llu used=%llu\n", (unsigned long long)m.total,
           (unsigned long long)m.used);
    for (int i = 0; i < it; i++) {
      unsigned int nc = PROBE_MAX_PIDS, ng = PROBE_MAX_PIDS;
      uint64_t t0 = probe_now_ns();
      nvmlReturn_t a = n.compute(n.dev, &nc, s.compute);
      nvmlReturn_t b = n.graphics(n.dev, &ng, s.graphics);
      lists[i] = probe_now_ns() - t0;
      if (a != NVML_SUCCESS || b != NVML_SUCCESS) DIE("process list %d %d", a, b);
      t0 = probe_now_ns();
      if (n.meminfo(n.dev, &m) != NVML_SUCCESS) DIE("meminfo");
      mi[i] = probe_now_ns() - t0;
      /* spaced out, as allocations are, rather than a tight loop */
      usleep(1000);
    }
    report("compute+graphics_lists", lists, it, s.ngraphics, s.ncompute);
    report("nvmlDeviceGetMemoryInfo", mi, it, s.ngraphics, s.ncompute);
    printf("MEMINFO total=%llu used=%llu\n", (unsigned long long)m.total,
           (unsigned long long)m.used);
    return 0;
  }
  fprintf(stderr, "usage: %s watch|time N\n", argv[0]);
  return 64;
}
