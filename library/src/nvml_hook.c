/*
Copyright 2024-2026 coldzerofear

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    https://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

#include <assert.h>

#include "include/hook.h"
#include "include/nvml-helper.h"

extern entry_t nvml_library_entry[];
extern resource_data_t* g_vgpu_config;

extern int get_nvml_device_index_by_host_index(int host_index);

nvmlReturn_t nvmlInit(void);
nvmlReturn_t nvmlInit_v2(void);
nvmlReturn_t nvmlInitWithFlags(unsigned int flags);
nvmlReturn_t nvmlDeviceGetMemoryInfo(nvmlDevice_t device, nvmlMemory_t *memory);
nvmlReturn_t nvmlDeviceGetMemoryInfo_v2(nvmlDevice_t device, nvmlMemory_v2_t *memory);
nvmlReturn_t nvmlDeviceSetComputeMode(nvmlDevice_t device, nvmlComputeMode_t mode);
nvmlReturn_t nvmlDeviceGetPersistenceMode(nvmlDevice_t device, nvmlEnableState_t *mode);
nvmlReturn_t nvmlDeviceGetCount(unsigned int *deviceCount);
nvmlReturn_t nvmlDeviceGetCount_v2(unsigned int *deviceCount);
nvmlReturn_t nvmlDeviceGetHandleByIndex(unsigned int index, nvmlDevice_t *device);
nvmlReturn_t nvmlDeviceGetHandleByIndex_v2(unsigned int index, nvmlDevice_t *device);
nvmlReturn_t nvmlDeviceGetHandleByUUID(const char *uuid, nvmlDevice_t *device);
nvmlReturn_t nvmlDeviceGetHandleByPciBusId(const char *pciBusId, nvmlDevice_t *device);
nvmlReturn_t nvmlDeviceGetHandleByPciBusId_v2(const char *pciBusId, nvmlDevice_t *device);
nvmlReturn_t nvmlDeviceGetIndex(nvmlDevice_t device, unsigned int *index);
nvmlReturn_t nvmlDeviceGetHandleBySerial(const char *serial, nvmlDevice_t *device);

entry_t nvml_hooks_entry[] = {
    {.name = "nvmlInit", .fn_ptr = nvmlInit},
    {.name = "nvmlInit_v2", .fn_ptr = nvmlInit_v2},
    {.name = "nvmlInitWithFlags", .fn_ptr = nvmlInitWithFlags},
    {.name = "nvmlDeviceGetMemoryInfo", .fn_ptr = nvmlDeviceGetMemoryInfo},
    {.name = "nvmlDeviceGetMemoryInfo_v2", .fn_ptr = nvmlDeviceGetMemoryInfo_v2},
    {.name = "nvmlDeviceSetComputeMode", .fn_ptr = nvmlDeviceSetComputeMode},
    {.name = "nvmlDeviceGetPersistenceMode", .fn_ptr = nvmlDeviceGetPersistenceMode},
    {.name = "nvmlDeviceGetCount", .fn_ptr = nvmlDeviceGetCount},
    {.name = "nvmlDeviceGetCount_v2", .fn_ptr = nvmlDeviceGetCount_v2},
    {.name = "nvmlDeviceGetHandleByIndex", .fn_ptr = nvmlDeviceGetHandleByIndex},
    {.name = "nvmlDeviceGetHandleByIndex_v2", .fn_ptr = nvmlDeviceGetHandleByIndex_v2},
    {.name = "nvmlDeviceGetHandleByUUID", .fn_ptr = nvmlDeviceGetHandleByUUID},
    {.name = "nvmlDeviceGetHandleByPciBusId", .fn_ptr = nvmlDeviceGetHandleByPciBusId},
    {.name = "nvmlDeviceGetHandleByPciBusId_v2", .fn_ptr = nvmlDeviceGetHandleByPciBusId_v2},
    {.name = "nvmlDeviceGetIndex", .fn_ptr = nvmlDeviceGetIndex},
    {.name = "nvmlDeviceGetHandleBySerial", .fn_ptr = nvmlDeviceGetHandleBySerial},
};

const int nvml_hook_nums = sizeof(nvml_hooks_entry) / sizeof(nvml_hooks_entry[0]);

nvmlReturn_t nvmlInitWithFlags(unsigned int flags) {
  load_necessary_data();
  return NVML_ENTRY_CHECK(nvml_library_entry, nvmlInitWithFlags, flags);
}

nvmlReturn_t nvmlInit_v2(void) {
  load_necessary_data();
  return NVML_ENTRY_CHECK(nvml_library_entry, nvmlInit_v2);
}

nvmlReturn_t nvmlInit(void) {
  load_necessary_data();
  return NVML_ENTRY_CHECK(nvml_library_entry, nvmlInit);
}

/* Resolve before invoking the requested operation in a session, so an error
 * cannot publish physical memory information or change device state. */
