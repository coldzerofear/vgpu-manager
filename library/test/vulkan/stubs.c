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

/* The library services the Vulkan layer calls, for the tests that link the layer
 * sources instead of the library. They record what happened so a test can check
 * the order; the real ones need a driver. */
#include <dlfcn.h>

#include "include/hook.h"
#include "include/metrics.h"

#include "stubs.h"

stub_state_t g_stub;

void stub_reset(void) {
  memset(&g_stub, 0, sizeof(g_stub));
  g_stub.vulkan_memory_limit = 1;
  g_stub.vulkan_core_limit = 1;
}

int vulkan_memory_limit_configured(void) { return g_stub.vulkan_memory_limit; }
int vulkan_core_limit_configured(void) { return g_stub.vulkan_core_limit; }

void load_necessary_data(void) { g_stub.load_calls++; }
void init_devices_mapping(void) { g_stub.mapping_calls++; }

/* Like the real one: only activated slots, and the result untouched when the
 * UUID is in none. */
void get_host_device_index_by_uuid(char *uuid, int *host_index) {
  g_stub.uuid_lookups++;
  snprintf(g_stub.last_uuid, sizeof(g_stub.last_uuid), "%s", uuid);
  for (int i = 0; i < STUB_SLOTS; i++) {
    if (g_stub.slot_active[i] && strcmp(g_stub.slot_uuid[i], uuid) == 0) {
      *host_index = i;
      return;
    }
  }
}

device_t get_device_snapshot(int host_index) {
  device_t d;
  memset(&d, 0, sizeof(d));
  if (host_index >= 0 && host_index < STUB_SLOTS) {
    snprintf(d.uuid, sizeof(d.uuid), "%s", g_stub.slot_uuid[host_index]);
    d.activate = g_stub.slot_active[host_index];
    d.memory_limit = g_stub.memory_limit[host_index];
    d.memory_oversold = g_stub.memory_oversold[host_index];
    d.total_memory = g_stub.total_memory[host_index];
    d.real_memory = g_stub.real_memory[host_index];
    d.core_limit = g_stub.core_limit[host_index];
  }
  return d;
}

int get_used_gpu_memory_by_host_index(int host_index, size_t *used) {
  g_stub.used_calls++;
  *used = 0;
  if (g_stub.used_fails || host_index < 0 || host_index >= STUB_SLOTS) {
    return -1;
  }
  *used = g_stub.pod_used[host_index];
  return 0;
}

int get_used_gpu_memory_and_self_by_host_index(int host_index, size_t *used, size_t *self_used) {
  *self_used = 0;
  int r = get_used_gpu_memory_by_host_index(host_index, used);
  if (r == 0) {
    *self_used = g_stub.pod_self[host_index];
  }
  return r;
}

int sample_gpu_budget_usage(int host_index, nvmlDevice_t device, size_t *used, size_t *self_used) {
  (void)device;
  return (self_used ? get_used_gpu_memory_and_self_by_host_index(host_index, used, self_used)
                    : get_used_gpu_memory_by_host_index(host_index, used)) == 0;
}

int lock_gpu_device(gpu_device_lock_t *lock, int host_index) {
  if (g_stub.lock_calls < 8) {
    g_stub.lock_order[g_stub.lock_calls] = host_index;
  }
  g_stub.lock_calls++;
  if (g_stub.lock_fails) return -1;
  lock->fd = 100 + host_index;
  return lock->fd;
}

int orphan_track(int kind, uint64_t object, uint32_t host_index, uint64_t bytes) {
  g_stub.track_calls++;
  g_stub.track_kind = kind;
  g_stub.track_object = object;
  g_stub.track_host = (int)host_index;
  g_stub.track_bytes = bytes;
  return 0;
}

int orphan_track_exported(int kind, uint64_t object, int fd) {
  (void)kind;
  g_stub.exported_calls++;
  g_stub.exported_object = object;
  g_stub.exported_fd = fd;
  return 0;
}

/* Watches as orphan_track_exported does; the real one also closes a refused fd. */
int orphan_export_refused(int kind, uint64_t object, int fd) {
  (void)orphan_track_exported(kind, object, fd);
  return g_stub.refuse_export;
}

void orphan_track_released(int kind, uint64_t object) {
  (void)kind;
  g_stub.released_calls++;
  g_stub.released_object = object;
  if (g_stub.on_released != NULL) {
    g_stub.on_released();
  }
}

void metrics_record_oom(int host_index, metrics_oom_reason_t reason) {
  g_stub.oom_calls++;
  g_stub.oom_host = host_index;
  g_stub.oom_reason = reason;
}

void get_used_gpu_virt_memory(void *arg, int host_index) {
  g_stub.vmem_calls++;
  *(size_t *)arg = host_index >= 0 && host_index < STUB_SLOTS ? g_stub.vmem_used[host_index] : 0;
}

void check_cleanup_vmem_nodes_by_device(int host_index) {
  g_stub.cleanup_calls++;
  if (host_index >= 0 && host_index < STUB_SLOTS) {
    g_stub.vmem_used[host_index] = g_stub.vmem_after_cleanup[host_index];
  }
}

void unlock_gpu_device(gpu_device_lock_t *lock) {
  lock->fd = -1;
  g_stub.unlock_calls++;
}

/* The real one starts the SM watcher; here it records the geometry it got and
 * answers whether the slot limits cores. */
int vgpu_sm_attach_host(int host_index, int sm_count, int threads_per_sm) {
  g_stub.attach_calls++;
  g_stub.attach_host = host_index;
  g_stub.attach_sm_count = sm_count;
  g_stub.attach_threads_per_sm = threads_per_sm;
  return !g_stub.attach_fails && host_index >= 0 && host_index < STUB_SLOTS &&
         g_stub.core_limit[host_index];
}

/* The real one charges the submit to the bucket and may wait; here it counts. */
void vgpu_sm_vk_submit(int host_index) {
  g_stub.charge_calls++;
  g_stub.charge_host = host_index;
}

static VKAPI_ATTR VkResult VKAPI_CALL stub_loader_extensions(const char *layer, uint32_t *count,
                                                            VkExtensionProperties *props) {
  (void)layer;
  g_stub.loader_enumerations++;
  uint32_t n = g_stub.loader_has_extcaps ? 2 : 1;
  if (props == NULL) {
    *count = n;
    return VK_SUCCESS;
  }
  memset(props, 0, sizeof(*props) * (*count < n ? *count : n));
  const char *names[2] = {"VK_KHR_surface", "VK_KHR_external_memory_capabilities"};
  for (uint32_t i = 0; i < *count && i < n; i++) {
    strcpy(props[i].extensionName, names[i]);
  }
  return *count < n ? VK_INCOMPLETE : VK_SUCCESS;
}

static void *stub_dlsym(void *handle, const char *name) {
  if (g_stub.real_dlsym) {
    return dlsym(handle, name);
  }
  if (handle == RTLD_DEFAULT && !g_stub.no_loader &&
      strcmp(name, "vkEnumerateInstanceExtensionProperties") == 0) {
    return (void *)stub_loader_extensions;
  }
  return NULL;
}

fp_dlsym get_real_dlsym(void) { return stub_dlsym; }
