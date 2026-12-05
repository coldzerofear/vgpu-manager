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

/* vkCreateInstance and the mapping of physical devices to vGPU slots (design
 * 6.3), over the mocked chain and stubbed library services. */
#include "include/vulkan/physdev.h"

#include <dlfcn.h>

#include "mock_chain.h"

#define NVIDIA 0x10DE
#define PROPS2 "VK_KHR_get_physical_device_properties2"
#define EXTCAPS "VK_KHR_external_memory_capabilities"

static const uint8_t k_uuid_a[VK_UUID_SIZE] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
                                               0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe};
#define UUID_A "GPU-01234567-89ab-cdef-1032-547698badcfe"

static mock_handle_t g_nv = {&g_key_one}, g_other = {&g_key_one};

static int saw(const mock_chain_t *c, const char *name) {
  int n = 0;
  for (uint32_t i = 0; i < c->seen_extension_count && i < 16; i++) n += !strcmp(c->seen_extensions[i], name);
  return n;
}

static VkResult create_with(uint32_t api, int app_info, const char *const *exts, uint32_t n,
                            VkResult result) {
  static VkLayerInstanceLink links[2];
  links[1] = (VkLayerInstanceLink){0};
  links[0] = (VkLayerInstanceLink){.pNext = &links[1], .pfnNextGetInstanceProcAddr = mock_gipa(0)};
  VkLayerInstanceCreateInfo link = {.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO,
                                    .function = VK_LAYER_LINK_INFO,
                                    .u.pLayerInfo = &links[0]};
  VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = api};
  VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                             .pNext = &link,
                             .pApplicationInfo = app_info ? &app : NULL,
                             .enabledExtensionCount = n,
                             .ppEnabledExtensionNames = exts};
  g_chain[0].instance = MOCK_INSTANCE(&g_instance_one);
  g_chain[0].create_result = result;
  g_chain[0].expected_next_link = &links[1];
  VkInstance out = VK_NULL_HANDLE;
  VkResult r = LAYER_FN(VK_NULL_HANDLE, vkCreateInstance)(&ci, NULL, &out);
  CHECK(ci.enabledExtensionCount == n && ci.ppEnabledExtensionNames == exts,
        "the application's create info was modified");
  return r;
}

static void destroy(void) { layer_destroy_instance(&g_instance_one); }

static void reset(void) {
  stub_reset();
  g_stub.loader_has_extcaps = 1;
  memset(&g_chain[0], 0, sizeof(g_chain[0]));
}

static void one_nvidia_device(void) {
  g_chain[0].physical_count = 1;
  g_chain[0].physicals[0] = MOCK_PHYS(&g_nv);
  g_chain[0].vendor[0] = NVIDIA;
  g_chain[0].driver_writes_uuid[0] = 1;
  memcpy(g_chain[0].uuid[0], k_uuid_a, VK_UUID_SIZE);
}

static void load_and_mapping_order(void) {
  reset();
  VkResult r = create_with(VK_API_VERSION_1_1, 1, NULL, 0, VK_ERROR_INCOMPATIBLE_DRIVER);
  CHECK(r == VK_ERROR_INCOMPATIBLE_DRIVER, "failed create %d", r);
  CHECK(g_chain[0].load_calls_at_create == 1, "load_necessary_data not run before the driver");
  /* without libcuda (a graphics,utility container) the full load exits the
   * process: the layer must need NVML only */
  CHECK(g_stub.full_load_calls == 0, "the layer loaded the CUDA entry table (%d)", g_stub.full_load_calls);
  CHECK(g_stub.mapping_calls == 0, "init_devices_mapping after a failed create");
  r = create_with(VK_API_VERSION_1_1, 1, NULL, 0, VK_SUCCESS);
  CHECK(r == VK_SUCCESS, "create %d", r);
  CHECK(g_chain[0].mapping_calls_at_create == 0, "init_devices_mapping before the driver");
  CHECK(g_stub.mapping_calls == 1, "init_devices_mapping not run after success: %d", g_stub.mapping_calls);
  destroy();
}

