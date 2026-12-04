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

/* Pure Vulkan G0 probes: no CUDA context is ever created here.
 *
 *   vk_probe icd                                            NVIDIA ICD smoke test
 *   vk_probe info
 *   vk_probe commit <size-MiB> <iterations> [gfx|compute]   G0-1, G0-2, G0-3, G0-6
 *   vk_probe burst  <size-MiB> <count>                      back-to-back allocations
 *   vk_probe fill   <size-MiB>                              allocate until refused
 *   vk_probe fillgate <size-MiB>                            fill, started by a byte on stdin
 *                                                           and held until stdin closes
 *   vk_probe types  <size-MiB>                              every memory type
 *   vk_probe uuid                                           G0-8
 *   vk_probe hold   <size-MiB>                              hold until stdin closes
 *   vk_probe vkonly <size-MiB> [gfx|compute]                like hold, but never loads
 *                                                           NVML; observe from outside
 *   vk_probe hostfull <size-MiB>                            device memory until refused,
 *                                                           then every host memory type
 *   vk_probe threads <size-MiB> <threads>                   threads allocating at once
 *                                                           until each is refused
 *   vk_probe budget [iterations]                            heaps and VK_EXT_memory_budget
 *                                                           as reported, then the latency
 *                                                           of that query
 */
#include <pthread.h>
#include <sys/wait.h>

#include "probe_vk.h"

static const uint64_t k_targets_ns[] = {0, 1000000ULL, 10000000ULL, 100000000ULL};
#define NTARGETS 4
static const char *k_target_name[NTARGETS] = {"0ms", "1ms", "10ms", "100ms"};

typedef struct {
  uint64_t start_ns, end_ns; /* relative to the reference instant */
  unsigned long long gfx, comp, dev;
  int in_gfx, in_comp;
} sample_t;

static probe_snapshot_t g_scratch;

static void wait_until(uint64_t abs_ns) {
  uint64_t now = probe_now_ns();
  if (abs_ns > now + 200000ULL) {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = (long)(abs_ns - now - 100000ULL)};
    nanosleep(&ts, NULL);
  }
  while (probe_now_ns() < abs_ns) {
  }
}

static void take(const probe_nvml_t *n, unsigned int self, uint64_t ref, sample_t *s) {
  s->start_ns = probe_now_ns() - ref;
  probe_snapshot(n, &g_scratch);
  s->end_ns = probe_now_ns() - ref;
  s->gfx = probe_used(g_scratch.graphics, g_scratch.ngraphics, self, &s->in_gfx);
  s->comp = probe_used(g_scratch.compute, g_scratch.ncompute, self, &s->in_comp);
  s->dev = g_scratch.dev_used;
}

static void sample_series(const probe_nvml_t *n, unsigned int self, uint64_t ref, sample_t out[]) {
  for (int i = 0; i < NTARGETS; i++) {
    wait_until(ref + k_targets_ns[i]);
    take(n, self, ref, &out[i]);
  }
}

static void print_sample(const char *phase, int iter, const char *target, const sample_t *s,
                         const sample_t *pre) {
  printf("SAMPLE phase=%s iter=%d target=%s start_us=%.1f end_us=%.1f in_gfx=%d gfx=%llu "
         "gfx_delta=%lld in_comp=%d dev=%llu dev_delta=%lld\n",
         phase, iter, target, s->start_ns / 1e3, s->end_ns / 1e3, s->in_gfx, s->gfx,
         (long long)(s->gfx - pre->gfx), s->in_comp, s->dev, (long long)(s->dev - pre->dev));
}

/* Sets up instance + device, dumping NVML around each step (G0-1, G0-6), and
 * returns the PID NVML knows this process by. */
