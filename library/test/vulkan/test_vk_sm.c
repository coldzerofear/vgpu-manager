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

/* vulkan_core_limit in vgpu.config is what turns SM limiting on for the
 * layer: with it 0 the card's own core limit is not looked at, nothing
 * attaches, and the submit functions are the next layer's. */
static void core_switch_off(void) {
  setup();
  g_stub.vulkan_core_limit = 0;
  layer_destroy_instance(&g_instance_one);
  VkInstance out;
  REQUIRE(layer_create_instance(0, &g_instance_one, VK_SUCCESS, &out) == VK_SUCCESS, "create instance");
  CHECK(device() == VK_SUCCESS, "create device");
  CHECK(g_stub.core_limit[2] == 1, "control: the card limits cores");
  CHECK(g_stub.attach_calls == 0, "attached with vulkan_core_limit 0");
  CHECK(g_chain[0].enum_extension_calls == 0, "queried extensions with vulkan_core_limit 0");
  PFN_vkVoidFunction next = mock_gdpa(0)(MOCK_DEVICE(&g_device_one), "vkQueueSubmit");
  PFN_vkVoidFunction next2 = mock_gdpa(0)(MOCK_DEVICE(&g_device_one), "vkQueueSubmit2");
  CHECK(g_gdpa(MOCK_DEVICE(&g_device_one), "vkQueueSubmit") == next, "vkQueueSubmit hooked with vulkan_core_limit 0");
  CHECK(g_gdpa(MOCK_DEVICE(&g_device_one), "vkQueueSubmit2") == next2,
        "vkQueueSubmit2 hooked with vulkan_core_limit 0");
  teardown();
}

/* The two switches are judged apart: the core limit works without the memory
 * limit (the two gates are independent of each other too). */
static void core_switch_without_memory(void) {
  setup();
  g_stub.vulkan_memory_limit = 0;
  CHECK(device() == VK_SUCCESS, "create device");
  CHECK(g_stub.attach_calls == 1, "not attached with only vulkan_core_limit 1: %d", g_stub.attach_calls);
  teardown();
}

/* The queues of a device share its dispatch key. */
static mock_handle_t g_queue = {&g_key_one};

static PFN_vkVoidFunction device_fn(const char *name) {
  return g_gdpa(MOCK_DEVICE(&g_device_one), name);
}

/* A limited device: every submit is charged first, then forwarded, its
 * result returned as is. */
static void submits_charged(void) {
  setup();
  CHECK(device() == VK_SUCCESS, "create device");
  g_chain[0].submit_result = VK_ERROR_DEVICE_LOST;
  PFN_vkQueueSubmit submit = (PFN_vkQueueSubmit)device_fn("vkQueueSubmit");
  CHECK(submit != NULL && submit != (PFN_vkQueueSubmit)mock_gdpa(0)(MOCK_DEVICE(&g_device_one), "vkQueueSubmit"),
        "vkQueueSubmit of a limited device not hooked");
  if (submit != NULL) {
    VkResult r = submit((VkQueue)&g_queue, 0, NULL, VK_NULL_HANDLE);
    CHECK(r == VK_ERROR_DEVICE_LOST, "result not forwarded: %d", r);
    CHECK(g_chain[0].submit_calls == 1, "forwarded %d times", g_chain[0].submit_calls);
    CHECK(g_stub.charge_calls == 1 && g_stub.charge_host == 2, "charged %d times, host %d",
          g_stub.charge_calls, g_stub.charge_host);
    CHECK(g_chain[0].charges_at_submit == 1, "forwarded before the charge");
  }
  const char *names[] = {"vkQueueSubmit2", "vkQueueSubmit2KHR"};
  for (int i = 0; i < 2; i++) {
    PFN_vkQueueSubmit2 submit2 = (PFN_vkQueueSubmit2)device_fn(names[i]);
    CHECK(submit2 != NULL && submit2 != (PFN_vkQueueSubmit2)mock_gdpa(0)(MOCK_DEVICE(&g_device_one), names[i]),
          "%s of a limited device not hooked", names[i]);
    if (submit2 == NULL) continue;
    int before = g_stub.charge_calls;
    VkResult r = submit2((VkQueue)&g_queue, 0, NULL, VK_NULL_HANDLE);
    CHECK(r == VK_ERROR_DEVICE_LOST && g_chain[0].submit2_calls == i + 1, "%s not forwarded: %d", names[i], r);
    CHECK(g_stub.charge_calls == before + 1 && g_chain[0].charges_at_submit == before + 1,
          "%s not charged first", names[i]);
  }
  teardown();
}

