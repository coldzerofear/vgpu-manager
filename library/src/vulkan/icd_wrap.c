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

/* The layer for an application that opens a Vulkan driver (ICD) itself.
 *
 * The loader puts the layer between the application and the driver. A program
 * that dlopen()s the driver and asks it for vk_icdGetInstanceProcAddr, or for
 * the vkGetInstanceProcAddr / vkCreateInstance it also exports, has no loader
 * and so no layer: its allocations were never checked (measured: 4 GiB under
 * a 2 GiB limit). The CUDA side closes the same hole in dlsym -- a driver
 * symbol resolves to our hook whatever the handle -- and so does this: the
 * library's dlsym hands such a caller an entry point that runs the layer with
 * the driver as the next link, the way the loader would have.
 *
 * Only for callers that are not the loader: the loader looks the same entry
 * points up to build its chain, which already has the layer in it. A loader of
 * another name (linked into the program) that loaded the layer too is told by
 * the layer's own create being under way on the thread: that instance and its
 * devices then pass straight to the driver. Layered twice they would recurse,
 * since both layers register the same handles. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "include/hook.h"
#include "include/vulkan/icd_wrap.h"
#include "include/vulkan/layer.h"

#define SLOTS 4

typedef struct {
  PFN_vkGetInstanceProcAddr gipa;   /* the driver's */
  PFN_GetPhysicalDeviceProcAddr gpdpa; /* the driver's; may be NULL */
} slot_t;

static slot_t g_slots[SLOTS];
static int g_slot_count;
static pthread_mutex_t g_slots_lock = PTHREAD_MUTEX_INITIALIZER;

static int is(const char *a, const char *b) { return strcmp(a, b) == 0; }

/* Instances made while the layer's own vkCreateInstance was under way: a
 * layer is above this driver already, so here they only pass through. */
#define PASSTHROUGH 64
static VkInstance g_passthrough[PASSTHROUGH];

static int passthrough(VkInstance instance) {
  if (instance == VK_NULL_HANDLE) {
    return 0;
  }
  int found = 0;
  pthread_mutex_lock(&g_slots_lock);
  for (int i = 0; i < PASSTHROUGH && !found; i++) {
    found = g_passthrough[i] == instance;
  }
  pthread_mutex_unlock(&g_slots_lock);
  return found;
}

static void set_passthrough(VkInstance instance, int on) {
  pthread_mutex_lock(&g_slots_lock);
  int done = 0;
  for (int i = 0; i < PASSTHROUGH && !done; i++) {
    if (on ? g_passthrough[i] == VK_NULL_HANDLE : g_passthrough[i] == instance) {
      g_passthrough[i] = on ? instance : VK_NULL_HANDLE;
      done = 1;
    }
  }
  pthread_mutex_unlock(&g_slots_lock);
  if (on && !done) {
    LOGGER(WARNING, "vulkan: more than %d layered instances over a directly opened driver", PASSTHROUGH);
  }
}

/* Per slot, the entry points a caller gets; each knows its driver. */
static PFN_vkVoidFunction slot_entry(int slot, const char *symbol);

static VkResult create_instance(int slot, const VkInstanceCreateInfo *info, const VkAllocationCallbacks *allocator,
                                VkInstance *instance) {
  PFN_vkCreateInstance driver = (PFN_vkCreateInstance)g_slots[slot].gipa(VK_NULL_HANDLE, "vkCreateInstance");
  if (driver == NULL) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (info == NULL) {
    return driver(info, allocator, instance); /* the driver's to reject */
  }
  if (vgpu_vk_layer_creating_instance()) {
    VkResult result = driver(info, allocator, instance);
    if (result == VK_SUCCESS) {
      set_passthrough(*instance, 1);
    }
    return result;
  }
  /* the link the loader would have put in, the driver as the next layer */
  VkLayerInstanceLink next = {.pNext = NULL,
                              .pfnNextGetInstanceProcAddr = g_slots[slot].gipa,
                              .pfnNextGetPhysicalDeviceProcAddr = g_slots[slot].gpdpa};
  VkLayerInstanceCreateInfo link = {.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO,
                                    .pNext = info->pNext,
                                    .function = VK_LAYER_LINK_INFO,
                                    .u.pLayerInfo = &next};
  VkInstanceCreateInfo linked = *info;
  linked.pNext = &link;
  return vgpu_vk_layer_create_instance(&linked, allocator, instance);
}