static void instance_extensions(void) {
  /* 1.0 by every spelling gets both */
  for (int app_info = 0; app_info < 2; app_info++) {
    for (int v = 0; v < 2; v++) {
      reset();
      uint32_t api = v ? VK_API_VERSION_1_0 : 0;
      VkResult r = create_with(api, app_info, NULL, 0, VK_SUCCESS);
      REQUIRE(r == VK_SUCCESS, "create %d", r);
      CHECK(saw(&g_chain[0], PROPS2) == 1 && saw(&g_chain[0], EXTCAPS) == 1,
            "1.0 (app_info=%d api=%u): props2=%d extcaps=%d", app_info, api, saw(&g_chain[0], PROPS2),
            saw(&g_chain[0], EXTCAPS));
      destroy();
    }
  }
  reset();
  const char *own[] = {"VK_KHR_surface", PROPS2};
  create_with(VK_API_VERSION_1_0, 1, own, 2, VK_SUCCESS);
  CHECK(saw(&g_chain[0], PROPS2) == 1 && saw(&g_chain[0], "VK_KHR_surface") == 1 &&
            saw(&g_chain[0], EXTCAPS) == 1 && g_chain[0].seen_extension_count == 3,
        "already enabled: %u extensions, props2=%d", g_chain[0].seen_extension_count, saw(&g_chain[0], PROPS2));
  destroy();
  reset();
  g_stub.loader_has_extcaps = 0;
  create_with(VK_API_VERSION_1_0, 1, NULL, 0, VK_SUCCESS);
  CHECK(saw(&g_chain[0], PROPS2) == 1 && saw(&g_chain[0], EXTCAPS) == 0, "unsupported extcaps added");
  destroy();
  reset();
  g_stub.no_loader = 1;
  create_with(VK_API_VERSION_1_0, 1, NULL, 0, VK_SUCCESS);
  CHECK(saw(&g_chain[0], PROPS2) == 1 && saw(&g_chain[0], EXTCAPS) == 0,
        "no loader to ask, extcaps must not be guessed");
  destroy();
  reset();
  create_with(VK_API_VERSION_1_1, 1, NULL, 0, VK_SUCCESS);
  CHECK(g_chain[0].seen_extension_count == 0 && g_stub.loader_enumerations == 0,
        "a 1.1 instance was changed");
  destroy();
}

/* An application that loads libvulkan RTLD_LOCAL (volk does): the loader is
 * not in the global scope, the layer still finds it -- and never loads one. */
static void local_loader(void) {
  const char *enumerate = "vkEnumerateInstanceExtensionProperties";
  reset();
  g_stub.real_dlsym = 1;
  REQUIRE(dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD) == NULL, "a loader is already loaded");
  create_with(VK_API_VERSION_1_0, 1, NULL, 0, VK_SUCCESS);
  CHECK(saw(&g_chain[0], PROPS2) == 1 && saw(&g_chain[0], EXTCAPS) == 0,
        "no loader loaded: extcaps=%d", saw(&g_chain[0], EXTCAPS));
  destroy();
  CHECK(dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD) == NULL, "the layer loaded a loader");

  void *loader = dlopen(VGPU_FAKE_VULKAN_PATH, RTLD_NOW | RTLD_LOCAL);
  REQUIRE(loader != NULL, "dlopen: %s", dlerror());
  REQUIRE(dlsym(RTLD_DEFAULT, enumerate) == NULL, "the RTLD_LOCAL loader is global");
  int *calls = dlsym(loader, "fake_vulkan_enumerations");
  REQUIRE(calls != NULL, "fake_vulkan_enumerations: %s", dlerror());
  reset();
  g_stub.real_dlsym = 1;
  create_with(VK_API_VERSION_1_0, 1, NULL, 0, VK_SUCCESS);
  CHECK(saw(&g_chain[0], PROPS2) == 1 && saw(&g_chain[0], EXTCAPS) == 1,
        "RTLD_LOCAL loader: extcaps=%d", saw(&g_chain[0], EXTCAPS));
  CHECK(*calls > 0, "the RTLD_LOCAL loader was not asked");
  destroy();
  dlclose(loader);
  CHECK(dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD) == NULL,
        "the layer kept a reference to the loader");
}

static void non_nvidia(void) {
  reset();
  g_chain[0].physical_count = 1;
  g_chain[0].physicals[0] = MOCK_PHYS(&g_other);
  g_chain[0].vendor[0] = 0x10005; /* llvmpipe */
  create_with(VK_API_VERSION_1_1, 1, NULL, 0, VK_SUCCESS);
  int h = vgpu_vk_physdev_host_index(MOCK_PHYS(&g_other));
  CHECK(h == VGPU_VK_UNMANAGED, "other vendor: %d", h);
  CHECK(g_chain[0].properties2_calls + g_chain[0].properties2_khr_calls == 0,
        "Properties2 called on a non-NVIDIA device");
  CHECK(g_chain[0].properties_calls == 1, "not cached: %d", g_chain[0].properties_calls);
  destroy();
}