static nvmlReturn_t session_device_slot(nvmlDevice_t device, int *host_index) {
  load_necessary_data();
  char uuid[UUID_BUFFER_SIZE] = {0};
  nvmlReturn_t ret = NVML_ENTRY_CHECK(nvml_library_entry, nvmlDeviceGetUUID, device, uuid, sizeof(uuid));
  if (ret != NVML_SUCCESS) return ret;
  if (uuid[0] == '\0' || uuid[sizeof(uuid) - 1] != '\0') return NVML_ERROR_UNKNOWN;
  int slots[MAX_DEVICE_COUNT];
  int count = config_allowed_devices(g_vgpu_config, slots, MAX_DEVICE_COUNT);
  for (int i = 0; i < count; i++) {
    device_t configured = get_device_snapshot(slots[i]);
    if (strncmp(uuid, configured.uuid, sizeof(uuid)) == 0) {
      *host_index = slots[i];
      return NVML_SUCCESS;
    }
  }
  return NVML_ERROR_NOT_FOUND;
}

nvmlReturn_t nvmlDeviceGetMemoryInfo(nvmlDevice_t device, nvmlMemory_t *memory) {
  int session = session_enabled();
  int host_index = -1;
  if (session) {
    if (memory == NULL) return NVML_ERROR_INVALID_ARGUMENT;
    nvmlReturn_t identity = session_device_slot(device, &host_index);
    if (identity != NVML_SUCCESS) return identity;
  }
  /* Outside a session the native call owns argument validation. In either
   * mode preserve native errors before applying the configured memory view. */
  nvmlReturn_t ret = NVML_ENTRY_CHECK(nvml_library_entry, nvmlDeviceGetMemoryInfo, device, memory);
  if (unlikely(ret != NVML_SUCCESS)) {
    return ret;
  }
  /* Before the lookup, not after it: get_host_device_index_by_nvml_device falls
   * through to get_host_device_index_by_uuid on a cold cache, and that walks
   * g_vgpu_config->devices[] -- so the FIRST call is precisely the one that
   * would dereference it unset. Same ordering as the CUDA hooks. */
  if (!session) {
    load_necessary_data();
    host_index = get_host_device_index_by_nvml_device(device);
  }
  if (host_index < 0) {
    return ret;
  }
  device_t dsnap = get_device_snapshot(host_index);
  if (dsnap.memory_limit && memory != NULL) {
    gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
    lock_gpu_device(&lock, host_index);

    size_t used = 0, vmem_used = 0;
    get_used_gpu_memory_by_device((void *)&used, device);
    get_used_gpu_virt_memory((void *)&vmem_used, host_index);

    size_t total_memory = dsnap.total_memory;
    memory->total = total_memory;
    memory->used = (used + vmem_used) >= total_memory ? total_memory : (used + vmem_used);
    memory->free = memory->total - memory->used;

    unlock_gpu_device(&lock);
  }
  return ret;
}