static VkResult create_device(int slot, VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                              const VkAllocationCallbacks *allocator, VkDevice *device) {
  VkInstance instance = vgpu_vk_layer_instance_of(physical);
  PFN_vkCreateDevice driver = (PFN_vkCreateDevice)g_slots[slot].gipa(instance, "vkCreateDevice");
  PFN_vkGetDeviceProcAddr gdpa =
      (PFN_vkGetDeviceProcAddr)g_slots[slot].gipa(instance, "vkGetDeviceProcAddr");
  if (driver == NULL) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  /* not an instance layered here, or a layer above: the driver's own */
  if (info == NULL || gdpa == NULL || instance == VK_NULL_HANDLE || passthrough(instance) ||
      vgpu_vk_layer_creating_device()) {
    return driver(physical, info, allocator, device);
  }
  VkLayerDeviceLink next = {.pNext = NULL,
                            .pfnNextGetInstanceProcAddr = g_slots[slot].gipa,
                            .pfnNextGetDeviceProcAddr = gdpa};
  VkLayerDeviceCreateInfo link = {.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO,
                                  .pNext = info->pNext,
                                  .function = VK_LAYER_LINK_INFO,
                                  .u.pLayerInfo = &next};
  VkDeviceCreateInfo linked = *info;
  linked.pNext = &link;
  return vgpu_vk_layer_create_device(physical, &linked, allocator, device);
}

static void destroy_instance(int slot, VkInstance instance, const VkAllocationCallbacks *allocator) {
  PFN_vkDestroyInstance driver = (PFN_vkDestroyInstance)g_slots[slot].gipa(instance, "vkDestroyInstance");
  set_passthrough(instance, 0); /* before: the handle value can come back at once */
  if (driver != NULL) {
    driver(instance, allocator);
  }
}

static PFN_vkVoidFunction get_instance_proc_addr(int slot, VkInstance instance, const char *name) {
  if (name == NULL) {
    return NULL;
  }
  if (is(name, "vkGetInstanceProcAddr") || is(name, "vkCreateInstance") || is(name, "vkCreateDevice")) {
    return slot_entry(slot, name);
  }
  if (is(name, "vkDestroyInstance") && passthrough(instance)) {
    return slot_entry(slot, name);
  }
  /* global commands, an instance a layer above owns, or one this side did
   * not make: the driver */
  if (instance == VK_NULL_HANDLE || passthrough(instance) || !vgpu_vk_layer_knows_instance(instance) ||
      strncmp(name, "vkEnumerateInstance", strlen("vkEnumerateInstance")) == 0) {
    return g_slots[slot].gipa(instance, name);
  }
  return vgpu_vk_layer_get_instance_proc_addr(instance, name);
}

/* The physical-device commands the layer has, through the driver's
 * vk_icdGetPhysicalDeviceProcAddr. */
static PFN_vkVoidFunction get_physical_device_proc_addr(int slot, VkInstance instance, const char *name) {
  if (name != NULL && instance != VK_NULL_HANDLE && !passthrough(instance) && vgpu_vk_layer_knows_instance(instance) &&
      strncmp(name, "vkGetPhysicalDeviceMemoryProperties", strlen("vkGetPhysicalDeviceMemoryProperties")) == 0) {
    return vgpu_vk_layer_get_instance_proc_addr(instance, name);
  }
  return g_slots[slot].gpdpa != NULL ? g_slots[slot].gpdpa(instance, name) : NULL;
}

#define SLOT_FUNCS(N)                                                                                         \
  static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL gipa_##N(VkInstance i, const char *n) {                     \
    return get_instance_proc_addr(N, i, n);                                                                   \
  }                                                                                                           \
  static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL gpdpa_##N(VkInstance i, const char *n) {                    \
    return get_physical_device_proc_addr(N, i, n);                                                            \
  }                                                                                                           \
  static VKAPI_ATTR VkResult VKAPI_CALL create_instance_##N(const VkInstanceCreateInfo *c,                    \
                                                            const VkAllocationCallbacks *a, VkInstance *o) {  \
    return create_instance(N, c, a, o);                                                                       \
  }                                                                                                           \
  static VKAPI_ATTR VkResult VKAPI_CALL create_device_##N(VkPhysicalDevice p, const VkDeviceCreateInfo *c,    \
                                                          const VkAllocationCallbacks *a, VkDevice *o) {      \
    return create_device(N, p, c, a, o);                                                                      \
  }                                                                                                           \
  static VKAPI_ATTR void VKAPI_CALL destroy_instance_##N(VkInstance i, const VkAllocationCallbacks *a) {      \
    destroy_instance(N, i, a);                                                                                \
  }
