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

/* Device memory allocation under the container's limit (design 6.5). */
#include "include/hook.h" /* lock_gpu_device, get_used_gpu_memory_by_host_index, LOGGER */
#include "include/metrics.h"
#include "include/vulkan/hooks_alloc.h"
#include "include/vulkan/hooks_memory.h"
#include "include/vulkan/layer.h"
#include "include/vulkan/physdev.h"
#include "include/vulkan/vk_budget.h"

VKAPI_ATTR VkResult VKAPI_CALL vgpu_vk_AllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
                                                      const VkAllocationCallbacks *allocator,
                                                      VkDeviceMemory *memory) {
  vgpu_vk_device_t d;
  if (!vgpu_vk_device_find(device, &d) || d.next_allocate == NULL) {
    LOGGER(ERROR, "vkAllocateMemory: unknown device %p", (void *)device);
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  return d.next_allocate(device, info, allocator, memory);
}
