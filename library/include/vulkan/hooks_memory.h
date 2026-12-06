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

/* vkGetPhysicalDeviceMemoryProperties and _2 / _2KHR (design 6.4): the driver's
 * answer, with the device-local heaps cut to the container's limit and
 * VK_EXT_memory_budget reporting what is left of it. A report: no lock is
 * taken, and when the container's usage cannot be read the driver's budget
 * figures go out unchanged. */
#ifndef VGPU_VULKAN_HOOKS_MEMORY_H
#define VGPU_VULKAN_HOOKS_MEMORY_H

#include "include/vulkan/dispatch.h"

VGPU_VK_HIDDEN VKAPI_ATTR void VKAPI_CALL vgpu_vk_GetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties *properties);

/* The container's cap on a host device in bytes, 0 when none applies: not the
 * container's device, not resolved, or no memory limit. Shared with the
 * allocation path. */
VGPU_VK_HIDDEN uint64_t vgpu_vk_memory_cap(int host_index);

/* Both vkGetPhysicalDeviceMemoryProperties2 and its KHR alias. */
VGPU_VK_HIDDEN VKAPI_ATTR void VKAPI_CALL vgpu_vk_GetPhysicalDeviceMemoryProperties2(
    VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties2 *properties);

#endif /* VGPU_VULKAN_HOOKS_MEMORY_H */
