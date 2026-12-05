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

/* Device memory allocation under the container's limit (design 6.5). */
#include <string.h>

#include "include/hook.h" /* get_used_gpu_memory_by_host_index, the vmem figures, LOGGER */
#include "include/metrics.h"
#include "include/orphan.h"
#include "include/vulkan/hooks_alloc.h"
#include "include/vulkan/hooks_memory.h"
#include "include/vulkan/layer.h"
#include "include/vulkan/physdev.h"
#include "include/vulkan/vk_budget.h"

/* lock.c */
extern int lock_gpu_device(int host_index);
extern void unlock_gpu_device(int fd);

typedef struct {
  int host_index;
  uint64_t cap;   /* the physical slice, vgpu_vk_memory_cap() */
  uint64_t total; /* the container's virtual total, total_memory */
  int lock_fd;
} limited_t;

/* The members of d under a limit, ascending and distinct by host index: the
 * order the device locks are taken in, so that two allocations over
 * overlapping groups cannot deadlock. -1 when a member is NVIDIA but could not
 * be identified (C-5: refused); otherwise the number of entries. */
static int limited_members(const vgpu_vk_device_t *d, limited_t out[VGPU_VK_MAX_MEMBERS]) {
  int n = 0;
  for (uint32_t i = 0; i < d->member_count && i < VGPU_VK_MAX_MEMBERS; i++) {
    int host_index = vgpu_vk_physdev_host_index(d->members[i]);
    if (host_index == VGPU_VK_UNRESOLVED) {
      LOGGER(ERROR, "vkAllocateMemory: physical device %p could not be identified, refused",
             (void *)d->members[i]);
      return -1;
    }
    uint64_t cap = vgpu_vk_memory_cap(host_index);
    if (cap == 0) {
      continue;
    }
    int at = n;
    while (at > 0 && out[at - 1].host_index > host_index) {
      at--;
    }
    if (at > 0 && out[at - 1].host_index == host_index) {
      continue;
    }
    memmove(&out[at + 1], &out[at], (size_t)(n - at) * sizeof(out[0]));
    out[at] = (limited_t){.host_index = host_index,
                          .cap = cap,
                          .total = get_device_snapshot(host_index).total_memory,
                          .lock_fd = -1};
    n++;
  }
  return n;
}

/* used + vmem + size over the container's virtual total -- the check every
 * CUDA allocation passes (prepare_allocation in cuda_hook.c), including its
 * second look after the vmem entries of dead processes are cleaned, when the
 * vmem alone stands in the way. */
static int over_total(const limited_t *m, size_t used, VkDeviceSize size) {
  size_t vmem = 0;
  get_used_gpu_virt_memory(&vmem, m->host_index);
  if (!vgpu_vk_over_limit(used, size, m->total) && !vgpu_vk_over_limit(vmem, used + size, m->total)) {
    return 0;
  }
  if (vmem > 0 && !vgpu_vk_over_limit(used, size, m->total)) {
    check_cleanup_vmem_nodes_by_device(m->host_index);
    vmem = 0;
    get_used_gpu_virt_memory(&vmem, m->host_index);
    if (!vgpu_vk_over_limit(vmem, used + size, m->total)) {
      return 0;
    }
  }
  LOGGER(VERBOSE, "vkAllocateMemory: host device %d out of memory: used %zu + vmem %zu + %llu > total %llu",
         m->host_index, used, vmem, (unsigned long long)size, (unsigned long long)m->total);
  return 1;
}

/* Every member under the limit, with the locks held: the virtual total as
 * on the CUDA path (D-5), and the physical slice, since Vulkan memory cannot
 * be paged out to managed memory the way an oversold CUDA allocation is. */