static unsigned int bring_up(probe_vk_t *v, probe_nvml_t *n, int compute_only, int submit,
                             const char *const *exts, uint32_t nexts) {
  static probe_snapshot_t before, s;
  probe_vk_load(v);
  probe_nvml_open(n, NULL);
  probe_snapshot(n, &before);
  probe_dump("before_instance", &before);
  probe_vk_instance(v);
  probe_snapshot(n, &s);
  probe_dump("after_instance", &s);
  probe_vk_device(v, compute_only, exts, nexts);
  probe_snapshot(n, &s);
  probe_dump("after_device", &s);
  probe_print_gpu_libs("after_device");
  unsigned int self = probe_self_pid(&before, &s);
  int in_gfx, in_comp;
  unsigned long long gfx = probe_used(s.graphics, s.ngraphics, self, &in_gfx);
  probe_used(s.compute, s.ncompute, self, &in_comp);
  printf("BASELINE queue=%s family=%u getpid=%d nvml_pid=%u after_device in_gfx=%d used=%llu "
         "used_na=%d in_comp=%d\n",
         compute_only ? "compute-only" : "graphics", v->queue_family, (int)getpid(), self, in_gfx,
         gfx, gfx == PROBE_NA, in_comp);
  if (submit) {
    VkQueue q;
    v->vkGetDeviceQueue(v->device, v->queue_family, 0, &q);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO};
    VKCHECK(v->vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE));
    VKCHECK(v->vkQueueWaitIdle(q));
    probe_snapshot(n, &s);
    printf("BASELINE after_empty_submit used=%llu in_comp=%d\n",
           probe_used(s.graphics, s.ngraphics, self, &in_gfx),
           probe_find(s.compute, s.ncompute, self) != NULL);
  }
  return self;
}

/* Prerequisite for every other command: the NVIDIA ICD manifest is there and a
 * minimal instance + device can be created through it. */
static int cmd_icd(void) {
  static const char *paths[] = {"/etc/vulkan/icd.d/nvidia_icd.json",
                                "/usr/share/vulkan/icd.d/nvidia_icd.json"};
  int found = 0;
  char line[512];
  for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
    FILE *f = fopen(paths[i], "r");
    if (f == NULL) continue;
    found = 1;
    printf("ICD manifest=%s\n", paths[i]);
    while (fgets(line, sizeof(line), f)) printf("ICD   %s", line);
    fclose(f);
  }
  probe_vk_t v;
  probe_vk_load(&v);
  probe_vk_instance(&v);
  probe_vk_device(&v, 0, NULL, 0);
  FILE *f = fopen("/proc/self/maps", "r");
  char seen[512] = "";
  while (f && fgets(line, sizeof(line), f)) {
    char *so = strstr(line, "libGLX_nvidia");
    if (so == NULL) so = strstr(line, "libEGL_nvidia");
    if (so && !seen[0]) snprintf(seen, sizeof(seen), "%.*s", (int)strcspn(so, "\n"), so);
  }
  if (f) fclose(f);
  probe_print_gpu_libs("icd_after_device_no_nvml_loaded");
  printf("RESULT ICD manifest_found=%d vkCreateInstance=ok vkCreateDevice=ok icd_library=%s\n", found,
         seen[0] ? seen : "not-mapped");
  probe_vk_close(&v);
  return found && seen[0] ? 0 : 1;
}

static int cmd_info(void) {
  probe_vk_t v;
  probe_nvml_t n;
  probe_vk_load(&v);
  probe_vk_instance(&v);
  probe_nvml_open(&n, v.gpu_uuid);
  probe_vk_print_memory(&v);
  probe_vk_close(&v);
  return 0;
}

