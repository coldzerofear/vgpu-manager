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

/* get_used_gpu_memory_by_device() with orphaned exports, over a faked NVML:
 * the charge, the cap by unattributed memory, the choice between
 * nvmlDeviceGetMemoryInfo_v2 and v1, and that no mode judges the ownership of
 * an exporter -- the registry is the accounting unit's own. No GPU. */
#include <sys/eventfd.h>

#include "include/hook.h"
#include "include/nvml-helper.h"
#include "include/orphan.h"
#include "orphan_test.h"

extern entry_t nvml_library_entry[];
extern resource_data_t *g_vgpu_config;

#define UUID "GPU-11111111-2222-3333-4444-555555555555"
#define SELF_USED (150 * MIB) /* two processes, one of them in both lists */

static unsigned long long g_v2_used, g_v1_used;
static int g_v2_calls, g_v1_calls;
static nvmlReturn_t g_v2_return = NVML_SUCCESS;

static nvmlReturn_t fake_compute(nvmlDevice_t d, unsigned int *n, nvmlProcessInfo_t *p) {
  (void)d;
  memset(p, 0, sizeof(*p));
  p[0].pid = 101;
  p[0].usedGpuMemory = 100 * MIB;
  *n = 1;
  return NVML_SUCCESS;
}
static nvmlReturn_t fake_graphics(nvmlDevice_t d, unsigned int *n, nvmlProcessInfo_t *p) {
  (void)d;
  memset(p, 0, 2 * sizeof(*p));
  p[0].pid = 101;
  p[0].usedGpuMemory = 100 * MIB;
  p[1].pid = 202;
  p[1].usedGpuMemory = 50 * MIB;
  *n = 2;
  return NVML_SUCCESS;
}
static nvmlReturn_t fake_index(nvmlDevice_t d, unsigned int *i) {
  (void)d;
  *i = 0;
  return NVML_SUCCESS;
}
static nvmlReturn_t fake_uuid(nvmlDevice_t d, char *u, unsigned int n) {
  (void)d;
  snprintf(u, n, "%s", UUID);
  return NVML_SUCCESS;
}
static nvmlReturn_t fake_meminfo_v2(nvmlDevice_t d, nvmlMemory_v2_t *m) {
  (void)d;
  g_v2_calls++;
  if (m->version != (unsigned int)(sizeof(*m) | (2U << 24))) return NVML_ERROR_ARGUMENT_VERSION_MISMATCH;
  m->used = g_v2_used;
  return g_v2_return;
}
static nvmlReturn_t fake_meminfo(nvmlDevice_t d, nvmlMemory_t *m) {
  (void)d;
  g_v1_calls++;
  m->used = g_v1_used;
  return NVML_SUCCESS;
}

static unsigned long long used_now(void) {
  size_t used = 0;
  get_used_gpu_memory_by_device(&used, (nvmlDevice_t)(uintptr_t)1);
  return used;
}

static void install(int mode) {
  static resource_data_t config;
  memset(&config, 0, sizeof(config));
  config.compatibility_mode = mode;
  config.devices[0].activate = 1;
  snprintf(config.devices[0].uuid, sizeof(config.devices[0].uuid), "%s", UUID);
  g_vgpu_config = &config;
  nvml_library_entry[NVML_ENTRY_ENUM(nvmlDeviceGetComputeRunningProcesses_v3)].fn_ptr = fake_compute;
  nvml_library_entry[NVML_ENTRY_ENUM(nvmlDeviceGetGraphicsRunningProcesses_v3)].fn_ptr = fake_graphics;
  nvml_library_entry[NVML_ENTRY_ENUM(nvmlDeviceGetIndex)].fn_ptr = fake_index;
  nvml_library_entry[NVML_ENTRY_ENUM(nvmlDeviceGetUUID)].fn_ptr = fake_uuid;
  nvml_library_entry[NVML_ENTRY_ENUM(nvmlDeviceGetMemoryInfo_v2)].fn_ptr = fake_meminfo_v2;
  nvml_library_entry[NVML_ENTRY_ENUM(nvmlDeviceGetMemoryInfo)].fn_ptr = fake_meminfo;
}

static void write_pids(int a, int b) {
  FILE *f = fopen(CONTAINER_PIDS_CONFIG_FILE_PATH, "w");
  REQUIRE(f != NULL, "pids.config");
  if (a) fprintf(f, "%d\n", a);
  fprintf(f, "%d\n", b);
  fclose(f);
}

int main(void) {
  test_session();
  install(HOST_COMPATIBILITY_MODE);

  unsigned long long u = used_now();
  CHECK(u == SELF_USED, "baseline %llu", u / MIB);
  CHECK(g_v1_calls == 0 && g_v2_calls == 0 && orphan_fdinfo_reads() == 0,
        "work done with nothing exported: v1=%d v2=%d fdinfo=%lu", g_v1_calls, g_v2_calls,
        orphan_fdinfo_reads());

  uint32_t g = orphan_new_group();
  int fd = eventfd(0, EFD_CLOEXEC);
  REQUIRE(fd >= 0, "eventfd");
  int r = orphan_export_register(fd, 0, 64 * MIB, g);
  CHECK(r == 0, "register %d", r);
  g_v2_used = SELF_USED + 200 * MIB;
  g_v1_used = SELF_USED + 600 * MIB;
  u = used_now();
  CHECK(u == SELF_USED, "an export whose object is alive was charged: %llu", u / MIB);
  CHECK(g_v2_calls == 0 && g_v1_calls == 0, "device query without an orphan");

  orphan_export_released(g);
  u = used_now();
  CHECK(u == SELF_USED + 64 * MIB, "orphan not charged: %llu", u / MIB);
  CHECK(g_v2_calls == 1 && g_v1_calls == 0, "v2 preferred: v2=%d v1=%d", g_v2_calls, g_v1_calls);

  g_v2_used = SELF_USED + 10 * MIB;
  u = used_now();
  CHECK(u == SELF_USED + 10 * MIB, "not capped by unattributed: %llu", u / MIB);
  g_v2_used = SELF_USED - 10 * MIB;
  u = used_now();
  CHECK(u == SELF_USED, "negative unattributed charged: %llu", u / MIB);

  g_v2_return = NVML_ERROR_NOT_SUPPORTED;
  g_v1_calls = 0;
  u = used_now();
  CHECK(u == SELF_USED + 64 * MIB && g_v1_calls == 1, "v1 fallback on error: %llu v1=%d", u / MIB, g_v1_calls);
  g_v2_return = NVML_SUCCESS;
  nvml_library_entry[NVML_ENTRY_ENUM(nvmlDeviceGetMemoryInfo_v2)].fn_ptr = NULL;
  g_v1_calls = 0;
  g_v1_used = SELF_USED + 20 * MIB;
  u = used_now();
  CHECK(u == SELF_USED + 20 * MIB && g_v1_calls == 1, "v1 when v2 is absent: %llu v1=%d", u / MIB, g_v1_calls);

  /* SESSION mode: process usage comes from pids.config, orphans from the
   * registry, whether or not the exporter is listed */
  install(SESSION_COMPATIBILITY_MODE);
  g_v2_used = 500 * MIB;
  write_pids(0, 101);
  u = used_now();
  CHECK(u == 100 * MIB + 64 * MIB, "session mode: %llu", u / MIB);

  /* cgroup mode with no host proc mounted attributes no process to us, and the
   * orphan is still ours */
  install(CGROUPV2_COMPATIBILITY_MODE);
  u = used_now();
  CHECK(u == 64 * MIB, "cgroup mode: %llu", u / MIB);

  close(fd);
  return test_report("test_orphan_accounting");
}
