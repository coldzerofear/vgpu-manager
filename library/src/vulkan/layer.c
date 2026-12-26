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
 * routing. A 1.0 instance gains the extensions needed to identify its devices;
 * everything else goes to the next layer unchanged.
 *
 * Only vkNegotiateLoaderLayerInterfaceVersion is exported. In particular not
 * vkGetInstanceProcAddr / vkGetDeviceProcAddr: this library is also preloaded
 * into CUDA processes, and the dynamic linker would bind those two names to the
 * layer instead of the loader in any of them that uses Vulkan. */
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

#include "include/hook.h" /* load_necessary_data, init_devices_mapping, LOGGER */
#include "include/vulkan/dispatch.h"
#include "include/vulkan/hooks_alloc.h"
#include "include/vulkan/hooks_memory.h"
#include "include/vulkan/layer.h"
#include "include/vulkan/physdev.h"
#include "include/vk_switch.h"
#include "include/vulkan/vk_budget.h"

extern fp_dlsym get_real_dlsym(void);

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

/* The loader's vkEnumerateInstanceExtensionProperties, from its own export:
 * inside vkCreateInstance the next layer's GIPA(NULL) need not know the global
 * commands. First the global scope; an application that opened libvulkan
 * RTLD_LOCAL (volk does) keeps it out of there, so then the loader already in
 * the process, taken with RTLD_NOLOAD -- which never loads one (L-3). *handle is
 * that reference, for the caller to dlclose(), or NULL. */
static PFN_vkEnumerateInstanceExtensionProperties loader_enumerate(void **handle) {
  static const char *const name = "vkEnumerateInstanceExtensionProperties";
  *handle = NULL;
  fp_dlsym real = get_real_dlsym();
  if (real == NULL) {
    return NULL;
  }
  void *fn = real(RTLD_DEFAULT, name);
  if (fn == NULL) {
    *handle = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
    if (*handle != NULL) {
      fn = real(*handle, name);
    }
  }
  return (PFN_vkEnumerateInstanceExtensionProperties)fn;
}

/* Whether the application's loader offers an instance extension. Without a
 * loader to ask, the answer is no -- enabling an unsupported extension would
 * fail the instance. */
static int loader_supports(const char *name) {
  void *handle;
  PFN_vkEnumerateInstanceExtensionProperties enumerate = loader_enumerate(&handle);
  int found = 0;
  uint32_t count = 0;
  VkExtensionProperties *all = NULL;
  if (enumerate != NULL && enumerate(NULL, &count, NULL) == VK_SUCCESS && count != 0 &&
      (all = malloc(count * sizeof(*all))) != NULL) {
    VkResult r = enumerate(NULL, &count, all);
    if (r == VK_SUCCESS || r == VK_INCOMPLETE) {
      for (uint32_t i = 0; i < count && !found; i++) {
        found = strcmp(all[i].extensionName, name) == 0;
      }
    }
  }
  free(all);
  if (handle != NULL) {
    dlclose(handle);
  }
  return found;
}

