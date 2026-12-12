/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <stdio.h>

#include "include/migration_binding.h"

#define REQUIRE(condition) do {                                    \
  if (!(condition)) {                                              \
    fprintf(stderr, "line %d: %s failed\n", __LINE__, #condition);   \
    return 1;                                                       \
  }                                                                \
} while (0)

int main(void) {
  vgpu_binding_device_t devices[MAX_DEVICE_COUNT] = {
    [3] = {.uuid = "GPU-A", .nvml_index = 28, .handle = (nvmlDevice_t)(uintptr_t)1},
    [8] = {.uuid = "GPU-B", .nvml_index = 6, .handle = (nvmlDevice_t)(uintptr_t)2},
  };
  const vgpu_device_uuid_t expected[] = {"GPU-B", "GPU-A"};
  const vgpu_device_uuid_t stale[] = {"GPU-A", "GPU-B"};
  vgpu_binding_t binding = {.cuda_count = 42};

  puts("stale but individually authorized devices cannot publish a binding");
  REQUIRE(vgpu_binding_build(devices, expected, 2, stale, 2, &binding) == EAGAIN);
  REQUIRE(binding.cuda_count == 42);
  REQUIRE(vgpu_binding_build(devices, expected, 2, expected, 1, &binding) == EAGAIN);
  REQUIRE(binding.cuda_count == 42);

  puts("ordinals resolve independently of sparse NVML indices and config slots");
  REQUIRE(vgpu_binding_build(devices, expected, 2, expected, 2, &binding) == 0);
  REQUIRE(binding.cuda_count == 2 && binding.cuda_to_slot[0] == 8 && binding.cuda_to_slot[1] == 3);
  REQUIRE(binding.devices[binding.cuda_to_slot[0]].nvml_index == 6);
  REQUIRE(binding.devices[binding.cuda_to_slot[1]].nvml_index == 28);
  REQUIRE(binding.cuda_to_slot[2] == -1);

  puts("each process has its own CUDA view, including NVML-only processes");
  REQUIRE(vgpu_binding_build(devices, stale, 1, stale, 1, &binding) == 0);
  REQUIRE(binding.cuda_count == 1 && binding.cuda_to_slot[0] == 3 && binding.cuda_to_slot[1] == -1);
  REQUIRE(vgpu_binding_build(devices, NULL, 0, NULL, 0, &binding) == 0);
  REQUIRE(binding.cuda_count == 0 && binding.devices[8].nvml_index == 6);

  puts("invalid target plans cannot replace the active binding");
  const vgpu_device_uuid_t duplicate[] = {"GPU-A", "GPU-A"};
  const vgpu_device_uuid_t absent[] = {"GPU-C"};
  REQUIRE(vgpu_binding_build(devices, duplicate, 2, duplicate, 2, &binding) == EINVAL);
  REQUIRE(vgpu_binding_build(devices, absent, 1, absent, 1, &binding) == EINVAL);
  devices[8].nvml_index = devices[3].nvml_index;
  REQUIRE(vgpu_binding_build(devices, expected, 2, expected, 2, &binding) == EINVAL);
  REQUIRE(binding.cuda_count == 0 && binding.devices[8].nvml_index == 6);
  return 0;
}
