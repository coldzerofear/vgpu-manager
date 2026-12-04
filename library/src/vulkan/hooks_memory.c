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
#include "include/hook.h" /* get_device_snapshot, get_used_gpu_memory_by_host_index, LOGGER */
#include "include/vulkan/hooks_memory.h"
#include "include/vulkan/physdev.h"
#include "include/vulkan/vk_budget.h"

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
    return;
  }
  owner.next_memory_properties(physical, properties);
}

VKAPI_ATTR void VKAPI_CALL vgpu_vk_GetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties2 *properties) {
  vgpu_vk_instance_t owner;
  if (!owner_of(physical, &owner) || owner.next_memory_properties2 == NULL) {
    LOGGER(ERROR, "vkGetPhysicalDeviceMemoryProperties2: unknown physical device %p", (void *)physical);
    return;
  }
  owner.next_memory_properties2(physical, properties);
}