nvmlReturn_t nvmlDeviceGetMemoryInfo_v2(nvmlDevice_t device, nvmlMemory_v2_t *memory) {
  int session = session_enabled();
  int host_index = -1;
  if (session) {
    if (memory == NULL) return NVML_ERROR_INVALID_ARGUMENT;
    nvmlReturn_t identity = session_device_slot(device, &host_index);
    if (identity != NVML_SUCCESS) return identity;
  }
  nvmlReturn_t ret = NVML_ENTRY_CHECK(nvml_library_entry, nvmlDeviceGetMemoryInfo_v2, device, memory);
  if (unlikely(ret != NVML_SUCCESS)) {
    return ret;
  }
  /* Before the lookup, not after it: get_host_device_index_by_nvml_device falls
   * through to get_host_device_index_by_uuid on a cold cache, and that walks
   * g_vgpu_config->devices[] -- so the FIRST call is precisely the one that
   * would dereference it unset. Same ordering as the CUDA hooks. */
  if (!session) {
    load_necessary_data();
    host_index = get_host_device_index_by_nvml_device(device);
  }
  if (host_index < 0) {
    return ret;
  }
  device_t dsnap = get_device_snapshot(host_index);
  if (dsnap.memory_limit && memory != NULL) {
    gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
    lock_gpu_device(&lock, host_index);

    size_t used = 0, vmem_used = 0;
    get_used_gpu_memory_by_device((void *)&used, device);
    get_used_gpu_virt_memory((void *)&vmem_used, host_index);

    size_t total = dsnap.total_memory;
    size_t total_used = used + vmem_used;
    memory->total = total;
    memory->used = total_used >= total ? total : total_used;
    memory->free = memory->total - memory->used;
    /* The quota describes workload memory; firmware reservations belong to
     * the physical device view returned outside this branch. */
    memory->reserved = 0;

    unlock_gpu_device(&lock);
  }
  return ret;
}

nvmlReturn_t nvmlDeviceSetComputeMode(nvmlDevice_t device, nvmlComputeMode_t mode) {
  int host_index = -1;
  if (session_enabled()) {
    nvmlReturn_t identity = session_device_slot(device, &host_index);
    if (identity != NVML_SUCCESS) return identity;
  } else {
    host_index = get_host_device_index_by_nvml_device(device);
  }
  if (host_index >= 0) {
    device_t dsnap = get_device_snapshot(host_index);
    if (dsnap.memory_limit || dsnap.core_limit) return NVML_ERROR_NOT_SUPPORTED;
  }
  return NVML_ENTRY_CHECK(nvml_library_entry, nvmlDeviceSetComputeMode, device, mode);
}

nvmlReturn_t nvmlDeviceGetPersistenceMode(nvmlDevice_t device, nvmlEnableState_t *mode) {
  // fix: https://forums.developer.nvidia.com/t/nvidia-smi-uses-all-of-ram-and-swap/295639/15
  LOGGER(DETAIL, "hooking nvmlDeviceGetPersistenceMode");
  *mode = NVML_FEATURE_DISABLED;
  return NVML_SUCCESS;
}

/* ---- Device visibility ----
 *
 * CUDA_VISIBLE_DEVICES (published by the checkpoint provider) restricts the
 * CUDA driver, but NVML ignores it and always enumerates every physical GPU.
 * Left alone, a remote container's nvidia-smi would list the whole node and
 * could read another tenant's memory usage. These hooks close that: the
 * session's devices, numbered the same way CUDA numbers them.
 *
 * Only active for a remote session. In local mode the container runtime has
 * already restricted which devices exist, so filtering again could only ever
 * subtract from a correct view.
 *
 * The library's own enumeration is unaffected -- it goes through
 * NVML_INTERNAL_CALL / nvml_library_entry, i.e. the real driver functions, so
 * these hooks cannot recurse into themselves via init_devices_mapping(). */


static int device_is_visible(nvmlDevice_t device) {
  return get_host_device_index_by_nvml_device(device) >= 0;
}

