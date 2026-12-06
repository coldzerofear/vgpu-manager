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

/* B1: how often NVML refreshes per-process utilization on this card, and how
 * stale a sample is when it becomes visible (docs/vulkan_sm_limit_design.md §5).
 *
 * Polls nvmlDeviceGetProcessUtilization every POLL_MS (default 10) for RUN_SECONDS
 * (default 10). Every sample not seen before is printed once:
 *   SAMPLE pid=<pid> sm=<smUtil> ts_us=<sample time> seen_us=<wall time>
 *          age_ms=<seen - ts> gap_ms=<ts - previous ts of the same pid>
 * plus the device-wide nvmlDeviceGetUtilizationRates every second:
 *   DEVICE gpu=<percent>
 *
 * Usage: nvml_util_sampler [uuid]   (default: device 0) */
#include <sys/time.h>

#include "probe_nvml.h"

#define MAX_SAMPLES 512

typedef nvmlReturn_t (*pfn_procutil)(nvmlDevice_t, nvmlProcessUtilizationSample_t *, unsigned int *,
                                     unsigned long long);
typedef nvmlReturn_t (*pfn_util)(nvmlDevice_t, nvmlUtilization_t *);

static unsigned long long wall_us(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (unsigned long long)tv.tv_sec * 1000000ULL + (unsigned long long)tv.tv_usec;
}

int main(int argc, char **argv) {
  const char *poll = getenv("POLL_MS"), *secs = getenv("RUN_SECONDS");
  unsigned long poll_ms = poll ? strtoul(poll, NULL, 10) : 10;
  unsigned long seconds = secs ? strtoul(secs, NULL, 10) : 10;
  probe_nvml_t n;
  probe_nvml_open(&n, argc > 1 ? argv[1] : NULL);
  void *lib = dlopen("libnvidia-ml.so.1", RTLD_NOW);
  if (lib == NULL) DIE("dlopen libnvidia-ml.so.1: %s", dlerror());
  pfn_procutil procutil = (pfn_procutil)probe_sym(lib, "nvmlDeviceGetProcessUtilization");
  pfn_util util = (pfn_util)probe_sym(lib, "nvmlDeviceGetUtilizationRates");

  unsigned int pids[64] = {0};
  unsigned long long last_ts[64] = {0};
  unsigned int npids = 0;
  unsigned long long next_dev = 0;
  unsigned long long end = wall_us() + seconds * 1000000ULL;
  nvmlProcessUtilizationSample_t s[MAX_SAMPLES];
  while (wall_us() < end) {
    unsigned int count = MAX_SAMPLES;
    /* Every poll looks back 1.5 s, past one sample period of the slowest
     * part: a cursor at the newest sample seen would hide another process
     * whose sample is a little older. New samples are told apart per pid. */
    nvmlReturn_t r = procutil(n.dev, s, &count, wall_us() - 1500000ULL);
    unsigned long long seen = wall_us();
    if (r == NVML_SUCCESS) {
      for (unsigned int i = 0; i < count; i++) {
        unsigned int k = 0;
        while (k < npids && pids[k] != s[i].pid) k++;
        if (k == npids) {
          if (npids == 64) continue;
          pids[npids++] = s[i].pid;
        }
        if (s[i].timeStamp <= last_ts[k]) continue;
        printf("SAMPLE pid=%u sm=%u ts_us=%llu seen_us=%llu age_ms=%.1f gap_ms=%.1f\n", s[i].pid,
               s[i].smUtil, s[i].timeStamp, seen, (double)(seen - s[i].timeStamp) / 1000.0,
               last_ts[k] ? (double)(s[i].timeStamp - last_ts[k]) / 1000.0 : 0.0);
        last_ts[k] = s[i].timeStamp;
      }
    }
    if (seen >= next_dev) {
      nvmlUtilization_t u = {0};
      if (util(n.dev, &u) == NVML_SUCCESS) printf("DEVICE t_us=%llu gpu=%u\n", seen, u.gpu);
      next_dev = seen + 1000000ULL;
    }
    fflush(stdout);
    usleep((useconds_t)(poll_ms * 1000));
  }
  return 0;
}
