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

/* Headless Vulkan setup shared by the G0 probes. libvulkan.so.1 is dlopen'ed,
 * never linked; only the headers are needed to build. */
#ifndef VK_PROBE_VK_H
#define VK_PROBE_VK_H

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "probe_nvml.h"

#define NVIDIA_VENDOR 0x10DE

#define VKCHECK(call)                                                           \
  do {                                                                          \
    VkResult vr_ = (call);                                                      \
    if (vr_ != VK_SUCCESS) DIE("%s = %d", #call, vr_);                          \
  } while (0)

#define VK_FUNCS_INSTANCE(X)                                                    \
  X(vkDestroyInstance)                                                          \
  X(vkEnumeratePhysicalDevices)                                                 \
  X(vkGetPhysicalDeviceProperties)                                              \
  X(vkGetPhysicalDeviceProperties2)                                             \
  X(vkGetPhysicalDeviceMemoryProperties)                                        \
  X(vkGetPhysicalDeviceMemoryProperties2)                                       \
  X(vkGetPhysicalDeviceQueueFamilyProperties)                                   \
  X(vkCreateDevice)                                                             \
  X(vkGetDeviceProcAddr)

#define VK_FUNCS_DEVICE(X)                                                      \
  X(vkDestroyDevice)                                                            \
  X(vkDeviceWaitIdle)                                                           \
  X(vkAllocateMemory)                                                           \
  X(vkFreeMemory)                                                               \
  X(vkGetDeviceQueue)                                                           \
  X(vkQueueSubmit)                                                              \
  X(vkQueueWaitIdle)

typedef struct {
  PFN_vkGetInstanceProcAddr gipa;
  PFN_vkCreateInstance vkCreateInstance;
  PFN_vkEnumerateInstanceVersion vkEnumerateInstanceVersion;
  VkInstance instance;
  VkPhysicalDevice phys;
  VkDevice device;
  VkPhysicalDeviceMemoryProperties mem;
  uint32_t queue_family;
  char gpu_uuid[48]; /* "GPU-xxxxxxxx-...." from VkPhysicalDeviceIDProperties */
#define X(n) PFN_##n n;
  VK_FUNCS_INSTANCE(X)
  VK_FUNCS_DEVICE(X)
#undef X
  PFN_vkGetMemoryFdKHR vkGetMemoryFdKHR;
  PFN_vkGetMemoryFdPropertiesKHR vkGetMemoryFdPropertiesKHR;
} probe_vk_t;

static inline void probe_format_uuid(const uint8_t *u, char *out, size_t n) {
  snprintf(out, n,
           "GPU-%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13],
           u[14], u[15]);
}

static inline void probe_vk_load(probe_vk_t *v) {
  memset(v, 0, sizeof(*v));
  /* PROBE_VK_GLOBAL: load the loader the way a program linked against it has
   * it, in the global scope */
  void *lib = dlopen("libvulkan.so.1", RTLD_NOW | (getenv("PROBE_VK_GLOBAL") ? RTLD_GLOBAL : 0));
  if (lib == NULL) DIE("dlopen libvulkan.so.1: %s", dlerror());
  v->gipa = (PFN_vkGetInstanceProcAddr)probe_sym(lib, "vkGetInstanceProcAddr");
  v->vkCreateInstance = (PFN_vkCreateInstance)v->gipa(NULL, "vkCreateInstance");
  v->vkEnumerateInstanceVersion =
      (PFN_vkEnumerateInstanceVersion)v->gipa(NULL, "vkEnumerateInstanceVersion");
}

static inline void probe_vk_instance(probe_vk_t *v) {
  uint32_t loader = VK_API_VERSION_1_0;
  if (v->vkEnumerateInstanceVersion) v->vkEnumerateInstanceVersion(&loader);
  VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                           .pApplicationName = "vgpu-g0-probe",
                           .apiVersion = VK_API_VERSION_1_1};
  VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                             .pApplicationInfo = &app};
  VKCHECK(v->vkCreateInstance(&ci, NULL, &v->instance));
