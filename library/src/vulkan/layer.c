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

/* Layer plumbing: loader negotiation, the create chains and the GetProcAddr
 * routing. Nothing is modified yet; every call goes to the next layer.
 *
 * Only vkNegotiateLoaderLayerInterfaceVersion is exported. In particular not
 * vkGetInstanceProcAddr / vkGetDeviceProcAddr: this library is also preloaded
 * into CUDA processes, and the dynamic linker would bind those two names to the
 * layer instead of the loader in any of them that uses Vulkan. */
#include <string.h>

#include "include/hook.h" /* LOGGER */
#include "include/vulkan/dispatch.h"
#include "include/vulkan/layer.h"

/* The next-layer GetProcAddr of the create call this thread is inside of, so a
 * callback from below resolves in the chain being built, not in another
 * instance's. */
static __thread PFN_vkGetInstanceProcAddr t_pending_gipa;
static __thread PFN_vkGetDeviceProcAddr t_pending_gdpa;

/* Those of the first successful create, written once: the answer for a handle
 * the layer does not know (wrapped by a layer above, or probed outside any
 * create). Returning NULL instead crashes callers that fill a dispatch table
 * with the result. */
static PFN_vkGetInstanceProcAddr g_first_gipa;
static PFN_vkGetDeviceProcAddr g_first_gdpa;

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetInstanceProcAddr(VkInstance instance,
                                                                          const char *name);
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetDeviceProcAddr(VkDevice device,
                                                                        const char *name);

static PFN_vkGetInstanceProcAddr fallback_gipa(void) {
  return t_pending_gipa != NULL ? t_pending_gipa : __atomic_load_n(&g_first_gipa, __ATOMIC_ACQUIRE);
}

static PFN_vkGetDeviceProcAddr fallback_gdpa(void) {
  return t_pending_gdpa != NULL ? t_pending_gdpa : __atomic_load_n(&g_first_gdpa, __ATOMIC_ACQUIRE);
}

/* The loader's link record in a create info's pNext chain. Other loader records
 * share its sType, so `function` selects. */
static VkLayerInstanceCreateInfo *instance_link(const VkInstanceCreateInfo *info) {
  for (const VkBaseInStructure *p = info->pNext; p != NULL; p = p->pNext) {
    if (p->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO) {
      continue;
    }
    VkLayerInstanceCreateInfo *link = (VkLayerInstanceCreateInfo *)p;
    if (link->function == VK_LAYER_LINK_INFO) {
      return link;
    }
  }
  return NULL;
}

