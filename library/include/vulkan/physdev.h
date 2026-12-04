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

/* Which vGPU slot a Vulkan physical device is.
 *
 * Resolved for every device of an instance once the driver has created it, and
 * on demand for one not seen then. Anything but UNRESOLVED is cached for the
 * life of the instance. */
#ifndef VGPU_VULKAN_PHYSDEV_H
#define VGPU_VULKAN_PHYSDEV_H

#include <stddef.h>
#include <stdint.h>

#include "include/vulkan/dispatch.h"

/* Not this Pod's: another vendor, or a UUID no activated slot has. */
#define VGPU_VK_UNMANAGED (-1)
/* An NVIDIA device whose UUID could not be read: retried on every lookup. */
#define VGPU_VK_UNRESOLVED (-2)

/* Resolves every physical device of a freshly created instance. */
VGPU_VK_HIDDEN void vgpu_vk_physdev_scan(const vgpu_vk_instance_t *instance);

/* The host device index (>= 0), VGPU_VK_UNMANAGED or VGPU_VK_UNRESOLVED. */
VGPU_VK_HIDDEN int vgpu_vk_physdev_host_index(VkPhysicalDevice physical);

/* Drops everything cached for an instance, before its registration goes. */
VGPU_VK_HIDDEN void vgpu_vk_physdev_forget(uint64_t instance_id);

/* Number of cached devices, for the tests. */
VGPU_VK_HIDDEN size_t vgpu_vk_physdev_cached(void);

#endif /* VGPU_VULKAN_PHYSDEV_H */
