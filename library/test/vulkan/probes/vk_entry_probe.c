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

/* Every way an application can get hold of vkAllocateMemory, each filling
 * device memory in fixed blocks until refused (or a block cap is reached):
 * a limit the layer enforces refuses at the same block whatever the path.
 *
 *   vk_entry_probe fill <path> <block-MiB> <max-blocks>
 *     gdpa         vkGetDeviceProcAddr(device, ...) -- the reference
 *     gipa         vkGetInstanceProcAddr(instance, "vkAllocateMemory")
 *     gipa_gdpa    vkGetDeviceProcAddr taken through vkGetInstanceProcAddr(NULL, ...)
 *     export       the loader's exported symbol, dlsym(libvulkan, ...)
 *     rtld_default dlsym(RTLD_DEFAULT, ...) with the loader in global scope
 *     icd          the NVIDIA ICD opened directly, no loader, no layers
 *   vk_entry_probe implicit <kind> <count>
 *     memory the driver allocates without vkAllocateMemory: query pools,
 *     descriptor pools, command buffers. Prints the process's NVML usage
 *     growth per object kind. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "probe_vk.h"

#define MIB_BYTES (1024ULL * 1024ULL)

/* This process's usage in NVML's graphics list (a Vulkan process is listed
 * there; G0-1), host namespace: run on the host. */
static unsigned long long own_usage(const probe_vk_t *v) {
  static probe_nvml_t n;
  static int open_done;
  if (!open_done) {
    probe_nvml_open(&n, v->gpu_uuid);
    open_done = 1;
  }
  static probe_snapshot_t s;
  probe_snapshot(&n, &s);
  return probe_used(s.graphics, s.ngraphics, (unsigned int)getpid(), NULL);
}

/* Resident host memory of this process in MiB: the implicit kinds stop before
 * they take the host down. */
static unsigned long rss_mib(void) {
  FILE *f = fopen("/proc/self/statm", "r");
  unsigned long pages = 0, rss = 0;
  if (f != NULL) {
    if (fscanf(f, "%lu %lu", &pages, &rss) != 2) rss = 0;
    fclose(f);
  }
  return rss * (unsigned long)sysconf(_SC_PAGESIZE) / (1024UL * 1024UL);
}
#define HOST_GUARD_MIB 4096UL

static PFN_vkAllocateMemory pick(probe_vk_t *v, const char *path) {
  if (!strcmp(path, "gdpa")) return v->vkAllocateMemory;
  if (!strcmp(path, "gipa")) return (PFN_vkAllocateMemory)v->gipa(v->instance, "vkAllocateMemory");
  if (!strcmp(path, "gipa_gdpa")) {
    PFN_vkGetDeviceProcAddr g = (PFN_vkGetDeviceProcAddr)v->gipa(v->instance, "vkGetDeviceProcAddr");
    return g ? (PFN_vkAllocateMemory)g(v->device, "vkAllocateMemory") : NULL;
  }
  if (!strcmp(path, "export")) {
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
    return lib ? (PFN_vkAllocateMemory)dlsym(lib, "vkAllocateMemory") : NULL;
  }
  if (!strcmp(path, "rtld_default")) return (PFN_vkAllocateMemory)dlsym(RTLD_DEFAULT, "vkAllocateMemory");
  DIE("unknown path %s", path);
}

/* Fills with alloc; prints how many blocks went through. Frees with v. */
static void fill_with(probe_vk_t *v, PFN_vkAllocateMemory alloc, const char *path, unsigned mib,
                      unsigned max) {
  Dl_info info;
  printf("PATH %s fn=%p in=%s\n", path, (void *)alloc,
         alloc && dladdr((void *)alloc, &info) && info.dli_fname ? info.dli_fname : "?");
  if (alloc == NULL) {
    printf("RESULT ENTRY path=%s fn=NULL\n", path);
    return;
  }
  int type = probe_vk_vram_type(v);
  VkDeviceMemory *mem = calloc(max, sizeof(*mem));
  unsigned long long before = own_usage(v);
  unsigned n = 0;
  VkResult last = VK_SUCCESS;
  for (; n < max; n++) {
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                               .allocationSize = (VkDeviceSize)mib * MIB_BYTES,
                               .memoryTypeIndex = (uint32_t)type};
    last = alloc(v->device, &ai, NULL, &mem[n]);
    if (last != VK_SUCCESS) break;
  }
  unsigned long long after = own_usage(v);
  printf("RESULT ENTRY path=%s block_mib=%u blocks=%u capped=%d last_result=%d process_growth_mib=%llu\n", path,
         mib, n, n == max, last, (after - before) / MIB_BYTES);
  for (unsigned i = 0; i < n; i++) v->vkFreeMemory(v->device, mem[i], NULL);
  free(mem);
}

/* ---- the ICD without the loader ------------------------------------------ */

typedef VkResult(VKAPI_PTR *PFN_negotiate)(uint32_t *);

static void *open_icd(void) {
  const char *const manifests[] = {"/usr/share/vulkan/icd.d/nvidia_icd.json", "/etc/vulkan/icd.d/nvidia_icd.json"};
  for (size_t m = 0; m < sizeof(manifests) / sizeof(manifests[0]); m++) {
    FILE *f = fopen(manifests[m], "r");
    if (f == NULL) continue;
    char buf[4096];
    size_t len = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[len] = 0;
    char *p = strstr(buf, "\"library_path\"");
    if (p == NULL) continue;
    p = strchr(p + 14, '"');
    if (p == NULL) continue;
    char *e = strchr(++p, '"');
    if (e == NULL) continue;
    *e = 0;
    void *h = dlopen(p, RTLD_NOW | RTLD_LOCAL);
    printf("ICD manifest=%s library=%s %s\n", manifests[m], p, h ? "opened" : dlerror());
    if (h) return h;
  }
  return NULL;
}

