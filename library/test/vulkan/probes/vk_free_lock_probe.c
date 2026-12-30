/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>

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

typedef struct {
  const probe_vk_t *vk;
  VkDeviceMemory memory;
  pthread_barrier_t start;
} release_operation_t;

static void *run_release(void *arg) {
  release_operation_t *op = arg;
  pthread_barrier_wait(&op->start);
  op->vk->vkFreeMemory(op->vk->device, op->memory, NULL);
  return NULL;
}

static int mixed_peer(probe_vk_t *vk, const probe_nvml_t *nvml, int type) {
  unsigned long long base = graphics_used(nvml);
  VkDeviceMemory held;
  VKCHECK(probe_vk_alloc(vk, type, 16 * MIB, NULL, &held));
  if (graphics_used(nvml) != base + 16 * MIB) DIE("unexpected Vulkan peer growth");
  puts("mixed: ready");
  fflush(stdout);
  char line[64];
  while (fgets(line, sizeof(line), stdin)) {
    unsigned long long requested;
    if (sscanf(line, "deny %llu", &requested) == 1) {
      VkDeviceMemory rejected = VK_NULL_HANDLE;
      VkResult result = probe_vk_alloc(vk, type, requested, NULL, &rejected);
      if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY || rejected != VK_NULL_HANDLE)
        DIE("Vulkan allocation ignored the CUDA reservation");
      puts("mixed: rejected");
    } else if (!strcmp(line, "free\n") && held != VK_NULL_HANDLE) {
      puts("mixed: entering release");
      fflush(stdout);
      vk->vkFreeMemory(vk->device, held, NULL);
      held = VK_NULL_HANDLE;
      if (graphics_used(nvml) != base) DIE("Vulkan peer did not release its memory");
      puts("mixed: released");
    } else if (!strcmp(line, "next\n") && held == VK_NULL_HANDLE) {
      return 0;
    } else {
      DIE("unexpected mixed peer command");
    }
    fflush(stdout);
  }
  return 1;
}

int main(int argc, char **argv) {
  if (argc < 2 || argc > 3 || (argc == 3 && strcmp(argv[2], "wait") && strcmp(argv[2], "mixed")))
    DIE("usage: %s device-lock-path [wait|mixed]", argv[0]);
  int wait_for_unlock = argc == 3 && !strcmp(argv[2], "wait");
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
  if (argc == 3 && !strcmp(argv[2], "mixed")) {
    int result = mixed_peer(&vk, &nvml, type);
    probe_vk_close(&vk);
    return result;
  }
  unsigned long long base = graphics_used(&nvml);
  VkDeviceSize bytes = (getenv("VGPU_PROBE_HEAP_PEER_MATCH") ? 514 : 64) * MIB;
  VkDeviceMemory memory;
  VKCHECK(probe_vk_alloc(&vk, type, bytes, NULL, &memory));
  unsigned long long allocated = graphics_used(&nvml);
  if (allocated != base + bytes) DIE("unexpected Vulkan allocation residency");

  int fd = open(argv[1], O_RDWR | O_CLOEXEC);
  struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  if (fd < 0 || fcntl(fd, F_OFD_SETLK, &lock) != 0) DIE("cannot hold the production device lock");
  /* Vulkan defines a null memory handle as a no-op. It must not enter a wait. */
  vk.vkFreeMemory(vk.device, VK_NULL_HANDLE, NULL);
  release_operation_t op = {.vk = &vk, .memory = memory};
  pthread_t thread;
  if (pthread_barrier_init(&op.start, NULL, 2) || pthread_create(&thread, NULL, run_release, &op))
    DIE("cannot start release worker");
  pthread_barrier_wait(&op.start);
  struct timespec deadline;
  if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) DIE("cannot read clock");
  deadline.tv_nsec += 200000000;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec++;
    deadline.tv_nsec -= 1000000000L;
  }
  int joined = pthread_timedjoin_np(thread, NULL, &deadline);
  unsigned long long held = graphics_used(&nvml);
  close(fd);
  if (joined != 0 && pthread_join(thread, NULL) != 0) DIE("cannot join release worker");
  pthread_barrier_destroy(&op.start);
  unsigned long long after = graphics_used(&nvml);
  printf("Vulkan release under device lock: base=%llu allocated=%llu held=%llu released=%llu joined=%d\n",
         base, allocated, held, after, joined == 0);
  if ((wait_for_unlock ? joined != ETIMEDOUT || held != allocated : joined != 0 || held != base) ||
      after != base) DIE("unexpected Vulkan release completion or residency at the lock boundary");
  probe_vk_close(&vk);
  return 0;
}
