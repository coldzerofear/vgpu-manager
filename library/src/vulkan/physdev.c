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

/* Physical device -> vGPU slot (design 6.3). The cache shares the registry
 * mutex, which is reset in a forked child. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "include/hook.h" /* get_host_device_index_by_uuid, LOGGER */
#include "include/vulkan/physdev.h"

/* loader.c: matches activated slots only, leaves *host_index alone otherwise */
extern void get_host_device_index_by_uuid(char *uuid, int *host_index);

#define NVIDIA_VENDOR_ID 0x10DE

typedef struct cached {
  uint64_t instance_id;
  VkPhysicalDevice physical;
  int host_index; /* >= 0 or VGPU_VK_UNMANAGED */
  struct cached *next;
} cached_t;

static cached_t *g_cache;
static int g_unresolved_logged;

static void format_uuid(const uint8_t *u, char *out, size_t size) {
  snprintf(out, size, "GPU-%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13],
           u[14], u[15]);
}

static int resolve(const vgpu_vk_instance_t *instance, VkPhysicalDevice physical) {
  if (instance->next_properties == NULL) {
    return VGPU_VK_UNRESOLVED;
  }
  /* the vendor first, with the 1.0 query: some drivers crash on Properties2
   * when the instance never enabled it */
  VkPhysicalDeviceProperties properties;
  instance->next_properties(physical, &properties);
  if (properties.vendorID != NVIDIA_VENDOR_ID) {
    return VGPU_VK_UNMANAGED;
  }
  VkPhysicalDeviceIDProperties id;
  /* zeroed: without the extensions the driver leaves the UUID unwritten */
  memset(&id, 0, sizeof(id));
  id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
  if (instance->next_properties2 != NULL) {
    VkPhysicalDeviceProperties2 properties2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
    instance->next_properties2(physical, &properties2);
  }
  static const uint8_t zero[VK_UUID_SIZE];
  if (memcmp(id.deviceUUID, zero, VK_UUID_SIZE) == 0) {
    if (!__atomic_exchange_n(&g_unresolved_logged, 1, __ATOMIC_RELAXED)) {
      LOGGER(ERROR, "vulkan: no UUID for NVIDIA device \"%s\" (instance api %u.%u), "
                    "its vGPU limit cannot be determined",
             properties.deviceName, VK_API_VERSION_MAJOR(instance->api_version),
             VK_API_VERSION_MINOR(instance->api_version));
    }
    return VGPU_VK_UNRESOLVED;
  }
  char uuid[UUID_BUFFER_SIZE];
  format_uuid(id.deviceUUID, uuid, sizeof(uuid));
  int host_index = -1;
  get_host_device_index_by_uuid(uuid, &host_index);
  if (host_index < 0) {
    LOGGER(VERBOSE, "vulkan physical device %s is not this container's", uuid);
    return VGPU_VK_UNMANAGED;
  }
  LOGGER(VERBOSE, "vulkan physical device %s => host device %d", uuid, host_index);
  return host_index;
}

static int cache_find(uint64_t instance_id, VkPhysicalDevice physical, int *host_index) {
  int found = 0;
  vgpu_vk_dispatch_lock();
  for (const cached_t *c = g_cache; c != NULL; c = c->next) {
    if (c->instance_id == instance_id && c->physical == physical) {
      *host_index = c->host_index;
      found = 1;
      break;
    }
  }
  vgpu_vk_dispatch_unlock();
  return found;
}

static void cache_add(uint64_t instance_id, VkPhysicalDevice physical, int host_index) {
  cached_t *node = malloc(sizeof(*node));
  if (node == NULL) {
    return; /* resolved again next time */
  }
  *node = (cached_t){instance_id, physical, host_index, NULL};
  vgpu_vk_dispatch_lock();
  node->next = g_cache;
  __atomic_store_n(&g_cache, node, __ATOMIC_RELEASE);
  vgpu_vk_dispatch_unlock();
}

static int resolve_cached(const vgpu_vk_instance_t *instance, VkPhysicalDevice physical) {
  int host_index;
  if (cache_find(instance->id, physical, &host_index)) {
    return host_index;
  }
  host_index = resolve(instance, physical);
  if (host_index != VGPU_VK_UNRESOLVED) {
    cache_add(instance->id, physical, host_index);
  }
  return host_index;
}

void vgpu_vk_physdev_scan(const vgpu_vk_instance_t *instance) {
  if (instance->next_enumerate_physical_devices == NULL) {
    return;
  }
  uint32_t count = 0;
  if (instance->next_enumerate_physical_devices(instance->instance, &count, NULL) != VK_SUCCESS ||
      count == 0) {
    return;
  }
  VkPhysicalDevice *devices = malloc(count * sizeof(*devices));
  if (devices == NULL) {
    return;
  }
  VkResult r = instance->next_enumerate_physical_devices(instance->instance, &count, devices);
  if (r == VK_SUCCESS || r == VK_INCOMPLETE) {
    for (uint32_t i = 0; i < count; i++) {
      (void)resolve_cached(instance, devices[i]);
    }
  }
  free(devices);
}

int vgpu_vk_physdev_host_index(VkPhysicalDevice physical) {
  vgpu_vk_instance_t owner;
  if (physical == VK_NULL_HANDLE ||
      !vgpu_vk_instance_find_by_key(vgpu_vk_dispatch_key(physical), &owner)) {
    return VGPU_VK_UNRESOLVED;
  }
  return resolve_cached(&owner, physical);
}

void vgpu_vk_physdev_forget(uint64_t instance_id) {
  cached_t *gone = NULL;
  vgpu_vk_dispatch_lock();
  for (cached_t **p = &g_cache; *p != NULL;) {
    cached_t *c = *p;
    if (c->instance_id == instance_id) {
      __atomic_store_n(p, c->next, __ATOMIC_RELEASE);
      c->next = gone;
      gone = c;
    } else {
      p = &c->next;
    }
  }
  vgpu_vk_dispatch_unlock();
  while (gone != NULL) {
    cached_t *next = gone->next;
    free(gone);
    gone = next;
  }
}

size_t vgpu_vk_physdev_cached(void) {
  size_t n = 0;
  vgpu_vk_dispatch_lock();
  for (const cached_t *c = g_cache; c != NULL; c = c->next) {
    n++;
  }
  vgpu_vk_dispatch_unlock();
  return n;
}