static void unresolved(void) {
  reset();
  one_nvidia_device();
  g_chain[0].driver_writes_uuid[0] = 0;
  strcpy(g_stub.slot_uuid[2], UUID_A);
  g_stub.slot_active[2] = 1;
  create_with(VK_API_VERSION_1_1, 1, NULL, 0, VK_SUCCESS);
  CHECK(g_chain[0].uuid_was_zeroed, "the ID struct was not zeroed before the call");
  int before = g_chain[0].properties2_calls;
  int h = vgpu_vk_physdev_host_index(MOCK_PHYS(&g_nv));
  CHECK(h == VGPU_VK_UNRESOLVED, "unwritten uuid: %d", h);
  h = vgpu_vk_physdev_host_index(MOCK_PHYS(&g_nv));
  CHECK(h == VGPU_VK_UNRESOLVED && g_chain[0].properties2_calls == before + 2,
        "UNRESOLVED was cached (%d calls)", g_chain[0].properties2_calls - before);
  g_chain[0].driver_writes_uuid[0] = 1;
  h = vgpu_vk_physdev_host_index(MOCK_PHYS(&g_nv));
  CHECK(h == 2, "resolves once the driver answers: %d", h);
  destroy();
}

static void managed_and_not(void) {
  reset();
  one_nvidia_device();
  create_with(VK_API_VERSION_1_1, 1, NULL, 0, VK_SUCCESS);
  CHECK(g_chain[0].properties2_calls == 1, "not resolved at create: %d", g_chain[0].properties2_calls);
  CHECK(strcmp(g_stub.last_uuid, UUID_A) == 0, "uuid formatted as '%s'", g_stub.last_uuid);
  int h = vgpu_vk_physdev_host_index(MOCK_PHYS(&g_nv));
  CHECK(h == VGPU_VK_UNMANAGED, "in no slot: %d", h);
  CHECK(g_chain[0].properties2_calls == 1, "UNMANAGED not cached");
  destroy();

  /* an inactive slot with the same uuid does not count */
  reset();
  one_nvidia_device();
  strcpy(g_stub.slot_uuid[0], UUID_A);
  strcpy(g_stub.slot_uuid[3], UUID_A);
  g_stub.slot_active[3] = 1;
  create_with(VK_API_VERSION_1_1, 1, NULL, 0, VK_SUCCESS);
  h = vgpu_vk_physdev_host_index(MOCK_PHYS(&g_nv));
  CHECK(h == 3, "managed: %d", h);
  h = vgpu_vk_physdev_host_index(MOCK_PHYS(&g_nv));
  CHECK(h == 3 && g_chain[0].properties2_calls == 1, "managed not cached");
  destroy();

  /* the cache goes with the instance: the same handle, a different card */
  reset();
  one_nvidia_device();
  strcpy(g_stub.slot_uuid[1], UUID_A);
  g_stub.slot_active[1] = 1;
  create_with(VK_API_VERSION_1_1, 1, NULL, 0, VK_SUCCESS);
  h = vgpu_vk_physdev_host_index(MOCK_PHYS(&g_nv));
  CHECK(h == 1, "stale cache after destroy: %d", h);
  CHECK(vgpu_vk_physdev_cached() == 1, "cached devices: %zu", vgpu_vk_physdev_cached());
  destroy();
  CHECK(vgpu_vk_physdev_cached() == 0, "the instance's devices outlived it: %zu",
        vgpu_vk_physdev_cached());
  h = vgpu_vk_physdev_host_index(MOCK_PHYS(&g_nv));
  CHECK(h == VGPU_VK_UNRESOLVED, "a device of no instance: %d", h);
}

static void which_properties2(void) {
  reset();
  one_nvidia_device();
  create_with(VK_API_VERSION_1_0, 1, NULL, 0, VK_SUCCESS);
  CHECK(g_chain[0].properties2_khr_calls == 1 && g_chain[0].properties2_calls == 0,
        "1.0 instance: core=%d khr=%d", g_chain[0].properties2_calls, g_chain[0].properties2_khr_calls);
  destroy();
  reset();
  one_nvidia_device();
  create_with(VK_API_VERSION_1_3, 1, NULL, 0, VK_SUCCESS);
  CHECK(g_chain[0].properties2_calls == 1 && g_chain[0].properties2_khr_calls == 0,
        "1.3 instance: core=%d khr=%d", g_chain[0].properties2_calls, g_chain[0].properties2_khr_calls);
  destroy();
}

int main(void) {
  layer_open();
  load_and_mapping_order();
  instance_extensions();
  local_loader();
  non_nvidia();
  unresolved();
  managed_and_not();
  which_properties2();
  return vk_test_report("test_vk_physdev");
}