static int cmd_commit(uint64_t size, int iters, int compute_only) {
  probe_vk_t v;
  probe_nvml_t n;
  unsigned int self = bring_up(&v, &n, compute_only, 1, NULL, 0);
  if (self == 0) {
    printf("VERDICT G0-1 FAIL: this process is in neither NVML list\n");
    return 2;
  }
  uint32_t type = (uint32_t)probe_vk_vram_type(&v);
  probe_vk_print_memory(&v);
  printf("CONFIG size=%llu iterations=%d memory_type=%u nvml_pid=%u\n", (unsigned long long)size,
         iters, type, self);

  int pass[NTARGETS] = {0}, control_changed = 0, comp_seen = 0, na_seen = 0, never_back = 0;
  long long min_delta[NTARGETS], max_delta[NTARGETS];
  double max_query_us = 0, free_ms_min = 1e12, free_ms_max = 0, free_ms_sum = 0;
  double alloc_us_max = 0;
  for (int t = 0; t < NTARGETS; t++) {
    min_delta[t] = INT64_MAX;
    max_delta[t] = INT64_MIN;
  }
  usleep(300000);

  for (int it = 0; it < iters; it++) {
    sample_t pre, series[NTARGETS];

    /* control: the same sampling schedule with nothing allocated */
    take(&n, self, probe_now_ns(), &pre);
    sample_series(&n, self, probe_now_ns(), series);
    for (int t = 0; t < NTARGETS; t++) {
      print_sample("control", it, k_target_name[t], &series[t], &pre);
      if (series[t].gfx != pre.gfx) control_changed++;
    }

    take(&n, self, probe_now_ns(), &pre);
    VkDeviceMemory mem;
    uint64_t t0 = probe_now_ns();
    VkResult r = probe_vk_alloc(&v, type, size, NULL, &mem);
    uint64_t ref = probe_now_ns();
    if (r != VK_SUCCESS) DIE("vkAllocateMemory(%llu) = %d", (unsigned long long)size, r);
    sample_series(&n, self, ref, series);
    if ((ref - t0) / 1e3 > alloc_us_max) alloc_us_max = (ref - t0) / 1e3;
    print_sample("pre_alloc", it, "-", &pre, &pre);
    for (int t = 0; t < NTARGETS; t++) {
      print_sample("alloc", it, k_target_name[t], &series[t], &pre);
      long long d = (long long)(series[t].gfx - pre.gfx);
      if (series[t].gfx == PROBE_NA) na_seen++;
      if (series[t].in_gfx && series[t].gfx != PROBE_NA && d >= (long long)size) pass[t]++;
      if (d < min_delta[t]) min_delta[t] = d;
      if (d > max_delta[t]) max_delta[t] = d;
      if (series[t].in_comp) comp_seen++;
      double q = (series[t].end_ns - series[t].start_ns) / 1e3;
      if (q > max_query_us) max_query_us = q;
    }

    /* G0-3: free, then poll back to back until the usage is gone */
    sample_t held, now;
    take(&n, self, probe_now_ns(), &held);
    v.vkFreeMemory(v.device, mem, NULL);
    ref = probe_now_ns();
    int polls = 0;
    do {
      take(&n, self, ref, &now);
      polls++;
      if (polls == 1) print_sample("free_first", it, "-", &now, &held);
    } while (now.gfx > pre.gfx && now.end_ns < 3000000000ULL);
    double ms = now.end_ns / 1e6;
    printf("FREE iter=%d polls=%d gone_after_ms=%.3f residual=%lld\n", it, polls, ms,
           (long long)(now.gfx - pre.gfx));
    if (now.gfx > pre.gfx) never_back++;
    if (ms < free_ms_min) free_ms_min = ms;
    if (ms > free_ms_max) free_ms_max = ms;
    free_ms_sum += ms;
    usleep(200000);
  }

  for (int t = 0; t < NTARGETS; t++) {
    printf("RESULT G0-2 size=%llu target=%s pass=%d/%d min_delta=%lld max_delta=%lld\n",
           (unsigned long long)size, k_target_name[t], pass[t], iters, min_delta[t], max_delta[t]);
  }
  printf("RESULT G0-2 size=%llu control_samples_changed=%d/%d max_alloc_call_us=%.1f "
         "max_nvml_sample_us=%.1f compute_list_hits=%d na_hits=%d\n",
         (unsigned long long)size, control_changed, iters * NTARGETS, alloc_us_max, max_query_us,
         comp_seen, na_seen);
  printf("RESULT G0-3 size=%llu gone_ms min=%.3f avg=%.3f max=%.3f not_gone_in_3s=%d/%d\n",
         (unsigned long long)size, free_ms_min, free_ms_sum / iters, free_ms_max, never_back, iters);
  probe_print_gpu_libs("after_allocations");
  probe_vk_close(&v);
  usleep(200000);
  probe_snapshot(&n, &g_scratch);
  probe_dump("after_destroy", &g_scratch);
  return 0;
}