static VkResult check_members(limited_t *m, int n, VkDeviceSize size) {
  for (int i = 0; i < n; i++) {
    size_t used = 0;
    if (get_used_gpu_memory_by_host_index(m[i].host_index, &used) != 0) {
      LOGGER(ERROR, "vkAllocateMemory: usage of host device %d unknown, %llu bytes refused",
             m[i].host_index, (unsigned long long)size);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (over_total(&m[i], used, size)) {
      metrics_record_oom(m[i].host_index, METRICS_OOM_TOTAL_LIMIT);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    /* over the slice alone: CUDA would page it to managed memory and has
     * no OOM reason of its own for it, so it is recorded as TOTAL_LIMIT too */
    if (vgpu_vk_over_limit(used, size, m[i].cap)) {
      LOGGER(VERBOSE, "vkAllocateMemory: host device %d out of memory: used %zu + %llu > %llu",
             m[i].host_index, used, (unsigned long long)size, (unsigned long long)m[i].cap);
      metrics_record_oom(m[i].host_index, METRICS_OOM_TOTAL_LIMIT);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    LOGGER(DETAIL, "vkAllocateMemory: host device %d used %zu + %llu <= %llu", m[i].host_index, used,
           (unsigned long long)size, (unsigned long long)m[i].cap);
  }
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_vk_AllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
                                                      const VkAllocationCallbacks *allocator,
                                                      VkDeviceMemory *memory) {
  vgpu_vk_device_t d;
  if (!vgpu_vk_device_find(device, &d) || d.next_allocate == NULL) {
    LOGGER(ERROR, "vkAllocateMemory: unknown device %p", (void *)device);
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  /* invalid calls are the driver's to reject; host memory is not ours */
  if (info == NULL || memory == NULL || vgpu_vk_disabled() || info->memoryTypeIndex >= 32 ||
      (d.vram_types & (1U << info->memoryTypeIndex)) == 0) {
    return d.next_allocate(device, info, allocator, memory);
  }
  if (vgpu_vk_is_import(info->pNext)) {
    LOGGER(DETAIL, "vkAllocateMemory: import of %llu bytes, no new device memory",
           (unsigned long long)info->allocationSize);
    return d.next_allocate(device, info, allocator, memory);
  }
  limited_t m[VGPU_VK_MAX_MEMBERS];
  int n = limited_members(&d, m);
  if (n < 0) {
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
  }
  VkResult result;
  if (n == 0) {
    result = d.next_allocate(device, info, allocator, memory);
  } else {
    /* held across the driver call, so that no other allocation of the
     * container checks against a usage this one is about to change. As on
     * the CUDA path, a lock that cannot be had is logged by lock_gpu_device
     * and the check goes on without it. */
    for (int i = 0; i < n; i++) {
      m[i].lock_fd = lock_gpu_device(m[i].host_index);
    }
    result = check_members(m, n, info->allocationSize);
    if (result == VK_SUCCESS) {
      result = d.next_allocate(device, info, allocator, memory);
    }
    for (int i = n - 1; i >= 0; i--) {
      unlock_gpu_device(m[i].lock_fd);
    }
  }
  /* Exportable device memory of the container: remembered, so that an fd
   * taken of it can be watched and its release can turn the live fds into
   * orphans. Charged to the first member of the device group. Only where a
   * memory limit applies: elsewhere no orphan could get past one, and the
   * exports need not depend on the registry. */
  int host_index = d.member_count > 0 ? vgpu_vk_physdev_host_index(d.members[0]) : -1;
  if (result == VK_SUCCESS && host_index >= 0 && get_device_snapshot(host_index).memory_limit &&
      vgpu_vk_exportable_fd(info->pNext)) {
    (void)orphan_track(ORPHAN_KIND_VULKAN, (uint64_t)(uintptr_t)*memory, (uint32_t)host_index,
                       info->allocationSize);
  }
  return result;
}

VKAPI_ATTR VkResult VKAPI_CALL vgpu_vk_GetMemoryFdKHR(VkDevice device, const VkMemoryGetFdInfoKHR *info,
                                                      int *fd) {
  vgpu_vk_device_t d;
  if (!vgpu_vk_device_find(device, &d) || d.next_get_memory_fd == NULL) {
    LOGGER(ERROR, "vkGetMemoryFdKHR: unknown device %p", (void *)device);
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkResult result = d.next_get_memory_fd(device, info, fd);
  /* an export of tracked memory that cannot be watched is refused, its fd
   * closed by the tracker (R-2) */
  if (result == VK_SUCCESS && info != NULL && fd != NULL &&
      (info->handleType & VGPU_VK_FD_HANDLE_TYPES) != 0 &&
      orphan_export_refused(ORPHAN_KIND_VULKAN, (uint64_t)(uintptr_t)info->memory, *fd)) {
    *fd = -1;
    result = VK_ERROR_OUT_OF_HOST_MEMORY;
  }
  return result;
}

VKAPI_ATTR void VKAPI_CALL vgpu_vk_FreeMemory(VkDevice device, VkDeviceMemory memory,
                                              const VkAllocationCallbacks *allocator) {
  vgpu_vk_device_t d;
  if (!vgpu_vk_device_find(device, &d) || d.next_free == NULL) {
    LOGGER(ERROR, "vkFreeMemory: unknown device %p", (void *)device);
    return;
  }
  /* Reported before the driver frees it, as cuMemRelease does: the other
   * order leaves a moment in which the memory is off the process (NVML) and
   * not yet an orphan, and an allocation checked then misses it. Early, it
   * is counted twice for a moment, which the unattributed cap bounds. */
  if (memory != VK_NULL_HANDLE) {
    orphan_track_released(ORPHAN_KIND_VULKAN, (uint64_t)(uintptr_t)memory);
  }
  d.next_free(device, memory, allocator);
}
