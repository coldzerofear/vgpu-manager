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

/* Memory properties and budget as the container sees them (design 6.4). */
#include <string.h>

#include "include/hook.h" /* get_device_snapshot, get_used_gpu_memory_by_host_index, LOGGER */
#include "include/vulkan/hooks_memory.h"
#include "include/vulkan/layer.h"
#include "include/vulkan/physdev.h"
#include "include/vulkan/vk_budget.h"

/* The container's cap on a device in bytes, 0 when none applies: a device
 * that is not the container's, one not resolved yet (allocation refuses those,
 * a report does not), or no memory limit. The total, oversold or not (Q-27):
 * Vulkan memory cannot fall back to UVA, and is held as CUDA's calls that
 * cannot are -- to total_memory, the physical card's own limit left to the
 * driver. Without oversold total and real are equal. */
uint64_t vgpu_vk_memory_cap(int host_index) {
  if (host_index < 0) {
    return 0;
  }
  device_t d = get_device_snapshot(host_index);
  return d.memory_limit ? d.total_memory : 0;
}

static VkPhysicalDeviceMemoryBudgetPropertiesEXT *budget_of(VkPhysicalDeviceMemoryProperties2 *p) {
  for (VkBaseOutStructure *s = (VkBaseOutStructure *)p->pNext; s != NULL; s = s->pNext) {
    if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) {
      return (VkPhysicalDeviceMemoryBudgetPropertiesEXT *)s;
    }
  }
  return NULL;
}

/* The next layer's functions of the instance the device belongs to. */
static int owner_of(VkPhysicalDevice physical, vgpu_vk_instance_t *owner) {
  return physical != VK_NULL_HANDLE &&
         vgpu_vk_instance_find_by_key(vgpu_vk_dispatch_key(physical), owner);
}

VKAPI_ATTR void VKAPI_CALL vgpu_vk_GetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties *properties) {
  vgpu_vk_instance_t owner;
  if (!owner_of(physical, &owner) || owner.next_memory_properties == NULL) {
    LOGGER(ERROR, "vkGetPhysicalDeviceMemoryProperties: unknown physical device %p", (void *)physical);
    /* Nothing to forward to: report no memory types and no heaps rather than
     * leave the caller's structure uninitialised. */
    if (properties != NULL) {
      memset(properties, 0, sizeof(*properties));
    }
    return;
  }
  owner.next_memory_properties(physical, properties);
  if (properties == NULL || !vgpu_vk_memory_limited()) {
    return;
  }
  uint64_t cap = vgpu_vk_memory_cap(vgpu_vk_physdev_host_index(physical));
  if (cap != 0) {
    vgpu_vk_clamp_heaps(properties, cap);
  }
}

VKAPI_ATTR void VKAPI_CALL vgpu_vk_GetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties2 *properties) {
  vgpu_vk_instance_t owner;
  if (!owner_of(physical, &owner) || owner.next_memory_properties2 == NULL) {
    LOGGER(ERROR, "vkGetPhysicalDeviceMemoryProperties2: unknown physical device %p", (void *)physical);
    /* Nothing to forward to: report no memory types and no heaps. sType and
     * pNext (ours and the budget structure's) belong to the caller and stay. */
    if (properties != NULL) {
      memset(&properties->memoryProperties, 0, sizeof(properties->memoryProperties));
      VkPhysicalDeviceMemoryBudgetPropertiesEXT *budget = budget_of(properties);
      if (budget != NULL) {
        memset(budget->heapBudget, 0, sizeof(budget->heapBudget));
        memset(budget->heapUsage, 0, sizeof(budget->heapUsage));
      }
    }
    return;
  }
  owner.next_memory_properties2(physical, properties);
  if (properties == NULL || !vgpu_vk_memory_limited()) {
    return;
  }
  int host_index = vgpu_vk_physdev_host_index(physical);
  uint64_t cap = vgpu_vk_memory_cap(host_index);
  if (cap == 0) {
    return;
  }
  VkPhysicalDeviceMemoryProperties *heaps = &properties->memoryProperties;
  vgpu_vk_clamp_heaps(heaps, cap);
  VkPhysicalDeviceMemoryBudgetPropertiesEXT *budget = budget_of(properties);
  if (budget == NULL) {
    return;
  }
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  size_t pod_used = 0, self_used = 0;
  int complete = lock_gpu_budget(&lock, host_index) &&
                 sample_gpu_budget_usage(host_index, NULL, &pod_used, &self_used);
  unlock_gpu_device(&lock);
  if (!complete) {
    /* The extension requires a nonzero heapBudget for supported heaps. */
    pod_used = cap;
    self_used = 0;
  }
  uint32_t n = heaps->memoryHeapCount < VK_MAX_MEMORY_HEAPS ? heaps->memoryHeapCount : VK_MAX_MEMORY_HEAPS;
  for (uint32_t i = 0; i < n; i++) {
    if ((heaps->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0) {
      continue;
    }
    VkDeviceSize ours = vgpu_vk_heap_budget(budget->heapBudget[i], heaps->memoryHeaps[i].size,
                                          cap, pod_used, self_used);
    LOGGER(DETAIL, "memory budget of host device %d heap %u: budget %llu -> %llu (usage %llu, cap %llu, used %zu, own %zu)",
           host_index, i, (unsigned long long)budget->heapBudget[i], (unsigned long long)ours,
           (unsigned long long)budget->heapUsage[i], (unsigned long long)cap, pod_used, self_used);
    budget->heapBudget[i] = ours;
  }
}
