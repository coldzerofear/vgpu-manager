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


/* Vulkan SM limiting, the precondition (docs/vulkan_sm_limit_design.md 2.1):
 * vkCreateDevice on a card whose slot limits cores attaches the process to
 * the SM limiter with the card's geometry from VK_NV_shader_sm_builtins, so a
 * pure Vulkan process gets the watcher without cuInit. Over the mocked chain
 * and stubbed library services. */
#include "mock_chain.h"

static const uint8_t k_uuid_a[VK_UUID_SIZE] = {0xa1, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
                                               0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe};
#define UUID_A "GPU-a1234567-89ab-cdef-1032-547698badcfe"

static mock_handle_t g_a = {&g_key_one};

/* One NVIDIA device, slot 2, 68 SMs x 32 warps, cores limited. */
static void setup(void) {
  stub_reset();
  memset(&g_chain[0], 0, sizeof(g_chain[0]));
  g_chain[0].physical_count = 1;
  g_chain[0].physicals[0] = MOCK_PHYS(&g_a);
  g_chain[0].vendor[0] = 0x10DE;
  g_chain[0].driver_writes_uuid[0] = 1;
  memcpy(g_chain[0].uuid[0], k_uuid_a, VK_UUID_SIZE);
  g_chain[0].sm_builtins = 1;
  g_chain[0].sm_count = 68;
  g_chain[0].warps_per_sm = 32;
  snprintf(g_stub.slot_uuid[2], sizeof(g_stub.slot_uuid[2]), "%s", UUID_A);
  g_stub.slot_active[2] = 1;
  g_stub.core_limit[2] = 1;
  VkInstance out;
  REQUIRE(layer_create_instance(0, &g_instance_one, VK_SUCCESS, &out) == VK_SUCCESS, "create instance");
}

static VkResult device(void) {
  VkDevice out;
  return layer_create_device(0, &g_a, &g_device_one, VK_SUCCESS, &out);
}

static void teardown(void) {
  layer_destroy_device(&g_device_one);
  layer_destroy_instance(&g_instance_one);
}

static void attaches_with_geometry(void) {
  setup();
  CHECK(device() == VK_SUCCESS, "create device");
  CHECK(g_stub.attach_calls == 1, "attached %d times", g_stub.attach_calls);
  CHECK(g_stub.attach_host == 2 && g_stub.attach_sm_count == 68 && g_stub.attach_threads_per_sm == 1024,
        "attached host %d with %d SMs x %d threads", g_stub.attach_host, g_stub.attach_sm_count,
        g_stub.attach_threads_per_sm);
  teardown();
}

static void no_core_limit(void) {
  setup();
  g_stub.core_limit[2] = 0;
  CHECK(device() == VK_SUCCESS, "create device");
  CHECK(g_stub.attach_calls == 0, "attached without a core limit");
  CHECK(g_chain[0].enum_extension_calls == 0, "queried extensions without a core limit");
  teardown();
}

static void no_sm_builtins(void) {
  setup();
  g_chain[0].sm_builtins = 0;
  CHECK(device() == VK_SUCCESS, "create device without VK_NV_shader_sm_builtins");
  CHECK(g_stub.attach_calls == 0, "attached with a geometry it could not read");
  teardown();
}

static void unmanaged(void) {
  setup();
  g_stub.slot_active[2] = 0; /* not this container's card */
  layer_destroy_instance(&g_instance_one);
  VkInstance out;
  REQUIRE(layer_create_instance(0, &g_instance_one, VK_SUCCESS, &out) == VK_SUCCESS, "create instance");
  CHECK(device() == VK_SUCCESS, "create device");
  CHECK(g_stub.attach_calls == 0, "attached on a card the container does not manage");
  teardown();
}

static void disabled(void) {
  setenv("VGPU_VULKAN_DISABLE", "1", 1);
  setup();
  CHECK(device() == VK_SUCCESS, "create device");
  CHECK(g_stub.attach_calls == 0, "attached with the layer disabled");
  teardown();
  unsetenv("VGPU_VULKAN_DISABLE");
}

static void failed_create(void) {
  setup();
  VkDevice out;
  CHECK(layer_create_device(0, &g_a, &g_device_one, VK_ERROR_INITIALIZATION_FAILED, &out) ==
            VK_ERROR_INITIALIZATION_FAILED,
        "failed create");
  CHECK(g_stub.attach_calls == 0, "attached for a device that was never created");
  layer_destroy_instance(&g_instance_one);
}

int main(void) {
  layer_open();
  attaches_with_geometry();
  no_core_limit();
  no_sm_builtins();
  unmanaged();
  disabled();
  failed_create();
  return vk_test_report("test_vk_sm");
}
