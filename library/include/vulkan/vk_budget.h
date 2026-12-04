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

/* The arithmetic of the Vulkan memory limit (design 6.4 and 6.5), free of any
 * Vulkan call and of library state, so that the tests drive it directly. */
#ifndef VGPU_VULKAN_VK_BUDGET_H
#define VGPU_VULKAN_VK_BUDGET_H

#include <stdint.h>

#include <vulkan/vulkan_core.h>

/* Every device-local heap is at most cap bytes; other heaps are left alone. */
static inline void vgpu_vk_clamp_heaps(VkPhysicalDeviceMemoryProperties *props, VkDeviceSize cap) {
  uint32_t n = props->memoryHeapCount < VK_MAX_MEMORY_HEAPS ? props->memoryHeapCount : VK_MAX_MEMORY_HEAPS;
  for (uint32_t i = 0; i < n; i++) {
    if ((props->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0 &&
        props->memoryHeaps[i].size > cap) {
      props->memoryHeaps[i].size = cap;
    }
  }
}

/* VK_EXT_memory_budget for one device-local heap (D-4): heapBudget stays the
 * driver's, heapUsage is raised so that budget - usage, what an engine takes
 * for available, is min(driver's available, cap - pod_used, never below 0).
 * Returns the new heapUsage. */
static inline VkDeviceSize vgpu_vk_budget_usage(VkDeviceSize budget, VkDeviceSize usage,
                                                uint64_t cap, uint64_t pod_used) {
  if (usage >= budget) {
    return usage; /* the driver has nothing left: nothing to lower */
  }
  VkDeviceSize driver = budget - usage;
  uint64_t ours = cap > pod_used ? cap - pod_used : 0;
  /* available <= driver <= budget, so neither subtraction wraps */
  return budget - (ours < driver ? ours : driver);
}

/* Bit i set when memory type i draws from a device-local heap -- ReBAR's
 * DEVICE_LOCAL | HOST_VISIBLE types included. Host memory types are clear. */
static inline uint32_t vgpu_vk_vram_types(const VkPhysicalDeviceMemoryProperties *props) {
  uint32_t mask = 0;
  uint32_t n = props->memoryTypeCount < VK_MAX_MEMORY_TYPES ? props->memoryTypeCount : VK_MAX_MEMORY_TYPES;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t heap = props->memoryTypes[i].heapIndex;
    if (heap < props->memoryHeapCount && heap < VK_MAX_MEMORY_HEAPS &&
        (props->memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
      mask |= 1U << i;
    }
  }
  return mask;
}

/* 1 when the allocation imports existing external memory (design 6.5.3): it
 * takes no new device memory. A structure without a usable handle -- fd -1,
 * no host pointer, handleType 0 -- is no import: the driver would refuse it,
 * and letting it through unchecked would make it a probe of the budget.
 * Exporting (VkExportMemoryAllocateInfo) is a new allocation. */
static inline int vgpu_vk_is_import(const void *next) {
  for (const VkBaseInStructure *p = next; p != NULL; p = p->pNext) {
    switch (p->sType) {
    case VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR: {
      const VkImportMemoryFdInfoKHR *fd = (const VkImportMemoryFdInfoKHR *)p;
      if (fd->fd >= 0 && fd->handleType != 0) {
        return 1;
      }
      break;
    }
    case VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT: {
      const VkImportMemoryHostPointerInfoEXT *host = (const VkImportMemoryHostPointerInfoEXT *)p;
      if (host->pHostPointer != NULL && host->handleType != 0) {
        return 1;
      }
      break;
    }
    /* other platforms' imports: never seen on Linux, accepted defensively --
     * a driver here rejects them without allocating */
    case VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR:
    case VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_NV:
    case VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID:
    case VK_STRUCTURE_TYPE_IMPORT_MEMORY_ZIRCON_HANDLE_INFO_FUCHSIA:
      return 1;
    default:
      break;
    }
  }
  return 0;
}

/* The external handle types an fd can be taken of (vkGetMemoryFdKHR). */
#define VGPU_VK_FD_HANDLE_TYPES \
  (VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT | VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)

/* 1 when the allocation is made exportable as an fd: its memory may outlive
 * it as an orphan (docs/library_orphan_export_accounting_design.md). */
static inline int vgpu_vk_exportable_fd(const void *next) {
  for (const VkBaseInStructure *p = next; p != NULL; p = p->pNext) {
    if (p->sType == VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO &&
        (((const VkExportMemoryAllocateInfo *)p)->handleTypes & VGPU_VK_FD_HANDLE_TYPES) != 0) {
      return 1;
    }
  }
  return 0;
}

/* 1 when used + size would exceed cap, without wrapping. */
static inline int vgpu_vk_over_limit(uint64_t used, uint64_t size, uint64_t cap) {
  return size > cap || used > cap - size;
}

#endif /* VGPU_VULKAN_VK_BUDGET_H */