#define X(n)                                                                    \
  v->n = (PFN_##n)v->gipa(v->instance, #n);                                     \
  if (v->n == NULL) DIE("no %s", #n);
  VK_FUNCS_INSTANCE(X)
#undef X
  VkPhysicalDevice devs[16];
  uint32_t n = 16;
  VkResult r = v->vkEnumeratePhysicalDevices(v->instance, &n, devs);
  if (r != VK_SUCCESS && r != VK_INCOMPLETE) DIE("vkEnumeratePhysicalDevices = %d", r);
  /* VK_PROBE_DEVICE=k: the k-th NVIDIA device (default the first) */
  const char *want_env = getenv("VK_PROBE_DEVICE");
  const char *want_uuid = getenv("VK_PROBE_UUID");
  int want = want_env != NULL ? atoi(want_env) : 0, seen = 0;
  for (uint32_t i = 0; i < n; i++) {
    VkPhysicalDeviceProperties p;
    v->vkGetPhysicalDeviceProperties(devs[i], &p);
    if (p.vendorID != NVIDIA_VENDOR) continue;
    if (want_uuid == NULL && seen++ != want) continue;
    VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                      .pNext = &id};
    v->vkGetPhysicalDeviceProperties2(devs[i], &p2);
    probe_format_uuid(id.deviceUUID, v->gpu_uuid, sizeof(v->gpu_uuid));
    if (want_uuid != NULL && strcmp(want_uuid, v->gpu_uuid)) continue;
    v->phys = devs[i];
    printf("ENV vk_loader=%u.%u.%u vk_device=\"%s\" vk_api=%u.%u.%u vk_driver=0x%x vk_uuid=%s\n",
           VK_API_VERSION_MAJOR(loader), VK_API_VERSION_MINOR(loader), VK_API_VERSION_PATCH(loader),
           p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion),
           VK_API_VERSION_PATCH(p.apiVersion), p.driverVersion, v->gpu_uuid);
    break;
  }
  if (v->phys == NULL && want_uuid != NULL) {
    fprintf(stderr, "SKIP: requested NVIDIA Vulkan device %s not found\n", want_uuid);
    exit(77);
  }
  if (v->phys == NULL) DIE("no NVIDIA Vulkan physical device");
  v->vkGetPhysicalDeviceMemoryProperties(v->phys, &v->mem);
}

static inline void probe_vk_print_memory(const probe_vk_t *v) {
  for (uint32_t i = 0; i < v->mem.memoryHeapCount; i++) {
    printf("MEM heap=%u size=%llu flags=0x%x\n", i,
           (unsigned long long)v->mem.memoryHeaps[i].size, v->mem.memoryHeaps[i].flags);
  }
  for (uint32_t i = 0; i < v->mem.memoryTypeCount; i++) {
    printf("MEM type=%u heap=%u flags=0x%x\n", i, v->mem.memoryTypes[i].heapIndex,
           v->mem.memoryTypes[i].propertyFlags);
  }
}

/* compute_only picks a family without the graphics bit. exts may be NULL. */
static inline void probe_vk_device(probe_vk_t *v, int compute_only, const char *const *exts,
                                   uint32_t nexts) {
  VkQueueFamilyProperties q[16];
  uint32_t n = 16;
  v->vkGetPhysicalDeviceQueueFamilyProperties(v->phys, &n, q);
  uint32_t fam = UINT32_MAX;
  for (uint32_t i = 0; i < n && fam == UINT32_MAX; i++) {
    int gfx = (q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
    int cmp = (q[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
    if (compute_only ? (cmp && !gfx) : gfx) fam = i;
  }
  if (fam == UINT32_MAX) DIE("no suitable queue family");
  v->queue_family = fam;
  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                 .queueFamilyIndex = fam,
                                 .queueCount = 1,
                                 .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                            .queueCreateInfoCount = 1,
                            .pQueueCreateInfos = &qci,
                            .enabledExtensionCount = nexts,
                            .ppEnabledExtensionNames = exts};
  VKCHECK(v->vkCreateDevice(v->phys, &dci, NULL, &v->device));
#define X(n)                                                                    \
  v->n = (PFN_##n)v->vkGetDeviceProcAddr(v->device, #n);                        \
  if (v->n == NULL) DIE("no %s", #n);
  VK_FUNCS_DEVICE(X)
#undef X
  v->vkGetMemoryFdKHR = (PFN_vkGetMemoryFdKHR)v->vkGetDeviceProcAddr(v->device, "vkGetMemoryFdKHR");
  v->vkGetMemoryFdPropertiesKHR = (PFN_vkGetMemoryFdPropertiesKHR)v->vkGetDeviceProcAddr(
      v->device, "vkGetMemoryFdPropertiesKHR");
}

/* First memory type whose flags contain all of `want` and none of `avoid`. */
static inline int probe_vk_type(const probe_vk_t *v, VkMemoryPropertyFlags want,
                                VkMemoryPropertyFlags avoid) {
  for (uint32_t i = 0; i < v->mem.memoryTypeCount; i++) {
    VkMemoryPropertyFlags f = v->mem.memoryTypes[i].propertyFlags;
    if ((f & want) == want && (f & avoid) == 0) return (int)i;
  }
  return -1;
}

static inline int probe_vk_vram_type(const probe_vk_t *v) {
  int t = probe_vk_type(v, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
  if (t < 0) DIE("no device-local memory type");
  return t;
}

static inline VkResult probe_vk_alloc(const probe_vk_t *v, uint32_t type, uint64_t size,
                                      const void *pnext, VkDeviceMemory *out) {
  VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                             .pNext = pnext,
                             .allocationSize = size,
                             .memoryTypeIndex = type};
  return v->vkAllocateMemory(v->device, &ai, NULL, out);
}

static inline void probe_vk_close(probe_vk_t *v) {
  if (v->device) v->vkDestroyDevice(v->device, NULL);
  if (v->instance) v->vkDestroyInstance(v->instance, NULL);
  v->device = VK_NULL_HANDLE;
  v->instance = VK_NULL_HANDLE;
}

#endif /* VK_PROBE_VK_H */
