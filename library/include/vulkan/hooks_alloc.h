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

/* vkAllocateMemory under the container's limit (design 6.5): device-memory
 * allocations on a managed device are checked against total_memory, the
 * container's NVML usage and its vmem, with the device lock held across the
 * driver call (D-5, Q-27). */
#ifndef VGPU_VULKAN_HOOKS_ALLOC_H
#define VGPU_VULKAN_HOOKS_ALLOC_H

#include "include/vulkan/dispatch.h"

VGPU_VK_HIDDEN VKAPI_ATTR VkResult VKAPI_CALL vgpu_vk_AllocateMemory(
    VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *allocator,
    VkDeviceMemory *memory);

/* An fd taken of tracked memory is watched (orphan.h); the result is the driver's. */
VGPU_VK_HIDDEN VKAPI_ATTR VkResult VKAPI_CALL vgpu_vk_GetMemoryFdKHR(VkDevice device,
                                                                    const VkMemoryGetFdInfoKHR *info,
                                                                    int *fd);

/* Freed: whatever fd was taken of it and is still open is an orphan now. */
VGPU_VK_HIDDEN VKAPI_ATTR void VKAPI_CALL vgpu_vk_FreeMemory(VkDevice device, VkDeviceMemory memory,
                                                            const VkAllocationCallbacks *allocator);

#endif /* VGPU_VULKAN_HOOKS_ALLOC_H */