/* The enforcement scenario: no pause between allocations, one query right after
 * each. With keep=1 the blocks are never bound or touched either. */
static int cmd_burst(uint64_t size, int count, int until_refused, int gate) {
  probe_vk_t v;
  probe_nvml_t n;
  unsigned int self = bring_up(&v, &n, 0, 0, NULL, 0);
  if (self == 0) DIE("cannot identify own pid");
  uint32_t type = (uint32_t)probe_vk_vram_type(&v);
  static VkDeviceMemory mem[4096];
  if (count > 4096) count = 4096;
  sample_t base, s;
  take(&n, self, probe_now_ns(), &base);
  printf("CONFIG size=%llu count=%d memory_type=%u base_gfx=%llu base_dev=%llu\n",
         (unsigned long long)size, count, type, base.gfx, base.dev);
  char c;
  if (gate) {
    printf("READY pid=%d\n", (int)getpid());
    if (read(0, &c, 1) != 1) DIE("no start byte");
  }
  int done = 0, short_hits = 0;
  VkResult r = VK_SUCCESS;
  long long min_excess = INT64_MAX;
  for (; done < count; done++) {
    r = probe_vk_alloc(&v, type, size, NULL, &mem[done]);
    if (r != VK_SUCCESS) break;
    uint64_t ref = probe_now_ns();
    take(&n, self, ref, &s);
    long long excess = (long long)(s.gfx - base.gfx) - (long long)(size * (uint64_t)(done + 1));
    if (excess < 0) short_hits++;
    if (excess < min_excess) min_excess = excess;
    printf("BURST i=%d start_us=%.1f gfx_delta=%lld expected_at_least=%llu excess=%lld "
           "dev_delta=%lld\n",
           done, s.start_ns / 1e3, (long long)(s.gfx - base.gfx),
           (unsigned long long)(size * (uint64_t)(done + 1)), excess,
           (long long)(s.dev - base.dev));
  }
  take(&n, self, probe_now_ns(), &s);
  printf("RESULT %s size=%llu allocated_blocks=%d allocated_bytes=%llu last_result=%d "
         "nvml_delta=%lld short_samples=%d min_excess=%lld dev_used=%llu\n",
         until_refused ? "FILL" : "BURST", (unsigned long long)size, done,
         (unsigned long long)(size * (uint64_t)done), r, (long long)(s.gfx - base.gfx), short_hits,
         done ? min_excess : 0, s.dev);
  while (gate && read(0, &c, 1) > 0) {
  }
  for (int i = 0; i < done; i++) v.vkFreeMemory(v.device, mem[i], NULL);
  usleep(200000);
  take(&n, self, probe_now_ns(), &s);
  printf("RESULT after_free nvml_delta=%lld\n", (long long)(s.gfx - base.gfx));
  probe_vk_close(&v);
  return 0;
}

