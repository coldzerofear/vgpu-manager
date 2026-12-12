/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VGPU_MIGRATION_BINDING_H
#define VGPU_MIGRATION_BINDING_H

#include "include/hook.h"

typedef char vgpu_device_uuid_t[UUID_BUFFER_SIZE];

typedef struct {
  vgpu_device_uuid_t uuid;
  unsigned int nvml_index;
  nvmlDevice_t handle;
} vgpu_binding_device_t;

typedef struct {
  vgpu_binding_device_t devices[MAX_DEVICE_COUNT]; /* indexed by target config slot */
  int cuda_to_slot[MAX_DEVICE_COUNT];
  size_t cuda_count;
} vgpu_binding_t;

/* Return 0, EINVAL for an invalid target binding, or EAGAIN when the observed
 * driver view differs from the expected order. Leave output untouched on error. */
int vgpu_binding_build(const vgpu_binding_device_t devices[MAX_DEVICE_COUNT],
                       const vgpu_device_uuid_t *expected, size_t expected_count,
                       const vgpu_device_uuid_t *observed, size_t observed_count,
                       vgpu_binding_t *output);

/* Call after driver restore and unlock, against the prepared target config.
 * Collects raw driver observations without reading or mutating live index caches. */
int vgpu_binding_query(const resource_data_t *config, const vgpu_device_uuid_t *expected,
                       size_t expected_count, vgpu_binding_t *output);

#endif
