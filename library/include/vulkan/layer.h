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

/* vgpu-manager Vulkan layer. Its only exported symbol is
 * vkNegotiateLoaderLayerInterfaceVersion, declared by <vulkan/vk_layer.h>;
 * the loader gets everything else through the pointers it hands back.
 *
 * Built with VK_NO_PROTOTYPES against third_party/vulkan-headers: the layer
 * links no Vulkan library and reaches the next layer only through the chain. */
#ifndef VGPU_VULKAN_LAYER_H
#define VGPU_VULKAN_LAYER_H

#include <vulkan/vulkan_core.h>

#include <vulkan/vk_layer.h>

#include "include/vulkan/dispatch.h"

/* Must match the "name" in the layer manifest. */
#define VGPU_VK_LAYER_NAME "VK_LAYER_VGPU_MANAGER_vgpu"
#define VGPU_VK_LAYER_IMPLEMENTATION_VERSION 1
#define VGPU_VK_LAYER_DESCRIPTION "vgpu-manager Vulkan layer: per-pod GPU memory limit"

/* VGPU_VULKAN_DISABLE=1 when the last instance was created: the layer only
 * forwards (design 6.6), however the loader came to load it. */
VGPU_VK_HIDDEN int vgpu_vk_disabled(void);

/* The layer's own entry points, for src/vulkan/icd_wrap.c, which runs the
 * layer over a driver opened without the loader. The create infos must carry
 * the link record the loader would have put in. */
VGPU_VK_HIDDEN VkResult vgpu_vk_layer_create_instance(const VkInstanceCreateInfo *info,
                                                      const VkAllocationCallbacks *allocator,
                                                      VkInstance *instance);
VGPU_VK_HIDDEN VkResult vgpu_vk_layer_create_device(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                                                    const VkAllocationCallbacks *allocator, VkDevice *device);
VGPU_VK_HIDDEN PFN_vkVoidFunction vgpu_vk_layer_get_instance_proc_addr(VkInstance instance, const char *name);

/* 1 when the layer made the instance. */
VGPU_VK_HIDDEN int vgpu_vk_layer_knows_instance(VkInstance instance);

/* The instance the layer registered for a physical device, or NULL. */
VGPU_VK_HIDDEN VkInstance vgpu_vk_layer_instance_of(VkPhysicalDevice physical);

/* 1 while, on this thread, the layer's vkCreateInstance / vkCreateDevice has
 * the next layer's create under way: whatever is created then is below a
 * layer already. */
VGPU_VK_HIDDEN int vgpu_vk_layer_creating_instance(void);
VGPU_VK_HIDDEN int vgpu_vk_layer_creating_device(void);

#endif /* VGPU_VULKAN_LAYER_H */
