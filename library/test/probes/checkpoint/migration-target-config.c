/*
 * Copyright (c) 2024, vgpu-manager Authors. All Rights Reserved.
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

/* Modify a disposable copy of a vGPU configuration for migration experiments. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "include/hook.h"

static int create_config(int argc, char **argv) {
  resource_data_t config = {
    .magic = CONFIG_MAGIC,
    .layout_version = CONFIG_LAYOUT_VERSION,
    .region_size = sizeof(resource_data_t),
    .device_count = MAX_DEVICE_COUNT,
    .compatibility_mode = CGROUPV2_COMPATIBILITY_MODE,
  };
  if (argc < 7 || (argc - 4) % 3 != 0 || strlen(argv[3]) >= sizeof(config.pod_uid)) return 2;
  strcpy(config.pod_uid, argv[3]);
  int core_limit = 0;
  const char *cores = getenv("VGPU_MIGRATION_PROBE_CORE_LIMIT");
  if (cores) {
    char *end;
    const long value = strtol(cores, &end, 10);
    if (end == cores || *end || value < 1 || value > 100) return 2;
    core_limit = (int)value;
  }
  for (int i = 4; i < argc; i += 3) {
    char *end;
    long slot = strtol(argv[i], &end, 10);
    if (end == argv[i] || *end || slot < 0 || slot >= MAX_DEVICE_COUNT || config.devices[slot].activate) return 2;
    unsigned long memory_mib = strtoul(argv[i + 2], &end, 10);
    if (end == argv[i + 2] || *end || !memory_mib || memory_mib > UINT32_MAX ||
        strlen(argv[i + 1]) != 40 || strncmp(argv[i + 1], "GPU-", 4)) return 2;
    device_t *device = &config.devices[slot];
    strcpy(device->uuid, argv[i + 1]);
    device->activate = 1;
    device->memory_limit = 1;
    device->total_memory = device->real_memory = (uint64_t)memory_mib << 20;
    if (core_limit) {
      device->core_limit = device->hard_limit = 1;
      device->hard_core = device->soft_core = core_limit;
    }
  }
  int fd = open(argv[1], O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) return 2;
  int ok = ftruncate(fd, CONFIG_FILE_SIZE) == 0 && pwrite(fd, &config, sizeof(config), 0) == sizeof(config);
  return close(fd) == 0 && ok ? 0 : 2;
}

static int seed_ledger(const char *path, int pid, size_t bytes) {
  if (pid <= 0 || bytes == 0) return 2;
  FILE *file = fopen(path, "r+b");
  if (file == NULL) return 2;
  struct flock lock = {
    .l_type = F_WRLCK,
    .l_whence = SEEK_SET,
    .l_start = offsetof(device_vmemory_t, devices[0].lock_byte),
    .l_len = 1,
  };
  if (fcntl(fileno(file), F_OFD_SETLKW, &lock) != 0) return 2;
  uint32_t header[4];
  if (fread(header, sizeof(header), 1, file) != 1 ||
      header[0] != VMEM_NODE_MAGIC || header[1] != VMEM_NODE_LAYOUT_VERSION ||
      header[2] != sizeof(device_vmemory_t) || header[3] != MAX_DEVICE_COUNT) return 2;
  const long offset = offsetof(device_vmemory_t, devices[0]);
  device_vmem_used_t entry;
  if (fseek(file, offset, SEEK_SET) != 0 || fread(&entry, sizeof(entry), 1, file) != 1 ||
      entry.processes_size != 0) return 2;
  entry.processes[0] = (process_used_t){.pid = pid, .used = bytes};
  entry.processes_size = 1;
  if (fseek(file, offset, SEEK_SET) != 0 || fwrite(&entry, sizeof(entry), 1, file) != 1) return 2;
  return fclose(file) == 0 ? 0 : 2;
}

static int print_sm_state(const char *path) {
  sm_node_region_t region;
  FILE *file = fopen(path, "rb");
  if (!file) return 2;
  int ok = fread(&region, sizeof(region), 1, file) == 1;
  fclose(file);
  if (!ok || region.magic != SM_NODE_MAGIC || region.device_count != MAX_DEVICE_COUNT) return 2;
  for (int slot = 0; slot < 4; slot++) {
    const sm_node_dev_t *device = &region.devices[slot];
    printf("sm slot=%d tokens=%lld refill_ns=%lld sample_ns=%lld\n", slot,
           (long long)device->cur_cuda_cores, (long long)device->last_refill_ns,
           (long long)device->sample_published_ns);
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc >= 3 && strcmp(argv[2], "create") == 0) return create_config(argc, argv);
  if (argc == 3 && strcmp(argv[2], "sm-state") == 0) return print_sm_state(argv[1]);
  if (argc == 5 && strcmp(argv[2], "ledger") == 0) {
    return seed_ledger(argv[1], atoi(argv[3]), (size_t)strtoull(argv[4], NULL, 10));
  }
  if (argc != 3) return 2;
  FILE *file = fopen(argv[1], "r+b");
  resource_data_t config;
  if (file == NULL || fread(&config, sizeof(config), 1, file) != 1) return 2;
  if (config.magic != CONFIG_MAGIC || config.layout_version != CONFIG_LAYOUT_VERSION ||
      config.region_size != sizeof(config) || config.device_count != MAX_DEVICE_COUNT) return 2;

  int slot = -1;
  for (int i = 0; i < MAX_DEVICE_COUNT; i++) {
    if (!config.devices[i].activate) continue;
    if (slot >= 0) return 2;
    slot = i;
  }
  if (slot < 0 || !config.devices[slot].memory_limit) return 2;

  if (strcmp(argv[2], "slot") == 0 || strcmp(argv[2], "slot-no-marker") == 0) {
    int next = (slot + 1) % MAX_DEVICE_COUNT;
    config.devices[next] = config.devices[slot];
    memset(&config.devices[slot], 0, sizeof(device_t));
    /* The experimental library uses this byte to invalidate its index maps. */
    config._hdr_reserved[0] = strcmp(argv[2], "slot") == 0;
    printf("device slot %d -> %d\n", slot, next);
  } else if (strcmp(argv[2], "client") == 0) {
    config.compatibility_mode = CLIENT_COMPATIBILITY_MODE;
    printf("client PID attribution, slot %d\n", slot);
  } else {
    return 2;
  }
  if (fseek(file, 0, SEEK_SET) != 0 || fwrite(&config, sizeof(config), 1, file) != 1) return 2;
  return fclose(file) == 0 ? 0 : 2;
}
