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

/* NVML access shared by the Vulkan G0 probes. libnvidia-ml is dlopen'ed, never
 * linked, so that a probe running under a preloaded libvgpu-control.so goes
 * through the same dlsym path an application would. */
#ifndef VK_PROBE_NVML_H
#define VK_PROBE_NVML_H

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* The library's NVML subset, so the structs are the ones it reads. It cannot sit
 * next to <cuda.h>, so the one CUDA probe takes the toolkit's <nvml.h>. */
#ifdef PROBE_TOOLKIT_NVML
#include <nvml.h>
#else
#include "nvml-subset.h"
#endif

#define PROBE_MAX_PIDS 1024
#define PROBE_NA ((unsigned long long)-1) /* NVML_VALUE_NOT_AVAILABLE */
#define MIB (1024ULL * 1024ULL)

#define DIE(...)                                                                \
  do {                                                                          \
    fprintf(stderr, "FATAL %s:%d: ", __FILE__, __LINE__);                       \
    fprintf(stderr, __VA_ARGS__);                                               \
    fputc('\n', stderr);                                                        \
    exit(1);                                                                    \
  } while (0)

typedef nvmlReturn_t (*pfn_nvml_void)(void);
typedef nvmlReturn_t (*pfn_nvml_by_uuid)(const char *, nvmlDevice_t *);
typedef nvmlReturn_t (*pfn_nvml_by_index)(unsigned int, nvmlDevice_t *);
typedef nvmlReturn_t (*pfn_nvml_procs)(nvmlDevice_t, unsigned int *, nvmlProcessInfo_t *);
typedef nvmlReturn_t (*pfn_nvml_meminfo)(nvmlDevice_t, nvmlMemory_t *);
typedef nvmlReturn_t (*pfn_nvml_sysstr)(char *, unsigned int);
typedef nvmlReturn_t (*pfn_nvml_devstr)(nvmlDevice_t, char *, unsigned int);

typedef struct {
  nvmlDevice_t dev;
  pfn_nvml_procs compute;
  pfn_nvml_procs graphics;
  pfn_nvml_meminfo meminfo;
} probe_nvml_t;

typedef struct {
  nvmlProcessInfo_t compute[PROBE_MAX_PIDS];
  nvmlProcessInfo_t graphics[PROBE_MAX_PIDS];
  unsigned int ncompute, ngraphics;
  nvmlReturn_t rcompute, rgraphics;
  unsigned long long dev_used; /* nvmlDeviceGetMemoryInfo.used */
} probe_snapshot_t;

static inline uint64_t probe_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline void *probe_sym(void *lib, const char *name) {
  void *p = dlsym(lib, name);
  if (p == NULL) DIE("missing symbol %s", name);
  return p;
}

/* uuid may be NULL: take device 0. */
static inline void probe_nvml_open(probe_nvml_t *n, const char *uuid) {
  void *lib = dlopen("libnvidia-ml.so.1", RTLD_NOW);
  if (lib == NULL) DIE("dlopen libnvidia-ml.so.1: %s", dlerror());
  nvmlReturn_t r = ((pfn_nvml_void)probe_sym(lib, "nvmlInit_v2"))();
  if (r != NVML_SUCCESS) DIE("nvmlInit_v2 = %d", r);
  if (uuid != NULL) {
    r = ((pfn_nvml_by_uuid)probe_sym(lib, "nvmlDeviceGetHandleByUUID"))(uuid, &n->dev);
  } else {
    r = ((pfn_nvml_by_index)probe_sym(lib, "nvmlDeviceGetHandleByIndex_v2"))(0, &n->dev);
  }
  if (r != NVML_SUCCESS) DIE("nvml device handle (uuid %s) = %d", uuid ? uuid : "-", r);
  /* The same entry points the library prefers (_v3). */
  n->compute = (pfn_nvml_procs)probe_sym(lib, "nvmlDeviceGetComputeRunningProcesses_v3");
  n->graphics = (pfn_nvml_procs)probe_sym(lib, "nvmlDeviceGetGraphicsRunningProcesses_v3");
  n->meminfo = (pfn_nvml_meminfo)probe_sym(lib, "nvmlDeviceGetMemoryInfo");

  char drv[96] = "?", ver[96] = "?", name[96] = "?", dutext[96] = "?";
  ((pfn_nvml_sysstr)probe_sym(lib, "nvmlSystemGetDriverVersion"))(drv, sizeof(drv));
  ((pfn_nvml_sysstr)probe_sym(lib, "nvmlSystemGetNVMLVersion"))(ver, sizeof(ver));
  ((pfn_nvml_devstr)probe_sym(lib, "nvmlDeviceGetName"))(n->dev, name, sizeof(name));
  ((pfn_nvml_devstr)probe_sym(lib, "nvmlDeviceGetUUID"))(n->dev, dutext, sizeof(dutext));
  printf("ENV nvml_driver=%s nvml=%s gpu=\"%s\" uuid=%s\n", drv, ver, name, dutext);
}

static inline void probe_snapshot(const probe_nvml_t *n, probe_snapshot_t *s) {
  s->ncompute = PROBE_MAX_PIDS;
  s->rcompute = n->compute(n->dev, &s->ncompute, s->compute);
  if (s->rcompute != NVML_SUCCESS) s->ncompute = 0;
  s->ngraphics = PROBE_MAX_PIDS;
  s->rgraphics = n->graphics(n->dev, &s->ngraphics, s->graphics);
  if (s->rgraphics != NVML_SUCCESS) s->ngraphics = 0;
  nvmlMemory_t m;
  memset(&m, 0, sizeof(m));
  s->dev_used = n->meminfo(n->dev, &m) == NVML_SUCCESS ? m.used : PROBE_NA;
}