static int cmd_types(uint64_t size) {
  probe_vk_t v;
  probe_nvml_t n;
  unsigned int self = bring_up(&v, &n, 0, 0, NULL, 0);
  if (self == 0) DIE("cannot identify own pid");
  probe_vk_print_memory(&v);
  for (uint32_t t = 0; t < v.mem.memoryTypeCount; t++) {
    sample_t pre, s;
    usleep(200000);
    take(&n, self, probe_now_ns(), &pre);
    VkDeviceMemory mem;
    VkResult r = probe_vk_alloc(&v, t, size, NULL, &mem);
    uint64_t ref = probe_now_ns();
    take(&n, self, ref, &s);
    uint32_t heap = v.mem.memoryTypes[t].heapIndex;
    printf("RESULT TYPE type=%u flags=0x%x heap=%u heap_device_local=%d size=%llu result=%d "
           "start_us=%.1f gfx_delta=%lld dev_delta=%lld\n",
           t, v.mem.memoryTypes[t].propertyFlags, heap,
           (v.mem.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0,
           (unsigned long long)size, r, s.start_ns / 1e3, (long long)(s.gfx - pre.gfx),
           (long long)(s.dev - pre.dev));
    if (r == VK_SUCCESS) v.vkFreeMemory(v.device, mem, NULL);
  }
  probe_vk_close(&v);
  return 0;
}

/* G0-8: one instance configuration, run in its own process because calling an
 * entry point whose extension is not enabled is allowed to crash. */
static void uuid_case(const char *label, uint32_t api, const char *const *exts, uint32_t next) {
  probe_vk_t v;
  probe_vk_load(&v);
  VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = api};
  VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                             .pApplicationInfo = &app,
                             .enabledExtensionCount = next,
                             .ppEnabledExtensionNames = exts};
  VkResult r = v.vkCreateInstance(&ci, NULL, &v.instance);
  if (r != VK_SUCCESS) {
    printf("RESULT G0-8 case=%s vkCreateInstance=%d\n", label, r);
    return;
  }
  PFN_vkEnumeratePhysicalDevices en =
      (PFN_vkEnumeratePhysicalDevices)v.gipa(v.instance, "vkEnumeratePhysicalDevices");
  PFN_vkGetPhysicalDeviceProperties props =
      (PFN_vkGetPhysicalDeviceProperties)v.gipa(v.instance, "vkGetPhysicalDeviceProperties");
  VkPhysicalDevice devs[16], phys = NULL;
  uint32_t n = 16;
  en(v.instance, &n, devs);
  for (uint32_t i = 0; i < n; i++) {
    VkPhysicalDeviceProperties p;
    props(devs[i], &p);
    if (p.vendorID == NVIDIA_VENDOR) {
      phys = devs[i];
      break;
    }
  }
  if (phys == NULL) {
    printf("RESULT G0-8 case=%s no NVIDIA device among %u\n", label, n);
    return;
  }
  const char *names[2] = {"vkGetPhysicalDeviceProperties2", "vkGetPhysicalDeviceProperties2KHR"};
  for (int i = 0; i < 2; i++) {
    PFN_vkGetPhysicalDeviceProperties2 p2fn =
        (PFN_vkGetPhysicalDeviceProperties2)v.gipa(v.instance, names[i]);
    if (p2fn == NULL) {
      printf("RESULT G0-8 case=%s fn=%s gipa=NULL\n", label, names[i]);
      continue;
    }
    VkPhysicalDeviceIDProperties id;
    memset(&id, 0, sizeof(id));
    id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    /* two fill patterns: tells "not written" apart from "written as zero" */
    for (int fill = 0; fill < 2; fill++) {
      memset(id.deviceUUID, fill ? 0xAA : 0x00, VK_UUID_SIZE);
      id.pNext = NULL;
      VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                        .pNext = &id};
      p2fn(phys, &p2);
      char u[48];
      probe_format_uuid(id.deviceUUID, u, sizeof(u));
      printf("RESULT G0-8 case=%s fn=%s prefill=%s deviceUUID=%s\n", label, names[i],
             fill ? "0xAA" : "0x00", u);
      fflush(stdout);
    }
  }
  v.vkDestroyInstance =
      (PFN_vkDestroyInstance)v.gipa(v.instance, "vkDestroyInstance");
  v.vkDestroyInstance(v.instance, NULL);
}

