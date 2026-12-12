/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <string.h>

#include "include/migration_binding.h"

int vgpu_binding_build(const vgpu_binding_device_t devices[MAX_DEVICE_COUNT],
                       const vgpu_device_uuid_t *expected, size_t expected_count,
                       const vgpu_device_uuid_t *observed, size_t observed_count,
                       vgpu_binding_t *output) {
  if (!devices || !output || (expected_count && !expected) ||
      (observed_count && !observed) || expected_count > MAX_DEVICE_COUNT ||
      observed_count > MAX_DEVICE_COUNT) return EINVAL;

  vgpu_binding_t binding = {.cuda_count = expected_count};
  memcpy(binding.devices, devices, sizeof(binding.devices));
  for (int slot = 0; slot < MAX_DEVICE_COUNT; slot++) {
    binding.cuda_to_slot[slot] = -1;
    const vgpu_binding_device_t *device = &devices[slot];
    if (!device->uuid[0]) continue;
    if (!memchr(device->uuid, '\0', sizeof(device->uuid)) || !device->handle) return EINVAL;
    for (int other = 0; other < slot; other++) {
      if (!devices[other].uuid[0]) continue;
      if (strcmp(device->uuid, devices[other].uuid) == 0 ||
          device->nvml_index == devices[other].nvml_index ||
          device->handle == devices[other].handle) return EINVAL;
    }
  }

  for (size_t ordinal = 0; ordinal < expected_count; ordinal++) {
    if (!expected[ordinal][0] || !memchr(expected[ordinal], '\0', UUID_BUFFER_SIZE)) return EINVAL;
    int slot = 0;
    for (; slot < MAX_DEVICE_COUNT; slot++) {
      if (strcmp(devices[slot].uuid, expected[ordinal]) == 0) break;
    }
    if (slot == MAX_DEVICE_COUNT) return EINVAL;
    for (size_t previous = 0; previous < ordinal; previous++) {
      if (binding.cuda_to_slot[previous] == slot) return EINVAL;
    }
    binding.cuda_to_slot[ordinal] = slot;
  }

  if (observed_count != expected_count) return EAGAIN;
  for (size_t ordinal = 0; ordinal < observed_count; ordinal++) {
    if (strncmp(expected[ordinal], observed[ordinal], UUID_BUFFER_SIZE) != 0) return EAGAIN;
  }
  *output = binding;
  return 0;
}