/* Not limited: the application gets the next layer's own function, so a
 * submit costs nothing at all. */
static void unlimited_untouched(void) {
  setup();
  g_stub.core_limit[2] = 0;
  CHECK(device() == VK_SUCCESS, "create device");
  const char *names[] = {"vkQueueSubmit", "vkQueueSubmit2", "vkQueueSubmit2KHR"};
  for (int i = 0; i < 3; i++) {
    CHECK(device_fn(names[i]) == mock_gdpa(0)(MOCK_DEVICE(&g_device_one), names[i]),
          "%s hooked without a core limit", names[i]);
  }
  teardown();
  setup();
  g_stub.attach_fails = 1; /* limited, but the limiter could not attach */
  CHECK(device() == VK_SUCCESS, "create device");
  CHECK(device_fn("vkQueueSubmit") == mock_gdpa(0)(MOCK_DEVICE(&g_device_one), "vkQueueSubmit"),
        "vkQueueSubmit hooked though the limiter did not attach");
  teardown();
  /* no device: nothing to forward to */
  CHECK(g_gdpa(VK_NULL_HANDLE, "vkQueueSubmit") == NULL, "vkQueueSubmit offered without a device");
}

/* A submit2 name the next layer does not offer (VK_KHR_synchronization2 not
 * enabled on a 1.3 device) is not offered on a limited device either: an
 * application probing for the extension must get the same answer as without
 * the layer. */