static int cmd_uuid(void) {
  const char *props2 = "VK_KHR_get_physical_device_properties2";
  const char *extcaps = "VK_KHR_external_memory_capabilities";
  const char *both[2] = {props2, extcaps};
  struct {
    const char *label;
    uint32_t api;
    const char *const *exts;
    uint32_t n;
  } cases[] = {
      {"api1.0-none", VK_API_VERSION_1_0, NULL, 0},
      {"api1.0-props2-only", VK_API_VERSION_1_0, &props2, 1},
      {"api1.0-extcaps-only", VK_API_VERSION_1_0, &extcaps, 1},
      {"api1.0-both", VK_API_VERSION_1_0, both, 2},
      {"api1.1-reference", VK_API_VERSION_1_1, NULL, 0},
  };
  probe_nvml_t n;
  probe_nvml_open(&n, NULL);
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    fflush(stdout);
    pid_t p = fork();
    if (p == 0) {
      uuid_case(cases[i].label, cases[i].api, cases[i].exts, cases[i].n);
      fflush(stdout);
      _exit(0);
    }
    int st = 0;
    waitpid(p, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
      printf("RESULT G0-8 case=%s child died status=0x%x\n", cases[i].label, st);
    }
  }
  return 0;
}

static int cmd_hold(uint64_t size) {
  probe_vk_t v;
  probe_nvml_t n;
  unsigned int self = bring_up(&v, &n, 0, 0, NULL, 0);
  VkDeviceMemory mem = VK_NULL_HANDLE;
  if (size) VKCHECK(probe_vk_alloc(&v, (uint32_t)probe_vk_vram_type(&v), size, NULL, &mem));
  probe_snapshot(&n, &g_scratch);
  printf("READY getpid=%d nvml_pid=%u used=%llu\n", (int)getpid(), self,
         probe_used(g_scratch.graphics, g_scratch.ngraphics, self, NULL));
  fflush(stdout);
  char c;
  while (read(0, &c, 1) > 0) {
  }
  if (mem) v.vkFreeMemory(v.device, mem, NULL);
  probe_vk_close(&v);
  return 0;
}

/* No NVML in this process (and therefore none of the libraries NVML pulls in):
 * whatever another process sees of it in the NVML lists comes from Vulkan alone. */
static int cmd_vkonly(uint64_t size, int compute_only) {
  probe_vk_t v;
  probe_vk_load(&v);
  probe_vk_instance(&v);
  printf("STAGE instance pid=%d\n", (int)getpid());
  char c;
  if (read(0, &c, 1) <= 0) return 0;
  probe_vk_device(&v, compute_only, NULL, 0);
  printf("STAGE device family=%u pid=%d\n", v.queue_family, (int)getpid());
  if (read(0, &c, 1) <= 0) return 0;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VKCHECK(probe_vk_alloc(&v, (uint32_t)probe_vk_vram_type(&v), size, NULL, &mem));
  printf("STAGE allocated bytes=%llu pid=%d\n", (unsigned long long)size, (int)getpid());
  probe_print_gpu_libs("vkonly_after_alloc");
  while (read(0, &c, 1) > 0) {
  }
  v.vkFreeMemory(v.device, mem, NULL);
  probe_vk_close(&v);
  return 0;
}

/* Device memory until refused, then each host (not device-local) type: the
 * limit must not touch host memory however full the device is. */
