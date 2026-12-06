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

/* Must match the "name" in the layer manifest. */
#define VGPU_VK_LAYER_NAME "VK_LAYER_VGPU_MANAGER_vgpu"
#define VGPU_VK_LAYER_IMPLEMENTATION_VERSION 1
#define VGPU_VK_LAYER_DESCRIPTION "vgpu-manager Vulkan layer: per-pod GPU memory limit"

#endif /* VGPU_VULKAN_LAYER_H */
