/*
 * Copyright (c) 2026, vgpu-manager authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* The layer over a Vulkan driver an application opened itself, without the
 * loader (src/vulkan/icd_wrap.c). */
#ifndef VGPU_VULKAN_ICD_WRAP_H
#define VGPU_VULKAN_ICD_WRAP_H

#include <vulkan/vulkan_core.h>

#include <vulkan/vk_layer.h>

#include "include/vulkan/dispatch.h"

/* 1 for the driver entry points an application can start from:
 * vk_icdGetInstanceProcAddr, vk_icdGetPhysicalDeviceProcAddr, and the
 * vkGetInstanceProcAddr / vkCreateInstance a driver also exports. */
VGPU_VK_HIDDEN int vgpu_vk_icd_symbol(const char *symbol);

/* The entry point to hand out in place of the driver's symbol: the layer, with
 * the driver (icd_gipa, icd_gpdpa) as its next link. NULL for another symbol,
 * or when more drivers than there are slots have been wrapped. */
VGPU_VK_HIDDEN void *vgpu_vk_icd_wrap(const char *symbol, PFN_vkGetInstanceProcAddr icd_gipa,
                                      PFN_GetPhysicalDeviceProcAddr icd_gpdpa);

/* For the library's dlsym: real is what the lookup of symbol found, caller the
 * code that asked. The wrapped entry point when an application -- not the
 * loader -- looked up a driver's entry point and VGPU_VULKAN_ENABLE=1, else
 * NULL (keep real). real_dlsym is glibc's. */
VGPU_VK_HIDDEN void *vgpu_vk_icd_entry(const char *symbol, void *real, const void *caller,
                                       void *(*real_dlsym)(void *, const char *));

#endif /* VGPU_VULKAN_ICD_WRAP_H */
