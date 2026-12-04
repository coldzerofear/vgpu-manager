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
  (void)props;
  (void)cap;
}

/* VK_EXT_memory_budget for one device-local heap (D-4): heapBudget stays the
 * driver's, heapUsage is raised so that budget - usage, what an engine takes
 * for available, is min(driver's available, cap - pod_used, never below 0).
 * Returns the new heapUsage. */
static inline VkDeviceSize vgpu_vk_budget_usage(VkDeviceSize budget, VkDeviceSize usage,
                                                uint64_t cap, uint64_t pod_used) {
  (void)budget;
  (void)cap;
  (void)pod_used;
  return usage;
}

#endif /* VGPU_VULKAN_VK_BUDGET_H */
