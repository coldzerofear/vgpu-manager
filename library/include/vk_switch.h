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

/* What the Vulkan layer limits in a container (docs/vulkan_sm_limit_design.md
 * 11). A pure function, free of getenv and of library state, so that the
 * no-GPU tests drive it directly. */
#ifndef VGPU_VK_SWITCH_H
#define VGPU_VK_SWITCH_H

#include <string.h>

typedef struct {
  int memory; /* Vulkan device memory counts against the limit */
  int core;   /* Vulkan submits are charged to the SM token bucket */
} vgpu_vk_limits_t;

/* cfg_memory and cfg_core are the vgpu.config fields vulkan_memory_limit and
 * vulkan_core_limit (from the file, or built from VGPU_VULKAN_MEMORY_LIMIT and
 * VGPU_VULKAN_CORE_LIMIT when no file is mounted); disable is the value of
 * VGPU_VULKAN_DISABLE, NULL when unset. The fields are judged independently
 * here, and so are the two gates in the plugins: neither depends on the other. */
static inline vgpu_vk_limits_t vgpu_vk_limits(int cfg_memory, int cfg_core, const char *disable) {
  vgpu_vk_limits_t l = {cfg_memory == 1, cfg_core == 1};
  if (disable != NULL && strcmp(disable, "1") == 0) {
    l.memory = 0;
    l.core = 0;
  }
  return l;
}

#endif /* VGPU_VK_SWITCH_H */
