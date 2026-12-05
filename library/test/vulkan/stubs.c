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

#include "stubs.h"

stub_state_t g_stub;

void stub_reset(void) { memset(&g_stub, 0, sizeof(g_stub)); }

void load_necessary_data(void) {
  g_stub.load_calls++;
  g_stub.full_load_calls++;
}
void load_necessary_data_without_cuda(void) { g_stub.load_calls++; }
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