static VkLayerDeviceCreateInfo *device_link(const VkDeviceCreateInfo *info) {
  for (const VkBaseInStructure *p = info->pNext; p != NULL; p = p->pNext) {
    if (p->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO) {
      continue;
    }
    VkLayerDeviceCreateInfo *link = (VkLayerDeviceCreateInfo *)p;
    if (link->function == VK_LAYER_LINK_INFO) {
      return link;
    }
  }
  return NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateInstance(const VkInstanceCreateInfo *info,
                                                           const VkAllocationCallbacks *allocator,
                                                           VkInstance *instance) {
  VkLayerInstanceCreateInfo *link = instance_link(info);
  if (link == NULL || link->u.pLayerInfo == NULL ||
      link->u.pLayerInfo->pfnNextGetInstanceProcAddr == NULL) {
    LOGGER(ERROR, "vkCreateInstance: no layer link in the create info");
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  PFN_vkCreateInstance next_create =
      (PFN_vkCreateInstance)next_gipa(VK_NULL_HANDLE, "vkCreateInstance");
  if (next_create == NULL) {
    LOGGER(ERROR, "vkCreateInstance: the next layer has no vkCreateInstance");
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  /* The next layer reads its own link from the same record. */
  link->u.pLayerInfo = link->u.pLayerInfo->pNext;

  PFN_vkGetInstanceProcAddr outer = t_pending_gipa;
  t_pending_gipa = next_gipa;
  VkResult result = next_create(info, allocator, instance);
  t_pending_gipa = outer;
  if (result != VK_SUCCESS) {
    return result;
  }

  vgpu_vk_instance_t entry = {
      .instance = *instance,
      .key = vgpu_vk_dispatch_key(*instance),
      .next_gipa = next_gipa,
      .next_destroy = (PFN_vkDestroyInstance)next_gipa(*instance, "vkDestroyInstance"),
      .next_enumerate_device_extensions = (PFN_vkEnumerateDeviceExtensionProperties)next_gipa(
          *instance, "vkEnumerateDeviceExtensionProperties"),
      .next_enumerate_device_layers = (PFN_vkEnumerateDeviceLayerProperties)next_gipa(
          *instance, "vkEnumerateDeviceLayerProperties"),
  };
  if (vgpu_vk_instance_add(&entry) != 0) {
    /* Unregistered, nothing could be forwarded for it: fail the create. */
    LOGGER(ERROR, "vkCreateInstance: out of memory registering the instance");
    if (entry.next_destroy != NULL) {
      entry.next_destroy(*instance, allocator);
    }
    *instance = VK_NULL_HANDLE;
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  PFN_vkGetInstanceProcAddr unset = NULL;
  __atomic_compare_exchange_n(&g_first_gipa, &unset, next_gipa, 0, __ATOMIC_ACQ_REL,
                              __ATOMIC_ACQUIRE);
  LOGGER(VERBOSE, "vulkan layer: instance %p created", (void *)*instance);
  return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyInstance(VkInstance instance,
                                                        const VkAllocationCallbacks *allocator) {
  vgpu_vk_instance_t entry;
  if (instance == VK_NULL_HANDLE || !vgpu_vk_instance_find(instance, &entry)) {
    return;
  }
  if (entry.next_destroy != NULL) {
    entry.next_destroy(instance, allocator);
  }
  /* By id: the handle value may already belong to a new instance. */
  vgpu_vk_instance_remove(entry.id);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateDevice(VkPhysicalDevice physical,
                                                         const VkDeviceCreateInfo *info,
                                                         const VkAllocationCallbacks *allocator,
                                                         VkDevice *device) {
  VkLayerDeviceCreateInfo *link = device_link(info);
  if (link == NULL || link->u.pLayerInfo == NULL ||
      link->u.pLayerInfo->pfnNextGetInstanceProcAddr == NULL ||
      link->u.pLayerInfo->pfnNextGetDeviceProcAddr == NULL) {
    LOGGER(ERROR, "vkCreateDevice: no layer link in the create info");
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  PFN_vkGetDeviceProcAddr next_gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;

  vgpu_vk_instance_t owner;
  VkInstance instance = VK_NULL_HANDLE;
  if (physical != VK_NULL_HANDLE &&
      vgpu_vk_instance_find_by_key(vgpu_vk_dispatch_key(physical), &owner)) {
    instance = owner.instance;
  }
  PFN_vkCreateDevice next_create = (PFN_vkCreateDevice)next_gipa(instance, "vkCreateDevice");
  if (next_create == NULL) {
    LOGGER(ERROR, "vkCreateDevice: the next layer has no vkCreateDevice");
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  link->u.pLayerInfo = link->u.pLayerInfo->pNext;

  PFN_vkGetDeviceProcAddr outer = t_pending_gdpa;
  t_pending_gdpa = next_gdpa;
  VkResult result = next_create(physical, info, allocator, device);
  t_pending_gdpa = outer;
  if (result != VK_SUCCESS) {
    return result;
  }

  vgpu_vk_device_t entry = {
      .device = *device,
      .next_gdpa = next_gdpa,
      .next_destroy = (PFN_vkDestroyDevice)next_gdpa(*device, "vkDestroyDevice"),
  };
  if (vgpu_vk_device_add(&entry) != 0) {
    LOGGER(ERROR, "vkCreateDevice: out of memory registering the device");
    if (entry.next_destroy != NULL) {
      entry.next_destroy(*device, allocator);
    }
    *device = VK_NULL_HANDLE;
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  PFN_vkGetDeviceProcAddr unset = NULL;
  __atomic_compare_exchange_n(&g_first_gdpa, &unset, next_gdpa, 0, __ATOMIC_ACQ_REL,
                              __ATOMIC_ACQUIRE);
  LOGGER(VERBOSE, "vulkan layer: device %p created", (void *)*device);
  return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyDevice(VkDevice device,
                                                      const VkAllocationCallbacks *allocator) {
  vgpu_vk_device_t entry;
  if (device == VK_NULL_HANDLE || !vgpu_vk_device_find(device, &entry)) {
    return;
  }
  if (entry.next_destroy != NULL) {
    entry.next_destroy(device, allocator);
  }
  vgpu_vk_device_remove(entry.id);
}

static int is_own_layer(const char *layer_name) {
  return layer_name != NULL && strcmp(layer_name, VGPU_VK_LAYER_NAME) == 0;
}

/* Only about this layer. LAYER_NOT_PRESENT for anything else sends the loader
 * on to the driver; SUCCESS with zero would hide the driver's extensions. */
static VKAPI_ATTR VkResult VKAPI_CALL layer_EnumerateInstanceExtensionProperties(
    const char *layer_name, uint32_t *count, VkExtensionProperties *properties) {
  (void)properties;
  if (!is_own_layer(layer_name)) {
    return VK_ERROR_LAYER_NOT_PRESENT;
  }
  *count = 0;
  return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL
layer_EnumerateInstanceLayerProperties(uint32_t *count, VkLayerProperties *properties) {
  if (properties == NULL) {
    *count = 1;
    return VK_SUCCESS;
  }
  if (*count < 1) {
    return VK_INCOMPLETE;
  }
  memset(properties, 0, sizeof(*properties));
  strncpy(properties->layerName, VGPU_VK_LAYER_NAME, sizeof(properties->layerName) - 1);
  strncpy(properties->description, VGPU_VK_LAYER_DESCRIPTION, sizeof(properties->description) - 1);
  properties->specVersion = VK_HEADER_VERSION_COMPLETE;
  properties->implementationVersion = VGPU_VK_LAYER_IMPLEMENTATION_VERSION;
  *count = 1;
  return VK_SUCCESS;
}

/* The next-layer enumerators of the instance a physical device belongs to,
 * copied out so that destroying another instance cannot pull them away. */
static int owner_of(VkPhysicalDevice physical, vgpu_vk_instance_t *owner) {
  return physical != VK_NULL_HANDLE &&
         vgpu_vk_instance_find_by_key(vgpu_vk_dispatch_key(physical), owner);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice physical, const char *layer_name, uint32_t *count,
    VkExtensionProperties *properties) {
  if (is_own_layer(layer_name)) {
    *count = 0;
    return VK_SUCCESS;
  }
  /* Everything else has to reach the driver, which checks vkCreateDevice's
   * extensions against what it reports here. */
  vgpu_vk_instance_t owner;
  if (!owner_of(physical, &owner) || owner.next_enumerate_device_extensions == NULL) {
    return layer_name != NULL ? VK_ERROR_LAYER_NOT_PRESENT : VK_ERROR_INITIALIZATION_FAILED;
  }
  return owner.next_enumerate_device_extensions(physical, layer_name, count, properties);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_EnumerateDeviceLayerProperties(
    VkPhysicalDevice physical, uint32_t *count, VkLayerProperties *properties) {
  vgpu_vk_instance_t owner;
  if (!owner_of(physical, &owner) || owner.next_enumerate_device_layers == NULL) {
    *count = 0;
    return VK_SUCCESS;
  }
  return owner.next_enumerate_device_layers(physical, count, properties);
}

typedef struct {
  const char *name;
  PFN_vkVoidFunction function;
} route_t;

#define ROUTE(vk, function) {#vk, (PFN_vkVoidFunction)(function)}

static PFN_vkVoidFunction lookup(const route_t *routes, size_t count, const char *name) {
  for (size_t i = 0; i < count; i++) {
    if (strcmp(routes[i].name, name) == 0) {
      return routes[i].function;
    }
  }
  return NULL;
}

static PFN_vkVoidFunction instance_route(const char *name) {
  static const route_t routes[] = {
      ROUTE(vkGetInstanceProcAddr, layer_GetInstanceProcAddr),
      ROUTE(vkGetDeviceProcAddr, layer_GetDeviceProcAddr),
      ROUTE(vkCreateInstance, layer_CreateInstance),
      ROUTE(vkDestroyInstance, layer_DestroyInstance),
      ROUTE(vkCreateDevice, layer_CreateDevice),
      ROUTE(vkDestroyDevice, layer_DestroyDevice),
      ROUTE(vkEnumerateInstanceExtensionProperties, layer_EnumerateInstanceExtensionProperties),
      ROUTE(vkEnumerateInstanceLayerProperties, layer_EnumerateInstanceLayerProperties),
      ROUTE(vkEnumerateDeviceExtensionProperties, layer_EnumerateDeviceExtensionProperties),
      ROUTE(vkEnumerateDeviceLayerProperties, layer_EnumerateDeviceLayerProperties),
  };
  return lookup(routes, sizeof(routes) / sizeof(routes[0]), name);
}

static PFN_vkVoidFunction device_route(const char *name) {
  static const route_t routes[] = {
      ROUTE(vkGetDeviceProcAddr, layer_GetDeviceProcAddr),
      ROUTE(vkDestroyDevice, layer_DestroyDevice),
  };
  return lookup(routes, sizeof(routes) / sizeof(routes[0]), name);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetInstanceProcAddr(VkInstance instance,
                                                                          const char *name) {
  if (name == NULL) {
    return NULL;
  }
  PFN_vkVoidFunction own = instance_route(name);
  if (own != NULL || instance == VK_NULL_HANDLE) {
    return own;
  }
  vgpu_vk_instance_t entry;
  if (vgpu_vk_instance_find(instance, &entry)) {
    return entry.next_gipa(instance, name);
  }
  PFN_vkGetInstanceProcAddr next = fallback_gipa();
  return next != NULL ? next(instance, name) : NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetDeviceProcAddr(VkDevice device,
                                                                        const char *name) {
  if (name == NULL) {
    return NULL;
  }
  PFN_vkVoidFunction own = device_route(name);
  if (own != NULL || device == VK_NULL_HANDLE) {
    return own;
  }
  vgpu_vk_device_t entry;
  if (vgpu_vk_device_find(device, &entry)) {
    return entry.next_gdpa(device, name);
  }
  PFN_vkGetDeviceProcAddr next = fallback_gdpa();
  return next != NULL ? next(device, name) : NULL;
}

/* The visibility is explicit: newer Vulkan headers no longer define
 * VK_LAYER_EXPORT, and a hidden entry point leaves a layer the loader lists and
 * silently never calls. */
__attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *negotiate) {
  /* Interface version 2 is the first where the layer hands over its entry
   * points here instead of exporting them. */
  if (negotiate == NULL || negotiate->loaderLayerInterfaceVersion < 2) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  negotiate->loaderLayerInterfaceVersion = 2;
  negotiate->pfnGetInstanceProcAddr = layer_GetInstanceProcAddr;
  negotiate->pfnGetDeviceProcAddr = layer_GetDeviceProcAddr;
  negotiate->pfnGetPhysicalDeviceProcAddr = NULL;
  return VK_SUCCESS;
}