static nvmlReturn_t device_get_count(unsigned int *deviceCount, nvml_entry_enum_t entry) {
  /* Session test first, and only then any initialisation: outside a session
   * this must be the passthrough it has always been, down to not pulling the
   * library's lazy init into a call that never did so before. Same shape in
   * every hook below. */
  if (likely(!session_enabled())) {
    return NVML_ENTRY_CHECK_SELECTED(nvml_library_entry, entry, deviceCount);
  }
  load_necessary_data();
  if (deviceCount == NULL) {
    return NVML_ERROR_INVALID_ARGUMENT;
  }
  int host_indexes[MAX_DEVICE_COUNT];
  *deviceCount = (unsigned int)config_allowed_devices(g_vgpu_config, host_indexes, MAX_DEVICE_COUNT);
  LOGGER(DETAIL, "hooking nvmlDeviceGetCount_v2 -> %u", *deviceCount);
  return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetCount_v2(unsigned int *deviceCount) {
  return device_get_count(deviceCount, NVML_ENTRY_ENUM(nvmlDeviceGetCount_v2));
}

nvmlReturn_t nvmlDeviceGetCount(unsigned int *deviceCount) {
  return device_get_count(deviceCount, NVML_ENTRY_ENUM(nvmlDeviceGetCount));
}

static nvmlReturn_t device_get_handle_by_index(unsigned int index, nvmlDevice_t *device, nvml_entry_enum_t entry) {
  if (session_enabled()) {
    load_necessary_data();
    if (device == NULL) return NVML_ERROR_INVALID_ARGUMENT;
    int host_index = config_allowed_device_at(g_vgpu_config, index);
    if (host_index < 0) {
      LOGGER(VERBOSE, "nvml index %u is outside the session's devices", index);
      return NVML_ERROR_INVALID_ARGUMENT;
    }
    if (entry == NVML_ENTRY_ENUM(nvmlDeviceGetHandleByIndex)) {
      /* Legacy enumeration can omit devices that v2 includes. Compare UUIDs
       * without consulting or updating the cache indexed by v2 enumeration. */
      const device_t expected = get_device_snapshot(host_index);
      unsigned int count = 0;
      nvmlReturn_t ret = NVML_ENTRY_CHECK(nvml_library_entry, nvmlDeviceGetCount, &count);
      if (ret != NVML_SUCCESS) return ret;
      nvmlReturn_t first_error = NVML_SUCCESS;
      for (unsigned int candidate = 0; candidate < count; candidate++) {
        nvmlDevice_t handle = NULL;
        ret = NVML_ENTRY_CHECK_SELECTED(nvml_library_entry, entry, candidate, &handle);
        if (ret == NVML_ERROR_FUNCTION_NOT_FOUND) return ret;
        if (ret != NVML_SUCCESS || handle == NULL) {
          if (first_error == NVML_SUCCESS) first_error = ret == NVML_SUCCESS ? NVML_ERROR_UNKNOWN : ret;
          continue;
        }
        char uuid[UUID_BUFFER_SIZE] = {0};
        ret = NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetUUID, handle, uuid, sizeof(uuid));
        if (ret == NVML_ERROR_FUNCTION_NOT_FOUND) return ret;
        if (ret == NVML_SUCCESS && (uuid[0] == '\0' || uuid[sizeof(uuid) - 1] != '\0')) ret = NVML_ERROR_UNKNOWN;
        if (ret != NVML_SUCCESS && first_error == NVML_SUCCESS) first_error = ret;
        if (ret == NVML_SUCCESS && strncmp(uuid, expected.uuid, sizeof(uuid)) == 0) {
          *device = handle;
          return NVML_SUCCESS;
        }
      }
      return first_error == NVML_SUCCESS ? NVML_ERROR_NOT_FOUND : first_error;
    }
    int nvml_index = get_nvml_device_index_by_host_index(host_index);
    if (nvml_index < 0) {
      LOGGER(ERROR, "session device %d (host index %d) was not found on this node",
             index, host_index);
      return NVML_ERROR_NOT_FOUND;
    }
    LOGGER(DETAIL, "hooking nvml index %u -> physical %d", index, nvml_index);
    index = (unsigned int)nvml_index;
  }
  return NVML_ENTRY_CHECK_SELECTED(nvml_library_entry, entry, index, device);
}