static inline const nvmlProcessInfo_t *probe_find(const nvmlProcessInfo_t *list, unsigned int n,
                                                  unsigned int pid) {
  for (unsigned int i = 0; i < n; i++) {
    if (list[i].pid == pid) return &list[i];
  }
  return NULL;
}

static inline void probe_print_list(const char *tag, const char *which, nvmlReturn_t ret,
                                    const nvmlProcessInfo_t *list, unsigned int n) {
  printf("LIST %s %s ret=%d n=%u", tag, which, ret, n);
  for (unsigned int i = 0; i < n; i++) {
    if (list[i].usedGpuMemory == PROBE_NA) {
      printf(" [pid=%u used=N/A]", list[i].pid);
    } else {
      printf(" [pid=%u used=%llu]", list[i].pid, list[i].usedGpuMemory);
    }
  }
  putchar('\n');
}

static inline void probe_dump(const char *tag, const probe_snapshot_t *s) {
  probe_print_list(tag, "graphics", s->rgraphics, s->graphics, s->ngraphics);
  probe_print_list(tag, "compute", s->rcompute, s->compute, s->ncompute);
  printf("LIST %s device used=%llu\n", tag, s->dev_used);
}

/* Which NVIDIA / CUDA libraries this process has mapped: the evidence for
 * "no CUDA context here" does not rest on the NVML compute list. */
static inline void probe_print_gpu_libs(const char *tag) {
  FILE *f = fopen("/proc/self/maps", "r");
  if (f == NULL) return;
  static char seen[64][256];
  int n = 0, cuda = 0;
  char line[4096];
  while (fgets(line, sizeof(line), f)) {
    char *path = strchr(line, '/');
    if (path == NULL) continue;
    path[strcspn(path, "\n")] = 0;
    const char *base = strrchr(path, '/') + 1;
    if (strncmp(base, "lib", 3) != 0) continue;
    if (!strstr(base, "nvidia") && !strstr(base, "cuda") && !strstr(base, "vgpu")) continue;
    int dup = 0;
    for (int i = 0; i < n; i++) dup |= strcmp(seen[i], base) == 0;
    if (dup || n >= 64) continue;
    snprintf(seen[n++], sizeof(seen[0]), "%.255s", base);
    if (strncmp(base, "libcuda.so", 10) == 0) cuda = 1;
  }
  fclose(f);
  printf("LIBS %s libcuda_mapped=%d:", tag, cuda);
  for (int i = 0; i < n; i++) printf(" %s", seen[i]);
  putchar('\n');
}

/* NVML reports PIDs of the host namespace, which a containerised probe cannot
 * learn from getpid(). So: our own pid if NVML lists it, otherwise the one pid
 * that was not there in `before`. 0 = not found or ambiguous. */
static inline unsigned int probe_self_pid(const probe_snapshot_t *before,
                                          const probe_snapshot_t *now) {
  unsigned int me = (unsigned int)getpid(), found = 0, count = 0;
  if (probe_find(now->graphics, now->ngraphics, me) || probe_find(now->compute, now->ncompute, me)) {
    return me;
  }
  const nvmlProcessInfo_t *lists[2] = {now->graphics, now->compute};
  unsigned int sizes[2] = {now->ngraphics, now->ncompute};
  for (int l = 0; l < 2; l++) {
    for (unsigned int i = 0; i < sizes[l]; i++) {
      unsigned int pid = lists[l][i].pid;
      if (pid == found) continue;
      if (probe_find(before->graphics, before->ngraphics, pid) ||
          probe_find(before->compute, before->ncompute, pid)) {
        continue;
      }
      found = pid;
      count++;
    }
  }
  return count == 1 ? found : 0;
}

/* used of `pid` in one list; 0 when absent; PROBE_NA passed through. */
static inline unsigned long long probe_used(const nvmlProcessInfo_t *list, unsigned int n,
                                            unsigned int pid, int *present) {
  const nvmlProcessInfo_t *p = pid ? probe_find(list, n, pid) : NULL;
  if (present) *present = p != NULL;
  return p ? p->usedGpuMemory : 0;
}

static inline void probe_env_header(const char *program) {
  char line[256], kernel[128] = "?", os[256] = "?";
  FILE *f = fopen("/proc/sys/kernel/osrelease", "r");
  if (f) {
    if (fgets(kernel, sizeof(kernel), f)) kernel[strcspn(kernel, "\n")] = 0;
    fclose(f);
  }
  f = fopen("/etc/os-release", "r");
  if (f) {
    while (fgets(line, sizeof(line), f)) {
      if (strncmp(line, "PRETTY_NAME=", 12) == 0) {
        line[strcspn(line, "\n")] = 0;
        snprintf(os, sizeof(os), "%s", line + 12);
      }
    }
    fclose(f);
  }
  const char *where = getenv("PROBE_ENV_LABEL");
  printf("ENV program=%s label=%s kernel=%s os=%s pid=%d preload_file=%s LD_PRELOAD=%s\n",
         program, where ? where : "unset", kernel, os, (int)getpid(),
         access("/etc/ld.so.preload", R_OK) == 0 ? "yes" : "no",
         getenv("LD_PRELOAD") ? getenv("LD_PRELOAD") : "-");
  f = fopen("/proc/self/maps", "r");
  int vgpu = 0;
  if (f) {
    char big[4096];
    while (fgets(big, sizeof(big), f)) {
      if (strstr(big, "libvgpu-control.so")) vgpu = 1;
    }
    fclose(f);
  }
  printf("ENV libvgpu_control_mapped=%d\n", vgpu);
}

#endif /* VK_PROBE_NVML_H */
