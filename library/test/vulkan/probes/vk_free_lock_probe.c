/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>

#include "probe_vk.h"

/* nvmlDeviceGetMemoryInfo itself takes the budget lock in the preloaded
 * library. Use the raw process enumeration inside the test window. */
static unsigned long long graphics_used(const probe_nvml_t *nvml) {
  nvmlProcessInfo_t entries[PROBE_MAX_PIDS];
  unsigned count = PROBE_MAX_PIDS;
  if (nvml->graphics(nvml->dev, &count, entries) != NVML_SUCCESS || count > PROBE_MAX_PIDS)
    DIE("cannot sample graphics process residency");
  int present;
  unsigned long long used = probe_used(entries, count, getpid(), &present);
  if (used == PROBE_NA) DIE("graphics process residency unavailable");
  return used;
}

int main(int argc, char **argv) {
  if (argc != 2) DIE("usage: %s device-lock-path", argv[0]);
  probe_vk_t vk = {0};
  probe_nvml_t nvml;
  probe_vk_load(&vk);
  probe_vk_instance(&vk);
  probe_vk_device(&vk, 0, NULL, 0);
  probe_nvml_open(&nvml, vk.gpu_uuid);

  int type = probe_vk_vram_type(&vk);
  uint32_t heap = vk.mem.memoryTypes[type].heapIndex;
  if (vk.mem.memoryHeaps[heap].size != 1536 * MIB)
    DIE("expected the active 1536 MiB Vulkan limit");
  unsigned long long base = graphics_used(&nvml);
  VkDeviceMemory memory;
  VKCHECK(probe_vk_alloc(&vk, type, 64 * MIB, NULL, &memory));
  unsigned long long allocated = graphics_used(&nvml);
  if (allocated != base + 64 * MIB) DIE("unexpected Vulkan allocation residency");

  int fd = open(argv[1], O_RDWR | O_CLOEXEC);
  struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  if (fd < 0 || fcntl(fd, F_OFD_SETLK, &lock) != 0) DIE("cannot hold the production device lock");
  vk.vkFreeMemory(vk.device, memory, NULL);
  unsigned long long held = graphics_used(&nvml);
  close(fd);
  printf("Vulkan release under device lock: base=%llu allocated=%llu held=%llu\n",
         base, allocated, held);
  if (held != base) DIE("Vulkan free did not restore residency while the lock was held");
  probe_vk_close(&vk);
  return 0;
}
