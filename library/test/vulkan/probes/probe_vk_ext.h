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

/* External-memory helpers shared by the two import probes (G0-5). */
#ifndef VK_PROBE_VK_EXT_H
#define VK_PROBE_VK_EXT_H

#include "probe_vk.h"

static const char *const k_ext_fd[] = {"VK_KHR_external_memory_fd",
                                       "VK_EXT_external_memory_dma_buf"};

static inline void probe_vk_up_external(probe_vk_t *v) {
  probe_vk_load(v);
  probe_vk_instance(v);
  probe_vk_device(v, 0, k_ext_fd, 2);
  if (v->vkGetMemoryFdKHR == NULL) DIE("no vkGetMemoryFdKHR");
}

static inline VkResult probe_vk_alloc_export(const probe_vk_t *v, uint64_t size,
                                             VkDeviceMemory *mem) {
  VkExportMemoryAllocateInfo e = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                  .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
  return probe_vk_alloc(v, (uint32_t)probe_vk_vram_type(v), size, &e, mem);
}

static inline int probe_vk_export_fd(const probe_vk_t *v, VkDeviceMemory mem) {
  VkMemoryGetFdInfoKHR gi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
                             .memory = mem,
                             .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
  int fd = -1;
  VkResult r = v->vkGetMemoryFdKHR(v->device, &gi, &fd);
  if (r != VK_SUCCESS) DIE("vkGetMemoryFdKHR = %d", r);
  return fd;
}

/* On success the implementation owns fd; on failure it is closed here. */
static inline VkResult probe_vk_import(const probe_vk_t *v, int fd, uint64_t size,
                                       VkExternalMemoryHandleTypeFlagBits type,
                                       VkDeviceMemory *mem) {
  uint32_t mt = (uint32_t)probe_vk_vram_type(v);
  if (type == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
    if (v->vkGetMemoryFdPropertiesKHR == NULL) DIE("no vkGetMemoryFdPropertiesKHR");
    VkMemoryFdPropertiesKHR props = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    VkResult pr = v->vkGetMemoryFdPropertiesKHR(v->device, type, fd, &props);
    printf("DMABUF vkGetMemoryFdPropertiesKHR=%d memoryTypeBits=0x%x\n", pr, props.memoryTypeBits);
    if (pr != VK_SUCCESS || props.memoryTypeBits == 0) {
      close(fd);
      return pr != VK_SUCCESS ? pr : VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    if (!(props.memoryTypeBits & (1u << mt))) mt = (uint32_t)__builtin_ctz(props.memoryTypeBits);
  }
  VkImportMemoryFdInfoKHR im = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
                                .handleType = type,
                                .fd = fd};
  VkResult r = probe_vk_alloc(v, mt, size, &im, mem);
  if (r != VK_SUCCESS) close(fd);
  return r;
}

#endif /* VK_PROBE_VK_EXT_H */