static int cmd_hostfull(uint64_t size) {
  probe_vk_t v;
  probe_vk_load(&v);
  probe_vk_instance(&v);
  probe_vk_device(&v, 0, NULL, 0);
  uint32_t vram = (uint32_t)probe_vk_vram_type(&v);
  static VkDeviceMemory mem[4096];
  int held = 0;
  VkResult r = VK_SUCCESS;
  while (held < 4096 && (r = probe_vk_alloc(&v, vram, size, NULL, &mem[held])) == VK_SUCCESS) held++;
  printf("RESULT HOSTFULL device_blocks=%d device_bytes=%llu refused_with=%d\n", held,
         (unsigned long long)size * (unsigned long long)held, r);
  int failures = 0;
  for (uint32_t t = 0; t < v.mem.memoryTypeCount; t++) {
    uint32_t heap = v.mem.memoryTypes[t].heapIndex;
    if (v.mem.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) continue;
    VkDeviceMemory h;
    VkResult hr = probe_vk_alloc(&v, t, size, NULL, &h);
    printf("RESULT HOSTFULL host_type=%u flags=0x%x size=%llu result=%d\n", t,
           v.mem.memoryTypes[t].propertyFlags, (unsigned long long)size, hr);
    failures += hr != VK_SUCCESS;
    if (hr == VK_SUCCESS) v.vkFreeMemory(v.device, h, NULL);
  }
  for (int i = 0; i < held; i++) v.vkFreeMemory(v.device, mem[i], NULL);
  probe_vk_close(&v);
  return failures ? 1 : 0;
}

typedef struct {
  const probe_vk_t *v;
  uint32_t type;
  uint64_t size;
  pthread_barrier_t *start;
  int blocks;
  VkDeviceMemory mem[512];
} thread_arg_t;

static void *allocate_until_refused(void *p) {
  thread_arg_t *a = p;
  pthread_barrier_wait(a->start);
  while (a->blocks < 512 && probe_vk_alloc(a->v, a->type, a->size, NULL, &a->mem[a->blocks]) == VK_SUCCESS) {
    a->blocks++;
  }
  return NULL;
}

/* Several threads of one process racing for the same limit. */
static int cmd_threads(uint64_t size, int nthreads) {
  probe_vk_t v;
  probe_nvml_t n;
  unsigned int self = bring_up(&v, &n, 0, 0, NULL, 0);
  if (self == 0) DIE("cannot identify own pid");
  if (nthreads < 1 || nthreads > 64) DIE("1..64 threads");
  uint32_t type = (uint32_t)probe_vk_vram_type(&v);
  sample_t base, s;
  take(&n, self, probe_now_ns(), &base);
  static thread_arg_t args[64];
  pthread_t tid[64];
  pthread_barrier_t start;
  pthread_barrier_init(&start, NULL, (unsigned)nthreads);
  for (int i = 0; i < nthreads; i++) {
    args[i] = (thread_arg_t){.v = &v, .type = type, .size = size, .start = &start};
    pthread_create(&tid[i], NULL, allocate_until_refused, &args[i]);
  }
  int total = 0;
  for (int i = 0; i < nthreads; i++) {
    pthread_join(tid[i], NULL);
    total += args[i].blocks;
  }
  take(&n, self, probe_now_ns(), &s);
  printf("RESULT THREADS threads=%d size=%llu blocks=%d bytes=%llu base_gfx=%llu nvml_delta=%lld dev_used=%llu\n",
         nthreads, (unsigned long long)size, total, (unsigned long long)size * (unsigned long long)total,
         base.gfx, (long long)(s.gfx - base.gfx), s.dev);
  for (int i = 0; i < nthreads; i++) {
    for (int b = 0; b < args[i].blocks; b++) v.vkFreeMemory(v.device, args[i].mem[b], NULL);
  }
  probe_vk_close(&v);
  return 0;
}

