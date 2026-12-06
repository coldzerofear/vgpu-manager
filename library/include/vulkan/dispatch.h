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

/* Registry of the next-layer entry points of every instance and device that
 * went through this layer.
 *
 * Lookups copy the entry out under the lock, so a caller never holds a pointer
 * into the list while another thread destroys an object. Each entry gets an
 * id at registration and is removed by that id: the layer forwards a destroy
 * before it removes the entry, and in between the driver is free to hand the
 * same handle value to a new object. */
#ifndef VGPU_VULKAN_DISPATCH_H
#define VGPU_VULKAN_DISPATCH_H

#include <stdint.h>

#include <vulkan/vulkan_core.h>

#define VGPU_VK_HIDDEN __attribute__((visibility("hidden")))

typedef struct {
  uint64_t id; /* assigned by vgpu_vk_instance_add */
  VkInstance instance;
  /* The loader's dispatch table pointer, the first word of the instance and of
   * every physical device that belongs to it. */
  const void *key;
  PFN_vkGetInstanceProcAddr next_gipa;
  PFN_vkDestroyInstance next_destroy;
  PFN_vkEnumerateDeviceExtensionProperties next_enumerate_device_extensions;
  PFN_vkEnumerateDeviceLayerProperties next_enumerate_device_layers;
  uint32_t api_version; /* the application's, 1.0 when it gave none */
  PFN_vkEnumeratePhysicalDevices next_enumerate_physical_devices;
  PFN_vkGetPhysicalDeviceProperties next_properties;
  /* vkGetPhysicalDeviceProperties2 or its KHR alias, whichever is valid */
  PFN_vkGetPhysicalDeviceProperties2 next_properties2;
  PFN_vkGetPhysicalDeviceMemoryProperties next_memory_properties;
  /* vkGetPhysicalDeviceMemoryProperties2 or its KHR alias, whichever is valid */
  PFN_vkGetPhysicalDeviceMemoryProperties2 next_memory_properties2;
} vgpu_vk_instance_t;

/* A device group has at most this many members (VK_MAX_DEVICE_GROUP_SIZE). */
#define VGPU_VK_MAX_MEMBERS 32

typedef struct {
  uint64_t id; /* assigned by vgpu_vk_device_add */
  VkDevice device;
  PFN_vkGetDeviceProcAddr next_gdpa;
  PFN_vkDestroyDevice next_destroy;
  PFN_vkAllocateMemory next_allocate;
  PFN_vkFreeMemory next_free;
  PFN_vkGetMemoryFdKHR next_get_memory_fd; /* NULL without VK_KHR_external_memory_fd */
  /* the physical devices an allocation lands on: the creator, or every
   * member of the device group it was created over */
  uint32_t member_count;
  VkPhysicalDevice members[VGPU_VK_MAX_MEMBERS];
  /* bit i: memory type i draws from a device-local heap */
  uint32_t vram_types;
  /* The loader's dispatch table pointer, shared by the device and its queues:
   * how a submit finds its device. */
  const void *key;
  PFN_vkQueueSubmit next_submit;
  /* vkQueueSubmit2 or its KHR alias, whichever the next layer has; NULL for neither */
  PFN_vkQueueSubmit2 next_submit2;
  /* The host device its submits are charged to the SM limiter for, or -1:
   * not limited, and the application gets the next layer's submit functions. */
  int sm_host;
} vgpu_vk_device_t;

/* The first word of a dispatchable handle. */
static inline const void *vgpu_vk_dispatch_key(const void *handle) {
  return *(const void *const *)handle;
}

/* The registry mutex. The first call also arranges for it to be reset in a
 * forked child: lupine-server forks per connection, and a child that inherits
 * the mutex locked by a thread it does not have would never get it back. */
VGPU_VK_HIDDEN void vgpu_vk_dispatch_lock(void);
VGPU_VK_HIDDEN void vgpu_vk_dispatch_unlock(void);

/* add returns 0 on success, -1 when out of memory. */
VGPU_VK_HIDDEN int vgpu_vk_instance_add(const vgpu_vk_instance_t *entry);
VGPU_VK_HIDDEN int vgpu_vk_device_add(const vgpu_vk_device_t *entry);

/* find returns 1 and fills *out when there is an entry, 0 otherwise. The most
 * recent registration wins. */
VGPU_VK_HIDDEN int vgpu_vk_instance_find(VkInstance instance, vgpu_vk_instance_t *out);
VGPU_VK_HIDDEN int vgpu_vk_instance_find_by_key(const void *key, vgpu_vk_instance_t *out);
VGPU_VK_HIDDEN int vgpu_vk_device_find(VkDevice device, vgpu_vk_device_t *out);
/* By the dispatch key of the device or of one of its queues. */
VGPU_VK_HIDDEN int vgpu_vk_device_find_by_key(const void *key, vgpu_vk_device_t *out);

VGPU_VK_HIDDEN void vgpu_vk_instance_remove(uint64_t id);
VGPU_VK_HIDDEN void vgpu_vk_device_remove(uint64_t id);

#endif /* VGPU_VULKAN_DISPATCH_H */
