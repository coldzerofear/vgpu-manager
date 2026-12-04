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

/* Registration and removal of instances and devices, and the create chain. */
#include "mock_chain.h"

static PFN_vkVoidFunction g_seen_in_destroy;

static void probe_instance_two(void) { g_seen_in_destroy = via_gipa(&g_instance_two); }
static void probe_device_two(void) { g_seen_in_destroy = via_gdpa(&g_device_two); }

/* While chain 0 destroys a handle, the driver hands the same value to a new
 * object created through chain 1. */
static void reuse_instance_one(void) {
  g_chain[0].during_destroy_instance = NULL;
  VkResult r = layer_create_instance(1, &g_instance_one, VK_SUCCESS, NULL);
  CHECK(r == VK_SUCCESS, "re-create instance = %d", r);
}
static void reuse_device_one(void) {
  g_chain[0].during_destroy_device = NULL;
  VkResult r = layer_create_device(1, &g_phys_two, &g_device_one, VK_SUCCESS, NULL);
  CHECK(r == VK_SUCCESS, "re-create device = %d", r);
}

int main(void) {
  layer_open();
  VkInstance out = VK_NULL_HANDLE;
  VkResult r = layer_create_instance(0, &g_instance_one, VK_SUCCESS, &out);
  REQUIRE(r == VK_SUCCESS && out == MOCK_INSTANCE(&g_instance_one), "create 0 = %d", r);
  CHECK(g_chain[0].link_advanced, "pLayerInfo not advanced before forwarding");
  r = layer_create_instance(1, &g_instance_two, VK_SUCCESS, NULL);
  REQUIRE(r == VK_SUCCESS, "create 1 = %d", r);
  CHECK(via_gipa(&g_instance_one) == SENTINEL(0), "instance one lost its chain");
  CHECK(via_gipa(&g_instance_two) == SENTINEL(1), "instance two lost its chain");

  static mock_handle_t failed = {&g_key_none};
  r = layer_create_instance(1, &failed, VK_ERROR_OUT_OF_HOST_MEMORY, NULL);
  CHECK(r == VK_ERROR_OUT_OF_HOST_MEMORY, "failed create = %d", r);
  CHECK(via_gipa(&failed) == SENTINEL(0), "a failed create was registered");

  /* no link info: refuse, forward nothing */
  PFN_vkCreateInstance create = LAYER_FN(VK_NULL_HANDLE, vkCreateInstance);
  PFN_vkCreateDevice create_device = LAYER_FN(VK_NULL_HANDLE, vkCreateDevice);
  REQUIRE(create && create_device, "create entry points missing");
  VkInstanceCreateInfo bare = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  VkInstance none = VK_NULL_HANDLE;
  r = create(&bare, NULL, &none);
  CHECK(r == VK_ERROR_INITIALIZATION_FAILED, "instance without a chain = %d", r);
  VkDeviceCreateInfo bare_device = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  VkDevice no_device = VK_NULL_HANDLE;
  r = create_device(MOCK_PHYS(&g_phys_one), &bare_device, NULL, &no_device);
  CHECK(r == VK_ERROR_INITIALIZATION_FAILED, "device without a chain = %d", r);

  /* devices; the first one also fills the fallback cache with chain 0 */
  r = layer_create_device(0, &g_phys_one, &g_device_one, VK_SUCCESS, NULL);
  REQUIRE(r == VK_SUCCESS, "create device 0 = %d", r);
  CHECK(g_chain[0].link_advanced, "device pLayerInfo not advanced");
  CHECK(g_chain[0].create_device_looked_up_with == MOCK_INSTANCE(&g_instance_one),
        "vkCreateDevice looked up with %p, not the owning instance",
        (void *)g_chain[0].create_device_looked_up_with);
  r = layer_create_device(1, &g_phys_two, &g_device_two, VK_SUCCESS, NULL);
  REQUIRE(r == VK_SUCCESS, "create device 1 = %d", r);
  CHECK(g_chain[1].create_device_looked_up_with == MOCK_INSTANCE(&g_instance_two),
        "vkCreateDevice of the second instance looked up with the wrong one");
  CHECK(via_gdpa(&g_device_one) == SENTINEL(0), "device one lost its chain");
  CHECK(via_gdpa(&g_device_two) == SENTINEL(1), "device two lost its chain");

  /* destroy forwards while the entry is still there, then drops it */
  g_chain[1].during_destroy_device = probe_device_two;
  layer_destroy_device(&g_device_two);
  CHECK(g_chain[1].destroy_device_calls == 1, "destroy device not forwarded");
  CHECK(g_seen_in_destroy == SENTINEL(1), "device entry removed before forwarding");
  CHECK(via_gdpa(&g_device_two) == SENTINEL(0), "device entry still there after destroy");

  g_chain[1].during_destroy_instance = probe_instance_two;
  layer_destroy_instance(&g_instance_two);
  CHECK(g_chain[1].destroy_instance_calls == 1, "destroy instance not forwarded");
  CHECK(g_seen_in_destroy == SENTINEL(1), "instance entry removed before forwarding");
  CHECK(via_gipa(&g_instance_two) == SENTINEL(0), "instance entry still there after destroy");
  g_chain[1].during_destroy_instance = NULL;
  g_chain[1].during_destroy_device = NULL;

  /* handle reuse between the forward and the removal */
  r = layer_create_instance(1, &g_instance_two, VK_SUCCESS, NULL);
  REQUIRE(r == VK_SUCCESS, "re-create 1 = %d", r);
  g_chain[0].during_destroy_device = reuse_device_one;
  layer_destroy_device(&g_device_one);
  CHECK(via_gdpa(&g_device_one) == SENTINEL(1), "destroy removed the new device with the old handle");
  g_chain[0].during_destroy_instance = reuse_instance_one;
  layer_destroy_instance(&g_instance_one);
  CHECK(via_gipa(&g_instance_one) == SENTINEL(1), "destroy removed the new instance with the old handle");

  PFN_vkDestroyInstance destroy = LAYER_FN(VK_NULL_HANDLE, vkDestroyInstance);
  PFN_vkDestroyDevice destroy_device = (PFN_vkDestroyDevice)g_gdpa(MOCK_DEVICE(&g_device_one), "vkDestroyDevice");
  REQUIRE(destroy && destroy_device, "destroy entry points missing");
  int before = g_chain[0].destroy_instance_calls + g_chain[1].destroy_instance_calls;
  int before_device = g_chain[0].destroy_device_calls + g_chain[1].destroy_device_calls;
  destroy(VK_NULL_HANDLE, NULL);
  destroy_device(VK_NULL_HANDLE, NULL);
  CHECK(before == g_chain[0].destroy_instance_calls + g_chain[1].destroy_instance_calls &&
            before_device == g_chain[0].destroy_device_calls + g_chain[1].destroy_device_calls,
        "destroying VK_NULL_HANDLE was forwarded");

  /* the layer's own entry points, by both lookups */
  const char *instance_names[] = {"vkGetInstanceProcAddr", "vkCreateInstance", "vkDestroyInstance",
                                  "vkCreateDevice", "vkDestroyDevice", "vkGetDeviceProcAddr"};
  for (int i = 0; i < 6; i++) {
    PFN_vkVoidFunction f = g_gipa(MOCK_INSTANCE(&g_instance_two), instance_names[i]);
    CHECK(f != NULL && f != SENTINEL(0) && f != SENTINEL(1), "GIPA does not hook %s", instance_names[i]);
  }
  CHECK(g_gdpa(MOCK_DEVICE(&g_device_one), "vkGetDeviceProcAddr") == (PFN_vkVoidFunction)g_gdpa,
        "GDPA does not return itself");
  /* the memory properties are the layer's (V3); anything it does not hook passes */
  CHECK(g_gdpa(MOCK_DEVICE(&g_device_one), "vkAllocateMemory") == SENTINEL(1),
        "vkAllocateMemory is not passed through");
  CHECK(g_gipa(MOCK_INSTANCE(&g_instance_two), "vkGetPhysicalDeviceFeatures") == SENTINEL(1),
        "vkGetPhysicalDeviceFeatures is not passed through");
  const char *memory_names[] = {"vkGetPhysicalDeviceMemoryProperties", "vkGetPhysicalDeviceMemoryProperties2",
                                "vkGetPhysicalDeviceMemoryProperties2KHR"};
  for (int i = 0; i < 3; i++) {
    PFN_vkVoidFunction f = g_gipa(MOCK_INSTANCE(&g_instance_two), memory_names[i]);
    CHECK(f != NULL && f != SENTINEL(0) && f != SENTINEL(1), "GIPA does not hook %s", memory_names[i]);
  }
  return vk_test_report("test_vk_dispatch");
}