static void fill_icd(unsigned mib, unsigned max) {
  void *icd = open_icd();
  if (icd == NULL) DIE("no NVIDIA ICD library");
  PFN_negotiate negotiate = (PFN_negotiate)dlsym(icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
  PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr");
  if (gipa == NULL) DIE("no vk_icdGetInstanceProcAddr");
  uint32_t version = 5;
  if (negotiate) negotiate(&version);
  printf("ICD interface version %u\n", version);

  probe_vk_t v;
  memset(&v, 0, sizeof(v));
  v.gipa = gipa;
  v.vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
  if (v.vkCreateInstance == NULL) DIE("ICD has no vkCreateInstance");
  probe_vk_instance(&v);
  probe_vk_device(&v, 0, NULL, 0);
  fill_with(&v, v.vkAllocateMemory, "icd", mib, max);
  probe_vk_close(&v);
}

/* ---- memory the driver allocates on its own ------------------------------- */

static void implicit(const char *kind, unsigned count) {
  probe_vk_t v;
  probe_vk_load(&v);
  probe_vk_instance(&v);
  probe_vk_device(&v, 0, NULL, 0);
  unsigned long long base = own_usage(&v);
  unsigned made = 0;
  VkResult last = VK_SUCCESS;
  if (!strcmp(kind, "query")) {
    PFN_vkCreateQueryPool create = (PFN_vkCreateQueryPool)v.vkGetDeviceProcAddr(v.device, "vkCreateQueryPool");
    for (; made < count; made++) {
      VkQueryPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                  .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                  .queryCount = 1u << 20};
      VkQueryPool pool;
      last = create(v.device, &ci, NULL, &pool);
      if (last != VK_SUCCESS) break;
      if (rss_mib() > HOST_GUARD_MIB) {
        made++;
        break;
      }
    }
  } else if (!strcmp(kind, "descriptor")) {
    PFN_vkCreateDescriptorPool create =
        (PFN_vkCreateDescriptorPool)v.vkGetDeviceProcAddr(v.device, "vkCreateDescriptorPool");
    for (; made < count; made++) {
      /* 1 << 20 sets per pool took ~15 GB of host memory (the host OOM
       * killer ended the first run): NVIDIA keeps pools in host memory */
      VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u << 16},
                                      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u << 16}};
      VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1u << 16,
                                       .poolSizeCount = 2,
                                       .pPoolSizes = sizes};
      VkDescriptorPool pool;
      last = create(v.device, &ci, NULL, &pool);
      if (last != VK_SUCCESS) break;
      if (rss_mib() > HOST_GUARD_MIB) {
        made++;
        break;
      }
    }
  } else if (!strcmp(kind, "cmdbuf")) {
    PFN_vkCreateCommandPool cpool = (PFN_vkCreateCommandPool)v.vkGetDeviceProcAddr(v.device, "vkCreateCommandPool");
    PFN_vkAllocateCommandBuffers alloc =
        (PFN_vkAllocateCommandBuffers)v.vkGetDeviceProcAddr(v.device, "vkAllocateCommandBuffers");
    PFN_vkBeginCommandBuffer begin = (PFN_vkBeginCommandBuffer)v.vkGetDeviceProcAddr(v.device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end = (PFN_vkEndCommandBuffer)v.vkGetDeviceProcAddr(v.device, "vkEndCommandBuffer");
    PFN_vkCmdPipelineBarrier barrier =
        (PFN_vkCmdPipelineBarrier)v.vkGetDeviceProcAddr(v.device, "vkCmdPipelineBarrier");
    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .queueFamilyIndex = v.queue_family};
    VkCommandPool pool;
    VKCHECK(cpool(v.device, &pci, NULL, &pool));
    for (; made < count; made++) {
      VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        .commandBufferCount = 1};
      VkCommandBuffer cb;
      last = alloc(v.device, &ai, &cb);
      if (last != VK_SUCCESS) break;
      VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      begin(cb, &bi);
      VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      for (int i = 0; i < 20000; i++) {
        barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0,
                NULL);
      }
      end(cb);
      if (rss_mib() > HOST_GUARD_MIB) {
        made++;
        break;
      }
    }
  } else {
    DIE("unknown kind %s", kind);
  }
  unsigned long long now = own_usage(&v);
  printf("RESULT IMPLICIT kind=%s objects=%u last_result=%d process_growth_mib=%llu process_mib=%llu host_rss_mib=%lu\n",
         kind, made, last, (now - base) / MIB_BYTES, now / MIB_BYTES, rss_mib());
  probe_vk_close(&v);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc == 5 && !strcmp(argv[1], "fill")) {
    unsigned mib = (unsigned)atoi(argv[3]), max = (unsigned)atoi(argv[4]);
    if (!strcmp(argv[2], "icd")) {
      fill_icd(mib, max);
      return 0;
    }
    probe_vk_t v;
    probe_vk_load(&v);
    probe_vk_instance(&v);
    probe_vk_device(&v, 0, NULL, 0);
    fill_with(&v, pick(&v, argv[2]), argv[2], mib, max);
    probe_vk_close(&v);
    return 0;
  }
  if (argc == 4 && !strcmp(argv[1], "implicit")) {
    implicit(argv[2], (unsigned)atoi(argv[3]));
    return 0;
  }
  fprintf(stderr, "usage: %s fill <gdpa|gipa|gipa_gdpa|export|rtld_default|icd> <block-MiB> <max-blocks>\n"
                  "       %s implicit <query|descriptor|cmdbuf> <count>\n",
          argv[0], argv[0]);
  return 2;
}