SLOT_FUNCS(0)
SLOT_FUNCS(1)
SLOT_FUNCS(2)
SLOT_FUNCS(3)

static PFN_vkVoidFunction slot_entry(int slot, const char *symbol) {
#define PICK(N)                                                                                               \
  case N:                                                                                                     \
    if (is(symbol, "vk_icdGetInstanceProcAddr") || is(symbol, "vkGetInstanceProcAddr"))                       \
      return (PFN_vkVoidFunction)gipa_##N;                                                                    \
    if (is(symbol, "vk_icdGetPhysicalDeviceProcAddr")) return (PFN_vkVoidFunction)gpdpa_##N;                   \
    if (is(symbol, "vkCreateInstance")) return (PFN_vkVoidFunction)create_instance_##N;                       \
    if (is(symbol, "vkCreateDevice")) return (PFN_vkVoidFunction)create_device_##N;                           \
    if (is(symbol, "vkDestroyInstance")) return (PFN_vkVoidFunction)destroy_instance_##N;                     \
    return NULL;
  switch (slot) {
    PICK(0)
    PICK(1)
    PICK(2)
    PICK(3)
  }
#undef PICK
  return NULL;
}

int vgpu_vk_icd_symbol(const char *symbol) {
  return symbol != NULL && (is(symbol, "vk_icdGetInstanceProcAddr") || is(symbol, "vkGetInstanceProcAddr") ||
                            is(symbol, "vk_icdGetPhysicalDeviceProcAddr") || is(symbol, "vkCreateInstance"));
}

void *vgpu_vk_icd_wrap(const char *symbol, PFN_vkGetInstanceProcAddr icd_gipa,
                       PFN_GetPhysicalDeviceProcAddr icd_gpdpa) {
  if (!vgpu_vk_icd_symbol(symbol) || icd_gipa == NULL) {
    return NULL;
  }
  int slot = -1;
  pthread_mutex_lock(&g_slots_lock);
  for (int i = 0; i < g_slot_count; i++) {
    if (g_slots[i].gipa == icd_gipa) {
      slot = i;
      break;
    }
  }
  if (slot < 0 && g_slot_count < SLOTS) {
    slot = g_slot_count;
    g_slots[slot].gipa = icd_gipa;
    g_slots[slot].gpdpa = icd_gpdpa;
    __atomic_store_n(&g_slot_count, g_slot_count + 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&g_slots_lock);
  if (slot < 0) {
    LOGGER(WARNING, "vulkan: more than %d drivers opened directly, %s of another is not checked", SLOTS, symbol);
    return NULL;
  }
  return (void *)slot_entry(slot, symbol);
}

/* ---- the policy: whose lookup, of what --------------------------------- */

static int basename_starts(const char *path, const char *prefix) {
  const char *base = strrchr(path, '/');
  base = base != NULL ? base + 1 : path;
  return strncmp(base, prefix, strlen(prefix)) == 0;
}

void *vgpu_vk_icd_entry(const char *symbol, void *real, const void *caller, fp_dlsym real_dlsym) {
  if (real == NULL || real_dlsym == NULL || !vgpu_vk_icd_symbol(symbol)) {
    return NULL;
  }
  /* the same switch as the layer manifest's enable_environment */
  const char *enable = getenv("VGPU_VULKAN_ENABLE");
  if (enable == NULL || strcmp(enable, "1") != 0) {
    return NULL;
  }
  Dl_info who;
  if (caller != NULL && dladdr(caller, &who) && who.dli_fname != NULL && basename_starts(who.dli_fname, "libvulkan.so")) {
    return NULL; /* the loader building its chain: the layer is in it */
  }
  Dl_info where;
  if (!dladdr(real, &where) || where.dli_fname == NULL) {
    return NULL;
  }
  void *object = dlopen(where.dli_fname, RTLD_NOW | RTLD_NOLOAD);
  if (object == NULL) {
    return NULL;
  }
  /* a driver is what exports the ICD interface */
  PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)real_dlsym(object, "vk_icdGetInstanceProcAddr");
  PFN_GetPhysicalDeviceProcAddr gpdpa =
      (PFN_GetPhysicalDeviceProcAddr)real_dlsym(object, "vk_icdGetPhysicalDeviceProcAddr");
  dlclose(object);
  if (gipa == NULL) {
    return NULL;
  }
  void *wrapped = vgpu_vk_icd_wrap(symbol, gipa, gpdpa);
  if (wrapped != NULL) {
    LOGGER(INFO, "vulkan: %s of %s looked up directly, the layer runs on it", symbol, where.dli_fname);
  }
  return wrapped;
}
