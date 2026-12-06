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

/* The Vulkan layer's two switches (docs/vulkan_sm_limit_design.md 11): what
 * the layer limits follows vgpu.config's vulkan_memory_limit and
 * vulkan_core_limit, which come from the mounted file or, when there is none,
 * from VGPU_VULKAN_MEMORY_LIMIT / VGPU_VULKAN_CORE_LIMIT -- the same fallback
 * as VMEMORY_NODE_ENABLED. VGPU_VULKAN_DISABLE=1 beats both. */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "include/hook.h"
#include "include/session.h"
#include "include/vk_switch.h"

static int checks, failures;
#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    checks++;                                                                  \
    if (!(cond)) {                                                             \
      failures++;                                                              \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fprintf(stderr, "\n");                                                   \
    }                                                                          \
  } while (0)

#define ROOT "/tmp/.vgpu_vk_switch_test/sess-1"

/* both fields 0 is the layer as a pure forwarder; the fields are judged apart */
static void limits_from_fields(void) {
  vgpu_vk_limits_t l = vgpu_vk_limits(0, 0, NULL);
  CHECK(l.memory == 0 && l.core == 0, "both 0: memory %d core %d", l.memory, l.core);
  l = vgpu_vk_limits(1, 0, NULL);
  CHECK(l.memory == 1 && l.core == 0, "memory only: memory %d core %d", l.memory, l.core);
  l = vgpu_vk_limits(0, 1, NULL);
  CHECK(l.memory == 0 && l.core == 1, "core only: memory %d core %d", l.memory, l.core);
  l = vgpu_vk_limits(1, 1, NULL);
  CHECK(l.memory == 1 && l.core == 1, "both 1: memory %d core %d", l.memory, l.core);
}

/* VGPU_VULKAN_DISABLE=1 switches both off; any other value does not */
static void disable_wins(void) {
  vgpu_vk_limits_t l = vgpu_vk_limits(1, 1, "1");
  CHECK(l.memory == 0 && l.core == 0, "both 1 and disable: memory %d core %d", l.memory, l.core);
  l = vgpu_vk_limits(0, 0, "1");
  CHECK(l.memory == 0 && l.core == 0, "both 0 and disable: memory %d core %d", l.memory, l.core);
  l = vgpu_vk_limits(1, 1, "0");
  CHECK(l.memory == 1 && l.core == 1, "disable 0 does not disable: memory %d core %d", l.memory, l.core);
  l = vgpu_vk_limits(1, 1, "");
  CHECK(l.memory == 1 && l.core == 1, "empty disable: memory %d core %d", l.memory, l.core);
  l = vgpu_vk_limits(1, 1, "true");
  CHECK(l.memory == 1 && l.core == 1, "disable true is not 1: memory %d core %d", l.memory, l.core);
}

/* only 1 switches a limit on: a stray value in the field does not */
static void only_one_is_on(void) {
  vgpu_vk_limits_t l = vgpu_vk_limits(2, -1, NULL);
  CHECK(l.memory == 0 && l.core == 0, "stray values: memory %d core %d", l.memory, l.core);
}

/* a config from before the fields existed has 0 in them */
static void old_config_is_off(void) {
  resource_data_t c;
  memset(&c, 0, sizeof(c));
  vgpu_vk_limits_t l = vgpu_vk_limits(c.vulkan_memory_limit, c.vulkan_core_limit, NULL);
  CHECK(l.memory == 0 && l.core == 0, "zeroed config: memory %d core %d", l.memory, l.core);
}

/* the layout the Go writer pins: devices[] stays at 512 */
static void layout(void) {
  CHECK(offsetof(resource_data_t, vmem_node) == 424, "vmem_node@%zu", offsetof(resource_data_t, vmem_node));
  CHECK(offsetof(resource_data_t, vulkan_memory_limit) == 428, "vulkan_memory_limit@%zu",
        offsetof(resource_data_t, vulkan_memory_limit));
  CHECK(offsetof(resource_data_t, vulkan_core_limit) == 432, "vulkan_core_limit@%zu",
        offsetof(resource_data_t, vulkan_core_limit));
  CHECK(offsetof(resource_data_t, devices) == 512, "devices@%zu", offsetof(resource_data_t, devices));
}