static int by_value(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static void query_budget(const probe_vk_t *v, VkPhysicalDeviceMemoryProperties2 *p,
                         VkPhysicalDeviceMemoryBudgetPropertiesEXT *b) {
  memset(b, 0, sizeof(*b));
  b->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
  memset(p, 0, sizeof(*p));
  p->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
  p->pNext = b;
  v->vkGetPhysicalDeviceMemoryProperties2(v->phys, p);
}

static int cmd_budget(int iters) {
  probe_vk_t v;
  probe_vk_load(&v);
  probe_vk_instance(&v);
  VkPhysicalDeviceMemoryProperties2 p;
  VkPhysicalDeviceMemoryBudgetPropertiesEXT b;
  query_budget(&v, &p, &b);
  for (uint32_t i = 0; i < p.memoryProperties.memoryHeapCount; i++) {
    const VkMemoryHeap *h = &p.memoryProperties.memoryHeaps[i];
    printf("BUDGET heap=%u flags=0x%x size_mib=%llu budget_mib=%llu usage_mib=%llu available_mib=%lld\n", i,
           h->flags, (unsigned long long)(h->size / MIB), (unsigned long long)(b.heapBudget[i] / MIB),
           (unsigned long long)(b.heapUsage[i] / MIB),
           ((long long)b.heapBudget[i] - (long long)b.heapUsage[i]) / (long long)MIB);
  }
  if (iters > 0) {
    uint64_t *ns = calloc((size_t)iters, sizeof(*ns));
    if (ns == NULL) DIE("calloc");
    for (int i = 0; i < iters; i++) {
      uint64_t t0 = probe_now_ns();
      query_budget(&v, &p, &b);
      ns[i] = probe_now_ns() - t0;
    }
    qsort(ns, (size_t)iters, sizeof(*ns), by_value);
    printf("RESULT budget_latency n=%d p50_us=%.1f p99_us=%.1f max_us=%.1f\n", iters, ns[iters / 2] / 1e3,
           ns[(size_t)((iters - 1) * 0.99)] / 1e3, ns[iters - 1] / 1e3);
    free(ns);
  }
  probe_vk_close(&v);
  return 0;
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char *cmd = argc > 1 ? argv[1] : "";
  uint64_t size = argc > 2 ? strtoull(argv[2], NULL, 10) * MIB : 0;
  probe_env_header("vk_probe");
  printf("CMD");
  for (int i = 1; i < argc; i++) printf(" %s", argv[i]);
  putchar('\n');
  if (strcmp(cmd, "icd") == 0) return cmd_icd();
  if (strcmp(cmd, "info") == 0) return cmd_info();
  if (strcmp(cmd, "uuid") == 0) return cmd_uuid();
  if (strcmp(cmd, "commit") == 0 && argc > 3) {
    return cmd_commit(size, atoi(argv[3]), argc > 4 && strcmp(argv[4], "compute") == 0);
  }
  if (strcmp(cmd, "burst") == 0 && argc > 3) return cmd_burst(size, atoi(argv[3]), 0, 0);
  if (strcmp(cmd, "fill") == 0 && argc > 2) return cmd_burst(size, 4096, 1, 0);
  if (strcmp(cmd, "fillgate") == 0 && argc > 2) return cmd_burst(size, 4096, 1, 1);
  if (strcmp(cmd, "types") == 0 && argc > 2) return cmd_types(size);
  if (strcmp(cmd, "hold") == 0 && argc > 2) return cmd_hold(size);
  if (strcmp(cmd, "budget") == 0) return cmd_budget(argc > 2 ? atoi(argv[2]) : 0);
  if (strcmp(cmd, "hostfull") == 0 && argc > 2) return cmd_hostfull(size);
  if (strcmp(cmd, "threads") == 0 && argc > 3) return cmd_threads(size, atoi(argv[3]));
  if (strcmp(cmd, "vkonly") == 0 && argc > 2) {
    return cmd_vkonly(size, argc > 3 && strcmp(argv[3], "compute") == 0);
  }
  fprintf(stderr, "usage: %s icd|info|uuid|commit MiB N [compute]|burst MiB N|fill MiB|types MiB|hold MiB|vkonly MiB|budget [N]|hostfull MiB|threads MiB N\n",
          argv[0]);
  return 64;
}
