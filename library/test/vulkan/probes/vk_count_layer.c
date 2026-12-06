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

/* B1: an explicit layer that only counts, for applications we cannot change
 * (Blender, vkcube). Once a second it appends to $VK_COUNT_OUT (default
 * stderr):
 *   COUNT pid=<pid> t_us=<wall> submits=<vkQueueSubmit + vkQueueSubmit2 calls>
 *         batches=<VkSubmitInfo records> cmdbufs=<command buffers> presents=<n>
 * and, for frame times, a line
 *   DT pid=<pid> t_us=<wall> <us> <us> ...
 * with the microseconds between consecutive vkQueuePresentKHR calls of that
 * second (the application's frame interval as this layer sees it).
 * Nothing is changed or delayed. Enable with
 *   VK_LAYER_PATH=<dir of VkLayer_vgpu_count.json> VK_INSTANCE_LAYERS=VK_LAYER_VGPU_count
 * Single-device applications only: the next-layer pointers are global. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include <vulkan/vk_layer.h>
#include <vulkan/vulkan_core.h>

#define EXPORT __attribute__((visibility("default")))

static PFN_vkGetInstanceProcAddr g_next_gipa;
static PFN_vkGetDeviceProcAddr g_next_gdpa;
static PFN_vkQueueSubmit g_next_submit;
static PFN_vkQueueSubmit2 g_next_submit2;
static PFN_vkQueuePresentKHR g_next_present;

static unsigned long long g_submits, g_batches, g_cmdbufs, g_presents;
static unsigned long long g_last_us;
#define MAX_DT 8192
static unsigned long long g_prev_present_us, g_dt[MAX_DT];
static unsigned g_dt_n;
static FILE *g_out;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static unsigned long long now_us(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (unsigned long long)tv.tv_sec * 1000000ULL + (unsigned long long)tv.tv_usec;
}

static void count(unsigned long long submits, unsigned long long batches,
                  unsigned long long cmdbufs, unsigned long long presents) {
  pthread_mutex_lock(&g_lock);
  g_submits += submits;
  g_batches += batches;
  g_cmdbufs += cmdbufs;
  g_presents += presents;
  unsigned long long t = now_us();
  if (presents > 0) {
    if (g_prev_present_us != 0 && g_dt_n < MAX_DT) g_dt[g_dt_n++] = t - g_prev_present_us;
    g_prev_present_us = t;
  }
  if (g_last_us == 0) g_last_us = t;
  if (t - g_last_us >= 1000000ULL) {
    if (g_out == NULL) {
      const char *path = getenv("VK_COUNT_OUT");
      g_out = path ? fopen(path, "a") : NULL;
      if (g_out == NULL) g_out = stderr;
    }
    fprintf(g_out, "COUNT pid=%d t_us=%llu submits=%llu batches=%llu cmdbufs=%llu presents=%llu\n",
            (int)getpid(), t, g_submits, g_batches, g_cmdbufs, g_presents);
    if (g_dt_n > 0) {
      fprintf(g_out, "DT pid=%d t_us=%llu", (int)getpid(), t);
      for (unsigned i = 0; i < g_dt_n; i++) fprintf(g_out, " %llu", g_dt[i]);
      fputc('\n', g_out);
      g_dt_n = 0;
    }
    fflush(g_out);
    g_submits = g_batches = g_cmdbufs = g_presents = 0;
    g_last_us = t;
  }
  pthread_mutex_unlock(&g_lock);
}

static VKAPI_ATTR VkResult VKAPI_CALL count_QueueSubmit(VkQueue q, uint32_t n,
                                                        const VkSubmitInfo *s, VkFence f) {
  unsigned long long cb = 0;
  for (uint32_t i = 0; i < n; i++) cb += s[i].commandBufferCount;
  count(1, n, cb, 0);
  return g_next_submit(q, n, s, f);
}

static VKAPI_ATTR VkResult VKAPI_CALL count_QueueSubmit2(VkQueue q, uint32_t n,
                                                         const VkSubmitInfo2 *s, VkFence f) {
  unsigned long long cb = 0;
  for (uint32_t i = 0; i < n; i++) cb += s[i].commandBufferInfoCount;
  count(1, n, cb, 0);
  return g_next_submit2(q, n, s, f);
}

static VKAPI_ATTR VkResult VKAPI_CALL count_QueuePresentKHR(VkQueue q,
                                                            const VkPresentInfoKHR *p) {
  count(0, 0, 0, 1);
  return g_next_present(q, p);
}

static VKAPI_ATTR VkResult VKAPI_CALL count_CreateInstance(const VkInstanceCreateInfo *ci,
                                                           const VkAllocationCallbacks *a,
                                                           VkInstance *inst) {
  VkLayerInstanceCreateInfo *l = (VkLayerInstanceCreateInfo *)ci->pNext;
  while (l && !(l->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                l->function == VK_LAYER_LINK_INFO))
    l = (VkLayerInstanceCreateInfo *)l->pNext;
  if (l == NULL) return VK_ERROR_INITIALIZATION_FAILED;
  g_next_gipa = l->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  l->u.pLayerInfo = l->u.pLayerInfo->pNext;
  PFN_vkCreateInstance next = (PFN_vkCreateInstance)g_next_gipa(NULL, "vkCreateInstance");
  return next(ci, a, inst);
}

static VKAPI_ATTR VkResult VKAPI_CALL count_CreateDevice(VkPhysicalDevice phys,
                                                         const VkDeviceCreateInfo *ci,
                                                         const VkAllocationCallbacks *a,
                                                         VkDevice *dev) {
  VkLayerDeviceCreateInfo *l = (VkLayerDeviceCreateInfo *)ci->pNext;
  while (l && !(l->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                l->function == VK_LAYER_LINK_INFO))
    l = (VkLayerDeviceCreateInfo *)l->pNext;
  if (l == NULL) return VK_ERROR_INITIALIZATION_FAILED;
  PFN_vkGetInstanceProcAddr gipa = l->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  g_next_gdpa = l->u.pLayerInfo->pfnNextGetDeviceProcAddr;
  l->u.pLayerInfo = l->u.pLayerInfo->pNext;
  PFN_vkCreateDevice next = (PFN_vkCreateDevice)gipa(NULL, "vkCreateDevice");
  VkResult r = next(phys, ci, a, dev);
  if (r != VK_SUCCESS) return r;
  g_next_submit = (PFN_vkQueueSubmit)g_next_gdpa(*dev, "vkQueueSubmit");
  g_next_submit2 = (PFN_vkQueueSubmit2)g_next_gdpa(*dev, "vkQueueSubmit2");
  if (g_next_submit2 == NULL)
    g_next_submit2 = (PFN_vkQueueSubmit2)g_next_gdpa(*dev, "vkQueueSubmit2KHR");
  g_next_present = (PFN_vkQueuePresentKHR)g_next_gdpa(*dev, "vkQueuePresentKHR");
  return VK_SUCCESS;
}

static PFN_vkVoidFunction device_hook(const char *name) {
  if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)count_QueueSubmit;
  if ((!strcmp(name, "vkQueueSubmit2") || !strcmp(name, "vkQueueSubmit2KHR")) && g_next_submit2)
    return (PFN_vkVoidFunction)count_QueueSubmit2;
  if (!strcmp(name, "vkQueuePresentKHR") && g_next_present)
    return (PFN_vkVoidFunction)count_QueuePresentKHR;
  return NULL;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL count_GetDeviceProcAddr(VkDevice d,
                                                                        const char *name) {
  if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)count_GetDeviceProcAddr;
  PFN_vkVoidFunction h = device_hook(name);
  if (h) return h;
  return g_next_gdpa ? g_next_gdpa(d, name) : NULL;
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL count_GetInstanceProcAddr(VkInstance i,
                                                                          const char *name) {
  if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)count_GetInstanceProcAddr;
  if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)count_CreateInstance;
  if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)count_CreateDevice;
  if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)count_GetDeviceProcAddr;
  return g_next_gipa ? g_next_gipa(i, name) : NULL;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v) {
  if (v->loaderLayerInterfaceVersion < 2) return VK_ERROR_INITIALIZATION_FAILED;
  v->loaderLayerInterfaceVersion = 2;
  v->pfnGetInstanceProcAddr = count_GetInstanceProcAddr;
  v->pfnGetDeviceProcAddr = count_GetDeviceProcAddr;
  v->pfnGetPhysicalDeviceProcAddr = NULL;
  return VK_SUCCESS;
}