static void submit2_names_as_the_driver(void) {
  setup();
  g_chain[0].no_submit2_khr = 1;
  CHECK(device() == VK_SUCCESS, "create device");
  CHECK(device_fn("vkQueueSubmit2KHR") == NULL, "vkQueueSubmit2KHR offered though the driver has none");
  CHECK(device_fn("vkQueueSubmit2") != NULL &&
            device_fn("vkQueueSubmit2") != mock_gdpa(0)(MOCK_DEVICE(&g_device_one), "vkQueueSubmit2"),
        "vkQueueSubmit2 of a limited device not hooked");
  teardown();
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

static void group_submits(int limit_second) {
  static mock_handle_t second = {&g_key_one};
  static mock_handle_t cmd = {&g_key_one};
  setup();
  g_chain[0].physical_count = 2;
  g_chain[0].physicals[1] = MOCK_PHYS(&second);
  g_chain[0].vendor[1] = 0x10DE;
  g_chain[0].driver_writes_uuid[1] = 1;
  memcpy(g_chain[0].uuid[1], k_uuid_a, VK_UUID_SIZE);
  g_chain[0].uuid[1][0] = 0xb1;
  snprintf(g_stub.slot_uuid[1], sizeof(g_stub.slot_uuid[1]), "GPU-b1234567-89ab-cdef-1032-547698badcfe");
  g_stub.slot_active[1] = 1;
  g_stub.core_limit[1] = limit_second;

  VkPhysicalDevice members[] = {MOCK_PHYS(&g_a), MOCK_PHYS(&second)};
  VkDeviceGroupDeviceCreateInfo group = {.sType = VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO,
                                        .physicalDeviceCount = 2, .pPhysicalDevices = members};
  VkDevice out;
  REQUIRE(layer_create_device_with(0, &g_a, &g_device_one, VK_SUCCESS, &group, &out) == VK_SUCCESS,
          "create device group");
  CHECK(g_stub.attach_calls == 1 + limit_second, "group attaches=%d", g_stub.attach_calls);

  VkCommandBuffer command = (VkCommandBuffer)&cmd;
  const uint32_t masks[] = {2, 1, 3};
  PFN_vkQueueSubmit submit = (PFN_vkQueueSubmit)device_fn("vkQueueSubmit");
  REQUIRE(submit != NULL, "group vkQueueSubmit missing");
  for (unsigned i = 0; i < sizeof(masks) / sizeof(masks[0]); ++i) {
    VkDeviceGroupSubmitInfo mask = {.sType = VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO,
                                  .commandBufferCount = 1, .pCommandBufferDeviceMasks = &masks[i]};
    VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &mask,
                         .commandBufferCount = 1, .pCommandBuffers = &command};
    int before = g_stub.charge_calls;
    CHECK(submit((VkQueue)&g_queue, 1, &info, VK_NULL_HANDLE) == VK_SUCCESS, "group submit result");
    int expected = !!(masks[i] & 1) + ((masks[i] & 2) ? limit_second : 0);
    CHECK(g_stub.charge_calls - before == expected, "legacy group mask %u charges=%d expected=%d",
          masks[i], g_stub.charge_calls - before, expected);
    if (expected) {
      CHECK(g_stub.charge_host == ((limit_second && (masks[i] & 2)) ? 1 : 2),
            "legacy group mask %u last charged slot=%d", masks[i], g_stub.charge_host);
    }
    CHECK(g_chain[0].charges_at_submit == g_stub.charge_calls, "legacy group charge ordering");
  }

  const char *names[] = {"vkQueueSubmit2", "vkQueueSubmit2KHR"};
  const uint32_t masks2[] = {2, 1, 3, 0};
  for (unsigned entry = 0; entry < sizeof(names) / sizeof(names[0]); ++entry) {
    PFN_vkQueueSubmit2 submit2 = (PFN_vkQueueSubmit2)device_fn(names[entry]);
    REQUIRE(submit2 != NULL, "group %s missing", names[entry]);
    for (unsigned i = 0; i < sizeof(masks2) / sizeof(masks2[0]); ++i) {
      VkCommandBufferSubmitInfo buffer = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                          .commandBuffer = command, .deviceMask = masks2[i]};
      VkSubmitInfo2 info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                           .commandBufferInfoCount = 1, .pCommandBufferInfos = &buffer};
      int before = g_stub.charge_calls;
      CHECK(submit2((VkQueue)&g_queue, 1, &info, VK_NULL_HANDLE) == VK_SUCCESS, "group %s result", names[entry]);
      uint32_t selected = masks2[i] ? masks2[i] : 3;
      int expected = !!(selected & 1) + ((selected & 2) ? limit_second : 0);
      CHECK(g_stub.charge_calls - before == expected, "%s group mask %u charges=%d expected=%d",
            names[entry], masks2[i], g_stub.charge_calls - before, expected);
      if (expected) {
        CHECK(g_stub.charge_host == ((limit_second && (selected & 2)) ? 1 : 2),
              "%s group mask %u last charged slot=%d", names[entry], masks2[i], g_stub.charge_host);
      }
      CHECK(g_chain[0].charges_at_submit == g_stub.charge_calls, "%s group charge ordering", names[entry]);
    }
  }
  VkSubmitInfo default_submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                 .commandBufferCount = 1, .pCommandBuffers = &command};
  int before = g_stub.charge_calls;
  CHECK(submit((VkQueue)&g_queue, 1, &default_submit, VK_NULL_HANDLE) == VK_SUCCESS,
        "legacy submit without group info");
  CHECK(g_stub.charge_calls == before + 1 && g_stub.charge_host == 2, "legacy default device");

  uint32_t repeated_mask = 1;
  VkDeviceGroupSubmitInfo repeated_group = {.sType = VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO,
                                          .commandBufferCount = 1,
                                          .pCommandBufferDeviceMasks = &repeated_mask};
  VkSubmitInfo batch[] = {default_submit, default_submit};
  batch[1].pNext = &repeated_group;
  before = g_stub.charge_calls;
  CHECK(submit((VkQueue)&g_queue, 2, batch, VK_NULL_HANDLE) == VK_SUCCESS, "legacy group batch");
  CHECK(g_stub.charge_calls == before + 1 && g_stub.charge_host == 2, "charge once per batch");
  CHECK(g_chain[0].submit_calls == 5 && g_chain[0].submit2_calls == 8, "group forwarding counts");
  teardown();
}

int main(void) {
  layer_open();
  attaches_with_geometry();
  no_core_limit();
  no_sm_builtins();
  unmanaged();
  disabled();
  core_switch_off();
  core_switch_without_memory();
  failed_create();
  submits_charged();
  unlimited_untouched();
  submit2_names_as_the_driver();
  group_submits(1);
  group_submits(0);
  return vk_test_report("test_vk_sm");
}