nvmlReturn_t nvmlDeviceGetHandleByIndex_v2(unsigned int index, nvmlDevice_t *device) {
  return device_get_handle_by_index(index, device, NVML_ENTRY_ENUM(nvmlDeviceGetHandleByIndex_v2));
}

nvmlReturn_t nvmlDeviceGetHandleByIndex(unsigned int index, nvmlDevice_t *device) {
  return device_get_handle_by_index(index, device, NVML_ENTRY_ENUM(nvmlDeviceGetHandleByIndex));
}

/* Lookup by UUID / PCI id resolves against the whole node, so the result has
 * to be checked rather than the input. Without this a client could name a
 * device the index hooks would never hand out. */
nvmlReturn_t nvmlDeviceGetHandleByUUID(const char *uuid, nvmlDevice_t *device) {
  nvmlReturn_t ret = NVML_ENTRY_CHECK(nvml_library_entry, nvmlDeviceGetHandleByUUID, uuid, device);
  if (ret != NVML_SUCCESS || !session_enabled()) {
    return ret;
  }
  load_necessary_data();
  if (!device_is_visible(*device)) {
    LOGGER(VERBOSE, "refusing handle for uuid outside the session");
    return NVML_ERROR_NOT_FOUND;
  }
  return ret;
}

static nvmlReturn_t device_get_handle_by_pci_bus_id(const char *pciBusId, nvmlDevice_t *device, nvml_entry_enum_t entry) {
  nvmlReturn_t ret = NVML_ENTRY_CHECK_SELECTED(nvml_library_entry, entry, pciBusId, device);
  if (ret != NVML_SUCCESS || !session_enabled()) {
    return ret;
  }
  load_necessary_data();
  if (!device_is_visible(*device)) {
    LOGGER(VERBOSE, "refusing handle for pci bus id outside the session");
    return NVML_ERROR_NOT_FOUND;
  }
  return ret;
}

nvmlReturn_t nvmlDeviceGetHandleByPciBusId_v2(const char *pciBusId, nvmlDevice_t *device) {
  return device_get_handle_by_pci_bus_id(pciBusId, device, NVML_ENTRY_ENUM(nvmlDeviceGetHandleByPciBusId_v2));
}

nvmlReturn_t nvmlDeviceGetHandleByPciBusId(const char *pciBusId, nvmlDevice_t *device) {
  return device_get_handle_by_pci_bus_id(pciBusId, device, NVML_ENTRY_ENUM(nvmlDeviceGetHandleByPciBusId));
}

/* lupine does not currently forward this one, so no remote client can reach
 * it. Gated anyway: it is the same "name a device directly" shape as the two
 * above, and leaving one member of that family open would make the allowlist
 * depend on which RPCs lupine happens to expose today. */
nvmlReturn_t nvmlDeviceGetHandleBySerial(const char *serial, nvmlDevice_t *device) {
  nvmlReturn_t ret = NVML_ENTRY_CHECK(nvml_library_entry, nvmlDeviceGetHandleBySerial, serial, device);
  if (ret != NVML_SUCCESS || !session_enabled()) {
    return ret;
  }
  load_necessary_data();
  if (!device_is_visible(*device)) {
    LOGGER(VERBOSE, "refusing handle for serial outside the session");
    return NVML_ERROR_NOT_FOUND;
  }
  return ret;
}

/* Report the index this device was handed out as. Returning the physical one
 * would contradict GetCount/GetHandleByIndex, and callers do round-trip an
 * index through a handle and back. */
nvmlReturn_t nvmlDeviceGetIndex(nvmlDevice_t device, unsigned int *index) {
  if (likely(!session_enabled())) {
    return NVML_ENTRY_CHECK(nvml_library_entry, nvmlDeviceGetIndex, device, index);
  }
  load_necessary_data();
  if (index == NULL) {
    return NVML_ERROR_INVALID_ARGUMENT;
  }
  int visible = config_visible_index_of(g_vgpu_config, get_host_device_index_by_nvml_device(device));
  if (visible < 0) {
    return NVML_ERROR_NOT_FOUND;
  }
  *index = (unsigned int)visible;
  return NVML_SUCCESS;
}