static int enabled(const VkInstanceCreateInfo *info, const char *name) {
  for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
    if (strcmp(info->ppEnabledExtensionNames[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static uint32_t application_version(const VkInstanceCreateInfo *info) {
  uint32_t v = info->pApplicationInfo != NULL ? info->pApplicationInfo->apiVersion : 0;
  return v != 0 ? v : VK_API_VERSION_1_0;
}

/* A 1.0 instance cannot read VkPhysicalDeviceIDProperties::deviceUUID unless it
 * enabled these. Fills *changed with a copy of info carrying them added, and
 * *names with the list to free; *names stays NULL when nothing is added. The
 * application's structures are not touched. */
static VkResult add_identity_extensions(const VkInstanceCreateInfo *info,
                                        VkInstanceCreateInfo *changed, const char ***names) {
  static const char *const props2 = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
  static const char *const capabilities = VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME;
  *names = NULL;
  *changed = *info;
  if (application_version(info) >= VK_API_VERSION_1_1) {
    return VK_SUCCESS;
  }
  int add_props2 = !enabled(info, props2); /* the loader implements it for any driver */
  int add_capabilities = !enabled(info, capabilities) && loader_supports(capabilities);
  if (!add_props2 && !add_capabilities) {
    return VK_SUCCESS;
  }
  const char **list = malloc((info->enabledExtensionCount + 2) * sizeof(*list));
  if (list == NULL) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  uint32_t n = info->enabledExtensionCount;
  if (n != 0) {
    memcpy(list, info->ppEnabledExtensionNames, n * sizeof(*list));
  }
  if (add_props2) {
    list[n++] = props2;
  }
  if (add_capabilities) {
    list[n++] = capabilities;
  }
  changed->enabledExtensionCount = n;
  changed->ppEnabledExtensionNames = list;
  *names = list;
  LOGGER(VERBOSE, "vulkan layer: 1.0 instance, also enabling%s%s%s%s", add_props2 ? " " : "",
         add_props2 ? props2 : "", add_capabilities ? " " : "", add_capabilities ? capabilities : "");
  return VK_SUCCESS;
}

/* VGPU_VULKAN_DISABLE=1 at the last vkCreateInstance */
static int g_disabled;

/* What the layer limits now: vgpu.config's two switches (from the mounted
 * file, or from the environment when there is none), and the one per-container
 * opt-out over both. Read at every use: each is one aligned int32. */
static vgpu_vk_limits_t current_limits(void) {
  return vgpu_vk_limits(vulkan_memory_limit_configured(), vulkan_core_limit_configured(),
                        __atomic_load_n(&g_disabled, __ATOMIC_ACQUIRE) ? "1" : NULL);
}

int vgpu_vk_memory_limited(void) { return current_limits().memory; }

/* Without the core switch the layer limits memory only: it attaches no
 * limiter and hooks no submit. */
static int core_limited(void) { return current_limits().core; }

/* Read at every vkCreateInstance: VK_LOADER_LAYERS_ENABLE can load the layer
 * past the manifest's disable_environment, so the layer checks it itself. */
static void read_disable_switch(void) {
  const char *v = getenv("VGPU_VULKAN_DISABLE");
  int disabled = v != NULL && strcmp(v, "1") == 0;
  if (__atomic_exchange_n(&g_disabled, disabled, __ATOMIC_ACQ_REL) != disabled && disabled) {
    LOGGER(WARNING, "VGPU_VULKAN_DISABLE=1: the Vulkan layer only forwards, no memory or core limit");
  }
}

/* The memory types of a device that draw from device-local heaps, from the
 * next layer's own answer: the application's is cut and must not be what the
 * check relies on. Types that cannot be told apart -- no answer, or no types
 * in it -- are all checked (C-5): host memory is then refused over the limit
 * too, rather than device memory let through as host memory. */
static uint32_t vram_types_of(VkPhysicalDevice physical) {
  vgpu_vk_instance_t owner;
  if (physical == VK_NULL_HANDLE ||
      !vgpu_vk_instance_find_by_key(vgpu_vk_dispatch_key(physical), &owner) ||
      owner.next_memory_properties == NULL) {
    LOGGER(WARNING, "memory types of physical device %p unknown, every allocation is checked",
           (void *)physical);
    return UINT32_MAX;
  }
  VkPhysicalDeviceMemoryProperties props;
  memset(&props, 0, sizeof(props));
  owner.next_memory_properties(physical, &props);
  if (props.memoryTypeCount == 0) {
    LOGGER(WARNING, "physical device %p reports no memory types, every allocation is checked",
           (void *)physical);
    return UINT32_MAX;
  }
  return vgpu_vk_vram_types(&props);
}

/* Where an allocation of the device lands: every member of the device group
 * it was created over, when the group names the creator; the creator alone
 * otherwise. */
static void device_members(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                           vgpu_vk_device_t *entry) {
  entry->member_count = 1;
  entry->members[0] = physical;
  for (const VkBaseInStructure *p = info->pNext; p != NULL; p = p->pNext) {
    if (p->sType != VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO) {
      continue;
    }
    const VkDeviceGroupDeviceCreateInfo *group = (const VkDeviceGroupDeviceCreateInfo *)p;
    uint32_t n = group->physicalDeviceCount < VGPU_VK_MAX_MEMBERS ? group->physicalDeviceCount
                                                                  : VGPU_VK_MAX_MEMBERS;
    int has_creator = 0;
    for (uint32_t i = 0; i < n && group->pPhysicalDevices != NULL; i++) {
      has_creator |= group->pPhysicalDevices[i] == physical;
    }
    if (has_creator) {
      memcpy(entry->members, group->pPhysicalDevices, n * sizeof(entry->members[0]));
      entry->member_count = n;
    }
    break;
  }
}

/* A 1.1 core command promoted from an extension: the core name from 1.1, the
 * extension's KHR name below it, and the other one when that is all there is. */
static PFN_vkVoidFunction next_core_or_khr(PFN_vkGetInstanceProcAddr next_gipa, VkInstance instance,
                                           uint32_t api, const char *core) {
  char khr[128];
  snprintf(khr, sizeof(khr), "%sKHR", core);
  const char *preferred = api >= VK_API_VERSION_1_1 ? core : khr;
  const char *other = api >= VK_API_VERSION_1_1 ? khr : core;
  PFN_vkVoidFunction f = next_gipa(instance, preferred);
  return f != NULL ? f : next_gipa(instance, other);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateInstance(const VkInstanceCreateInfo *info,
                                                           const VkAllocationCallbacks *allocator,
                                                           VkInstance *instance) {
  /* a pure Vulkan process passes no CUDA or NVML hook that would load the
   * library's configuration */
  load_necessary_data();
  read_disable_switch();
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
  VkInstanceCreateInfo with_extensions;
  const char **extension_names = NULL;
  VkResult result = add_identity_extensions(info, &with_extensions, &extension_names);
  if (result != VK_SUCCESS) {
    return result;
  }
  /* The next layer reads its own link from the same record. */
  link->u.pLayerInfo = link->u.pLayerInfo->pNext;

  PFN_vkGetInstanceProcAddr outer = t_pending_gipa;
  t_pending_gipa = next_gipa;
  result = next_create(&with_extensions, allocator, instance);
  t_pending_gipa = outer;
  free(extension_names);
  if (result != VK_SUCCESS) {
    return result;
  }
  uint32_t api = application_version(info);

  vgpu_vk_instance_t entry = {
      .instance = *instance,
      .key = vgpu_vk_dispatch_key(*instance),
      .next_gipa = next_gipa,
      .next_destroy = (PFN_vkDestroyInstance)next_gipa(*instance, "vkDestroyInstance"),
      .next_enumerate_device_extensions = (PFN_vkEnumerateDeviceExtensionProperties)next_gipa(
          *instance, "vkEnumerateDeviceExtensionProperties"),
      .next_enumerate_device_layers = (PFN_vkEnumerateDeviceLayerProperties)next_gipa(
          *instance, "vkEnumerateDeviceLayerProperties"),
      .api_version = api,
      .next_enumerate_physical_devices =
          (PFN_vkEnumeratePhysicalDevices)next_gipa(*instance, "vkEnumeratePhysicalDevices"),
      .next_properties =
          (PFN_vkGetPhysicalDeviceProperties)next_gipa(*instance, "vkGetPhysicalDeviceProperties"),
      .next_properties2 = (PFN_vkGetPhysicalDeviceProperties2)next_core_or_khr(
          next_gipa, *instance, api, "vkGetPhysicalDeviceProperties2"),
      .next_memory_properties = (PFN_vkGetPhysicalDeviceMemoryProperties)next_gipa(
          *instance, "vkGetPhysicalDeviceMemoryProperties"),
      .next_memory_properties2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)next_core_or_khr(
          next_gipa, *instance, api, "vkGetPhysicalDeviceMemoryProperties2"),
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
  /* only now that the driver is up: NVML initialisation failing is fatal */
  init_devices_mapping();
  vgpu_vk_instance_t registered;
  if (vgpu_vk_instance_find(*instance, &registered)) {
    vgpu_vk_physdev_scan(&registered);
  }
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
  /* By id: the handle value may already belong to a new instance. The cached
   * devices go first, so that none outlives its registration. */
  vgpu_vk_physdev_forget(entry.id);
  vgpu_vk_instance_remove(entry.id);
}

/* The card's geometry for the SM limiter: VK_NV_shader_sm_builtins gives the
 * SM count and warps per SM, the threads per SM CUDA reports being 32 per
 * warp (68 x 32 x 32 = 68 x 1024 on a 2080 Ti, measured). 0 without the
 * extension: the limiter's pool must be the CUDA one, so nothing is guessed. */
static int sm_geometry(const vgpu_vk_instance_t *owner, VkPhysicalDevice physical, int *sm_count,
                       int *threads_per_sm) {
  if (owner->next_enumerate_device_extensions == NULL || owner->next_properties2 == NULL) {
    return 0;
  }
  uint32_t count = 0;
  if (owner->next_enumerate_device_extensions(physical, NULL, &count, NULL) != VK_SUCCESS || count == 0) {
    return 0;
  }
  VkExtensionProperties *props = calloc(count, sizeof(*props));
  if (props == NULL) {
    return 0;
  }
  int found = 0;
  VkResult r = owner->next_enumerate_device_extensions(physical, NULL, &count, props);
  for (uint32_t i = 0; (r == VK_SUCCESS || r == VK_INCOMPLETE) && i < count && !found; i++) {
    found = strcmp(props[i].extensionName, VK_NV_SHADER_SM_BUILTINS_EXTENSION_NAME) == 0;
  }
  free(props);
  if (!found) {
    return 0;
  }
  VkPhysicalDeviceShaderSMBuiltinsPropertiesNV sm = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SM_BUILTINS_PROPERTIES_NV};
  VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                    .pNext = &sm};
  owner->next_properties2(physical, &p2);
  if (sm.shaderSMCount == 0 || sm.shaderWarpsPerSM == 0) {
    return 0;
  }
  *sm_count = (int)sm.shaderSMCount;
  *threads_per_sm = (int)sm.shaderWarpsPerSM * 32;
  return 1;
}

/* SM limiting for the cards a new device runs on (docs/vulkan_sm_limit_design.md
 * 2.1): a card whose slot limits cores attaches this process to the limiter,
 * which starts its watcher -- the only way a process without cuInit gets one.
 * Nothing at all, not even the extension query, without a core limit.
 * Keep the device group's member order: Vulkan submit masks use that order. */
static void sm_attach_members(const vgpu_vk_instance_t *owner, vgpu_vk_device_t *entry) {
  if (!core_limited()) {
    return;
  }
  for (uint32_t i = 0; i < entry->member_count; i++) {
    int host_index = vgpu_vk_physdev_host_index(entry->members[i]);
    if (host_index < 0 || !get_device_snapshot(host_index).core_limit) {
      continue;
    }
    int sm_count = 0, threads_per_sm = 0;
    if (!sm_geometry(owner, entry->members[i], &sm_count, &threads_per_sm)) {
      LOGGER(WARNING, "host device %d: no VK_NV_shader_sm_builtins geometry, "
                      "its Vulkan work is not SM limited", host_index);
      continue;
    }
    if (vgpu_sm_attach_host(host_index, sm_count, threads_per_sm)) {
      entry->sm_hosts[i] = host_index;
      entry->sm_member_mask |= UINT32_C(1) << i;
    }
  }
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
  int have_owner = 0;
  if (physical != VK_NULL_HANDLE &&
      vgpu_vk_instance_find_by_key(vgpu_vk_dispatch_key(physical), &owner)) {
    instance = owner.instance;
    have_owner = 1;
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
      .next_allocate = (PFN_vkAllocateMemory)next_gdpa(*device, "vkAllocateMemory"),
      .next_free = (PFN_vkFreeMemory)next_gdpa(*device, "vkFreeMemory"),
      .next_get_memory_fd = (PFN_vkGetMemoryFdKHR)next_gdpa(*device, "vkGetMemoryFdKHR"),
      /* set before the device reaches the application: no allocation races it */
      .vram_types = vram_types_of(physical),
      .key = vgpu_vk_dispatch_key(*device),
      .next_submit = (PFN_vkQueueSubmit)next_gdpa(*device, "vkQueueSubmit"),
      .next_submit2 = (PFN_vkQueueSubmit2)next_gdpa(*device, "vkQueueSubmit2"),
  };
  if (entry.next_submit2 == NULL) {
    entry.next_submit2 = (PFN_vkQueueSubmit2)next_gdpa(*device, "vkQueueSubmit2KHR");
  }
  device_members(physical, info, &entry);
  /* before the registration: the loader asks for the device's functions once
   * vkCreateDevice returns, and routes submits by sm_member_mask */
  if (have_owner) {
    sm_attach_members(&owner, &entry);
  }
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

/* Submits of a device with attached SM limiters (the routing
 * below gives everything else the next layer's functions): charged to the SM
 * token bucket, then made. The registry entry is a copy, so no layer lock is
 * held while the charge waits; the application serialises submits to one
 * queue itself, so waiting holds back only this queue's caller. A queue whose
 * device is gone is the application's error: the device is reported lost. */
static void charge_submit(const vgpu_vk_device_t *entry, uint32_t mask) {
  mask &= entry->sm_member_mask;
  while (mask != 0) {
    unsigned member = (unsigned)__builtin_ctz(mask);
    vgpu_sm_vk_submit(entry->sm_hosts[member]);
    mask &= mask - 1;
  }
}

static uint32_t legacy_submit_mask(uint32_t count, const VkSubmitInfo *submits) {
  uint32_t mask = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (submits[i].commandBufferCount == 0) {
      continue;
    }
    const VkBaseInStructure *p = submits[i].pNext;
    while (p != NULL && p->sType != VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO) {
      p = p->pNext;
    }
    if (p == NULL) {
      mask |= 1; /* No group submit info means device index zero. */
      continue;
    }
    const VkDeviceGroupSubmitInfo *group = (const VkDeviceGroupSubmitInfo *)p;
    for (uint32_t j = 0; j < group->commandBufferCount; ++j) {
      mask |= group->pCommandBufferDeviceMasks[j];
    }
  }
  return mask;
}

static uint32_t submit2_mask(uint32_t count, const VkSubmitInfo2 *submits) {
  uint32_t mask = 0;
  for (uint32_t i = 0; i < count; ++i) {
    for (uint32_t j = 0; j < submits[i].commandBufferInfoCount; ++j) {
      uint32_t devices = submits[i].pCommandBufferInfos[j].deviceMask;
      if (devices == 0) {
        return UINT32_MAX; /* Zero selects all valid group members. */
      }
      mask |= devices;
    }
  }
  return mask;
}

static VKAPI_ATTR VkResult VKAPI_CALL vgpu_vk_QueueSubmit(VkQueue queue, uint32_t count,
                                                         const VkSubmitInfo *submits,
                                                         VkFence fence) {
  vgpu_vk_device_t entry;
  if (queue == VK_NULL_HANDLE || !vgpu_vk_device_find_by_key(vgpu_vk_dispatch_key(queue), &entry) ||
      entry.next_submit == NULL) {
    return VK_ERROR_DEVICE_LOST;
  }
  charge_submit(&entry, entry.member_count == 1 ? 1 : legacy_submit_mask(count, submits));
  return entry.next_submit(queue, count, submits, fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL vgpu_vk_QueueSubmit2(VkQueue queue, uint32_t count,
                                                          const VkSubmitInfo2 *submits,
                                                          VkFence fence) {
  vgpu_vk_device_t entry;
  if (queue == VK_NULL_HANDLE || !vgpu_vk_device_find_by_key(vgpu_vk_dispatch_key(queue), &entry) ||
      entry.next_submit2 == NULL) {
    return VK_ERROR_DEVICE_LOST;
  }
  charge_submit(&entry, entry.member_count == 1 ? 1 : submit2_mask(count, submits));
  return entry.next_submit2(queue, count, submits, fence);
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
      ROUTE(vkGetPhysicalDeviceMemoryProperties, vgpu_vk_GetPhysicalDeviceMemoryProperties),
      ROUTE(vkGetPhysicalDeviceMemoryProperties2, vgpu_vk_GetPhysicalDeviceMemoryProperties2),
      ROUTE(vkGetPhysicalDeviceMemoryProperties2KHR, vgpu_vk_GetPhysicalDeviceMemoryProperties2),
      ROUTE(vkAllocateMemory, vgpu_vk_AllocateMemory),
      ROUTE(vkFreeMemory, vgpu_vk_FreeMemory),
      ROUTE(vkGetMemoryFdKHR, vgpu_vk_GetMemoryFdKHR),
  };
  return lookup(routes, sizeof(routes) / sizeof(routes[0]), name);
}

static PFN_vkVoidFunction device_route(const char *name) {
  static const route_t routes[] = {
      ROUTE(vkGetDeviceProcAddr, layer_GetDeviceProcAddr),
      ROUTE(vkQueueSubmit, vgpu_vk_QueueSubmit),
      ROUTE(vkQueueSubmit2, vgpu_vk_QueueSubmit2),
      ROUTE(vkQueueSubmit2KHR, vgpu_vk_QueueSubmit2),
      ROUTE(vkDestroyDevice, layer_DestroyDevice),
      ROUTE(vkAllocateMemory, vgpu_vk_AllocateMemory),
      ROUTE(vkFreeMemory, vgpu_vk_FreeMemory),
      ROUTE(vkGetMemoryFdKHR, vgpu_vk_GetMemoryFdKHR),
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
  vgpu_vk_device_t entry;
  /* Submits are hooked only on a device whose submits are charged: anywhere
   * else the application calls the next layer directly, at no cost at all.
   * Without a device there is nothing to forward a submit to. */
  if (own == (PFN_vkVoidFunction)vgpu_vk_QueueSubmit || own == (PFN_vkVoidFunction)vgpu_vk_QueueSubmit2) {
    if (device == VK_NULL_HANDLE) {
      return NULL;
    }
    if (!vgpu_vk_device_find(device, &entry)) {
      PFN_vkGetDeviceProcAddr next = fallback_gdpa();
      return next != NULL ? next(device, name) : NULL;
    }
    if (entry.sm_member_mask == 0) {
      return entry.next_gdpa(device, name);
    }
    /* each name only where the next layer has that name: an application
     * takes a non-NULL vkQueueSubmit2KHR for the extension being enabled */
    if (own == (PFN_vkVoidFunction)vgpu_vk_QueueSubmit2 &&
        (entry.next_submit2 == NULL || entry.next_gdpa(device, name) == NULL)) {
      return NULL;
    }
    return own;
  }
  /* an extension command is offered only where the device has it: an
   * application takes a non-NULL answer for the extension being there */
  if (own == (PFN_vkVoidFunction)vgpu_vk_GetMemoryFdKHR && device != VK_NULL_HANDLE &&
      vgpu_vk_device_find(device, &entry) && entry.next_get_memory_fd == NULL) {
    return NULL;
  }
  if (own != NULL || device == VK_NULL_HANDLE) {
    return own;
  }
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
