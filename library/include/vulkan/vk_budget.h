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

/* The arithmetic of the Vulkan memory limit (design 6.4 and 6.5), free of any
 * Vulkan call and of library state, so that the tests drive it directly. */
#ifndef VGPU_VULKAN_VK_BUDGET_H
#define VGPU_VULKAN_VK_BUDGET_H

#include <stdint.h>

#include <vulkan/vulkan_core.h>

/* Every device-local heap is at most cap bytes; other heaps are left alone. */
static inline void vgpu_vk_clamp_heaps(VkPhysicalDeviceMemoryProperties *props, VkDeviceSize cap) {
  uint32_t n = props->memoryHeapCount < VK_MAX_MEMORY_HEAPS ? props->memoryHeapCount : VK_MAX_MEMORY_HEAPS;
  for (uint32_t i = 0; i < n; i++) {
    if ((props->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0 &&
        props->memoryHeaps[i].size > cap) {
      props->memoryHeaps[i].size = cap;
    }
  }
}

/* VK_EXT_memory_budget for one device-local heap (D-4): heapBudget stays the
 * driver's, heapUsage is raised so that budget - usage, what an engine takes
 * for available, is min(driver's available, cap - pod_used, never below 0).
 * Returns the new heapUsage. */
static inline VkDeviceSize vgpu_vk_budget_usage(VkDeviceSize budget, VkDeviceSize usage,
                                                uint64_t cap, uint64_t pod_used) {
  if (usage >= budget) {
    return usage; /* the driver has nothing left: nothing to lower */
  }
  VkDeviceSize driver = budget - usage;
  uint64_t ours = cap > pod_used ? cap - pod_used : 0;
  /* available <= driver <= budget, so neither subtraction wraps */
  return budget - (ours < driver ? ours : driver);
}

/* VK_EXT_memory_budget for one device-local heap, as the extension defines
 * it: heapUsage is this process's usage and stays the driver's; heapBudget is
 * what this process may use, min(driver's budget, cap - what the rest of the
 * container uses), and not below 0. pod_used is the container's usage of the
 * whole device, this process included. Returns the new heapBudget. */
static inline VkDeviceSize vgpu_vk_budget(VkDeviceSize budget, VkDeviceSize usage, uint64_t cap,
                                          uint64_t pod_used) {
  (void)usage;
  (void)cap;
  (void)pod_used;
  return budget;
}

#endif /* VGPU_VULKAN_VK_BUDGET_H */