/* No config file: vgpu_config_init is built from the environment, like
 * get_vmem_node_enabled() does for VMEMORY_NODE_ENABLED. */
static void from_environment(void) {
  int i = 7;
  unsetenv(VULKAN_MEMORY_LIMIT_ENV);
  unsetenv(VULKAN_CORE_LIMIT_ENV);
  CHECK(get_vulkan_memory_limit_enabled(&i) == -1 && i == 7, "unset memory variable: i=%d", i);
  CHECK(get_vulkan_core_limit_enabled(&i) == -1 && i == 7, "unset core variable: i=%d", i);

  static const struct {
    const char *value;
    int want;
  } cases[] = {{"1", 1}, {"true", 1}, {"TRUE", 1}, {"0", 0}, {"false", 0}, {"FALSE", 0}, {"", 0}, {"yes", 0}};
  for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
    setenv(VULKAN_MEMORY_LIMIT_ENV, cases[k].value, 1);
    setenv(VULKAN_CORE_LIMIT_ENV, cases[k].value, 1);
    int m = -5, c = -5;
    CHECK(get_vulkan_memory_limit_enabled(&m) == 0 && m == cases[k].want, "memory \"%s\": %d", cases[k].value, m);
    CHECK(get_vulkan_core_limit_enabled(&c) == 0 && c == cases[k].want, "core \"%s\": %d", cases[k].value, c);
  }

  /* the two variables are independent, and build the fields the way loader.c does */
  resource_data_t init;
  memset(&init, 0, sizeof(init));
  setenv(VULKAN_MEMORY_LIMIT_ENV, "TRUE", 1);
  setenv(VULKAN_CORE_LIMIT_ENV, "FALSE", 1);
  get_vulkan_memory_limit_enabled(&init.vulkan_memory_limit);
  get_vulkan_core_limit_enabled(&init.vulkan_core_limit);
  vgpu_vk_limits_t l = vgpu_vk_limits(init.vulkan_memory_limit, init.vulkan_core_limit, NULL);
  CHECK(l.memory == 1 && l.core == 0, "memory TRUE, core FALSE: memory %d core %d", l.memory, l.core);
  unsetenv(VULKAN_MEMORY_LIMIT_ENV);
  unsetenv(VULKAN_CORE_LIMIT_ENV);
}

/* A mounted config file: the fields written are the fields read back, and the
 * environment is not consulted for them. */
static void from_file(void) {
  setenv(SESSION_PATH_ENV, ROOT, 1);
  session_paths_reset();
  CHECK(session_make_dirs(ROOT) == 0, "session dirs");
  for (int pass = 0; pass < 4; pass++) {
    resource_data_t out;
    memset(&out, 0, sizeof(out));
    out.vulkan_memory_limit = pass & 1;
    out.vulkan_core_limit = (pass >> 1) & 1;
    /* the writer keeps a valid file a peer wrote: start from none */
    unlink(CONTROLLER_CONFIG_FILE_PATH);
    CHECK(write_file_to_config_path(&out) == 0, "write config");
    resource_data_t *in = NULL;
    CHECK(mmap_file_to_config_path(&in) == 0 && in != NULL, "map config");
    if (in == NULL) return;
    /* the environment says the opposite */
    setenv(VULKAN_MEMORY_LIMIT_ENV, out.vulkan_memory_limit ? "0" : "1", 1);
    setenv(VULKAN_CORE_LIMIT_ENV, out.vulkan_core_limit ? "0" : "1", 1);
    vgpu_vk_limits_t l = vgpu_vk_limits(in->vulkan_memory_limit, in->vulkan_core_limit, NULL);
    CHECK(l.memory == out.vulkan_memory_limit && l.core == out.vulkan_core_limit,
          "file memory %d core %d read back as memory %d core %d", out.vulkan_memory_limit,
          out.vulkan_core_limit, l.memory, l.core);
    unsetenv(VULKAN_MEMORY_LIMIT_ENV);
    unsetenv(VULKAN_CORE_LIMIT_ENV);
    /* the mapping keeps the read lock: let go before the next write */
    munmap(in, CONFIG_FILE_SIZE);
  }
}

int main(void) {
  limits_from_fields();
  disable_wins();
  only_one_is_on();
  old_config_is_off();
  layout();
  from_environment();
  from_file();
  fprintf(stderr, "test_vk_switch: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
