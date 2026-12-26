/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "hook.h"

void init_g_vgpu_config_by_env(resource_data_t **data);

#define GPU_A "GPU-00000000-0000-0000-0000-000000000001"
#define GPU_B "GPU-00000000-0000-0000-0000-000000000002"
#define GPU_C "GPU-00000000-0000-0000-0000-000000000003"
#define MIB (1024ULL * 1024)

struct expected_device {
  unsigned slot;
  const char *uuid;
  unsigned memory_mib;
  unsigned real_mib;
  int core;
};

struct test_case {
  const char *name;
  const char *manager_list;
  const char *nvidia_list;
  const char *indexed[MAX_DEVICE_COUNT];
  struct expected_device devices[2];
};

static const struct test_case cases[] = {
  {"slot zero", "", GPU_C, {[0] = GPU_A}, {{0, GPU_A, 512, 512, 20}}},
  {"slot one only", "", GPU_C, {[1] = GPU_B}, {{1, GPU_B, 768, 768, 25}}},
  {"two sparse slots", "", GPU_C, {[1] = GPU_B, [3] = GPU_A},
   {{1, GPU_B, 768, 768, 25}, {3, GPU_A, 1280, 640, 35}}},
  {"manager list wins", GPU_B "," GPU_A, GPU_C, {[3] = GPU_C},
   {{0, GPU_B, 512, 512, 20}, {1, GPU_A, 768, 768, 25}}},
  {"NVIDIA fallback", "", GPU_C "," GPU_B, {[1] = ""},
   {{0, GPU_C, 512, 512, 20}, {1, GPU_B, 768, 768, 25}}},
};

static int set_indexed(const char *prefix, unsigned slot, const char *value) {
  char name[64];
  snprintf(name, sizeof(name), "%s_%u", prefix, slot);
  return value ? setenv(name, value, 1) : unsetenv(name);
}

static int run_case(const struct test_case *test) {
  if (clearenv() || setenv("MANAGER_COMPATIBILITY_MODE", "0", 1) ||
      setenv("MANAGER_VISIBLE_DEVICES", test->manager_list, 1) ||
      setenv("NVIDIA_VISIBLE_DEVICES", test->nvidia_list, 1)) {
    perror("setting test environment");
    return 1;
  }
  for (unsigned i = 0; i < MAX_DEVICE_COUNT; i++) {
    char memory[32], core[32];
    snprintf(memory, sizeof(memory), "%um", 512 + 256 * i);
    snprintf(core, sizeof(core), "%u", 20 + 5 * i);
    if (set_indexed("MANAGER_VISIBLE_DEVICE", i, test->indexed[i]) ||
        set_indexed("CUDA_MEM_LIMIT", i, memory) ||
        set_indexed("CUDA_CORE_LIMIT", i, core) ||
        set_indexed("CUDA_MEM_RATIO", i, i == 3 ? "2.0" : "1.0")) {
      perror("setting indexed environment");
      return 1;
    }
  }

  resource_data_t *config = NULL;
  init_g_vgpu_config_by_env(&config);
  for (unsigned i = 0; i < MAX_DEVICE_COUNT; i++) {
    const struct expected_device *expected = NULL;
    for (unsigned j = 0; j < 2; j++) {
      if (test->devices[j].uuid && test->devices[j].slot == i) {
        expected = &test->devices[j];
      }
    }
    const device_t *device = &config->devices[i];
    if (!expected) {
      if (!device->activate) continue;
      fprintf(stderr, "%s: unexpected active slot %u (%s)\n", test->name, i, device->uuid);
      return 1;
    }
    if (!device->activate || strcmp(device->uuid, expected->uuid) != 0 ||
        !device->memory_limit || !device->core_limit || !device->hard_limit ||
        device->total_memory != expected->memory_mib * MIB ||
        device->real_memory != expected->real_mib * MIB ||
        device->memory_oversold != (expected->real_mib < expected->memory_mib) ||
        device->hard_core != expected->core) {
      fprintf(stderr, "%s: UUID or quota mismatch in slot %u (%s)\n", test->name, i, device->uuid);
      return 1;
    }
  }
  return 0;
}

int main(void) {
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    /* Configuration is process-local and normally initialized once. */
    pid_t child = fork();
    if (child == 0) _exit(run_case(&cases[i]));
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      fprintf(stderr, "FAIL: %s\n", cases[i].name);
      return 1;
    }
    printf("PASS: %s\n", cases[i].name);
  }
  return 0;
}
