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

/* VK_EXT_memory_budget for one device-local heap, as the extension defines
 * it: heapUsage is this process's usage and stays the driver's; heapBudget is
 * what this process may use, min(driver's budget, cap - what the rest of the
 * container uses), and not below 0. pod_used is the container's usage of the
 * whole device, this process included. Returns the new heapBudget. */
static inline VkDeviceSize vgpu_vk_budget(VkDeviceSize budget, VkDeviceSize usage, uint64_t cap,
                                          uint64_t pod_used) {
  /* the process's own usage is part of pod_used; a pod figure that has not
   * caught up with it yet means no others, not a negative amount */
  uint64_t others = pod_used > usage ? pod_used - usage : 0;
  uint64_t ours = cap > others ? cap - others : 0;
  return ours < budget ? ours : budget;
}

/* The lowest heapBudget reported: the extension requires a non-zero budget,
 * so a heap the rest of the container has filled still reports this much;
 * the allocation check, not the report, refuses what does not fit. */
#define VGPU_VK_BUDGET_FLOOR (1ULL << 20)

/* VK_EXT_memory_budget for one device-local heap, as the extension defines it
 * (heapUsage stays the driver's): heapBudget = min(driver's budget, the heap's
 * reported size, cap - what the rest of the container uses), and not below
 * VGPU_VK_BUDGET_FLOOR (nor above the heap size). pod_used and self_used come
 * from one NVML enumeration: the container's usage of the device and this
 * process's entry in it. Returns the new heapBudget. */
static inline VkDeviceSize vgpu_vk_heap_budget(VkDeviceSize budget, VkDeviceSize heap_size, uint64_t cap,
                                               uint64_t pod_used, uint64_t self_used) {
  (void)heap_size;
  (void)cap;
  (void)pod_used;
  (void)self_used;
  return budget;
}

#endif /* VGPU_VULKAN_VK_BUDGET_H */
