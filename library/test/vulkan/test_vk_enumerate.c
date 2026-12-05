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

/* The four vkEnumerate*Properties of a layer, which the loader and some engines
 * query through GIPA before there is any instance. */
#include "mock_chain.h"

static const char *const k_names[] = {
    "vkEnumerateInstanceExtensionProperties", "vkEnumerateInstanceLayerProperties",
    "vkEnumerateDeviceExtensionProperties", "vkEnumerateDeviceLayerProperties"};

int main(void) {
  layer_open();
  for (int i = 0; i < 4; i++) {
    CHECK(g_gipa(VK_NULL_HANDLE, k_names[i]) != NULL, "GIPA(NULL, %s) = NULL", k_names[i]);
  }
  CHECK(g_gipa(VK_NULL_HANDLE, "vkSomething") == NULL, "unknown global name resolved");

  PFN_vkEnumerateInstanceExtensionProperties inst_ext =
      LAYER_FN(VK_NULL_HANDLE, vkEnumerateInstanceExtensionProperties);
  PFN_vkEnumerateInstanceLayerProperties inst_layer =
      LAYER_FN(VK_NULL_HANDLE, vkEnumerateInstanceLayerProperties);
  REQUIRE(inst_ext && inst_layer, "instance enumerators missing");

  uint32_t n = 7;
  VkResult r = inst_ext(VGPU_VK_LAYER_NAME, &n, NULL);
  CHECK(r == VK_SUCCESS && n == 0, "own name: %d count %u", r, n);
  /* SUCCESS with zero here would hide the driver's instance extensions */
  r = inst_ext(NULL, &n, NULL);
  CHECK(r == VK_ERROR_LAYER_NOT_PRESENT, "NULL layer name = %d", r);
  r = inst_ext("VK_LAYER_other", &n, NULL);
  CHECK(r == VK_ERROR_LAYER_NOT_PRESENT, "other layer name = %d", r);

  n = 7;
  r = inst_layer(&n, NULL);
  CHECK(r == VK_SUCCESS && n == 1, "layer count query: %d %u", r, n);
  VkLayerProperties props[4];
  memset(props, 0, sizeof(props));
  n = 0;
  r = inst_layer(&n, props);
  CHECK(r == VK_INCOMPLETE && n == 0, "capacity 0: %d %u", r, n);
  n = 4;
  r = inst_layer(&n, props);
  CHECK(r == VK_SUCCESS && n == 1, "capacity 4: %d %u", r, n);
  CHECK(strcmp(props[0].layerName, VGPU_VK_LAYER_NAME) == 0, "name '%s'", props[0].layerName);
  CHECK(props[0].specVersion == VK_HEADER_VERSION_COMPLETE, "specVersion %u", props[0].specVersion);
  CHECK(props[0].implementationVersion == VGPU_VK_LAYER_IMPLEMENTATION_VERSION, "implVersion %u",
        props[0].implementationVersion);

  r = layer_create_instance(0, &g_instance_one, VK_SUCCESS, NULL);
  REQUIRE(r == VK_SUCCESS, "create instance = %d", r);
  PFN_vkEnumerateDeviceExtensionProperties dev_ext =
      LAYER_FN(MOCK_INSTANCE(&g_instance_one), vkEnumerateDeviceExtensionProperties);
  PFN_vkEnumerateDeviceLayerProperties dev_layer =
      LAYER_FN(MOCK_INSTANCE(&g_instance_one), vkEnumerateDeviceLayerProperties);
  REQUIRE(dev_ext && dev_layer, "device enumerators missing");

  n = 7;
  r = dev_ext(MOCK_PHYS(&g_phys_one), VGPU_VK_LAYER_NAME, &n, NULL);
  CHECK(r == VK_SUCCESS && n == 0, "device ext, own name: %d %u", r, n);
  CHECK(g_chain[0].enum_extension_calls == 0, "own name was forwarded");
  r = dev_ext(MOCK_PHYS(&g_phys_one), NULL, &n, NULL);
  CHECK(r == VK_SUCCESS && n == MOCK_DEVICE_EXTENSIONS, "device ext, NULL: %d %u", r, n);
  r = dev_ext(MOCK_PHYS(&g_phys_one), "VK_LAYER_other", &n, NULL);
  CHECK(r == VK_SUCCESS && n == MOCK_DEVICE_EXTENSIONS, "device ext, other: %d %u", r, n);
  CHECK(g_chain[0].enum_extension_calls == 2, "forwarded %d times", g_chain[0].enum_extension_calls);

  r = dev_layer(MOCK_PHYS(&g_phys_one), &n, NULL);
  CHECK(r == VK_SUCCESS && n == MOCK_DEVICE_LAYERS, "device layers: %d %u", r, n);
  CHECK(g_chain[0].enum_layer_calls == 1, "not forwarded");

  /* a physical device of no registered instance */
  n = 7;
  r = dev_layer(MOCK_PHYS(&g_phys_unknown), &n, NULL);
  CHECK(r == VK_SUCCESS && n == 0, "device layers, unknown device: %d %u", r, n);
  n = 7;
  r = dev_ext(MOCK_PHYS(&g_phys_unknown), NULL, &n, NULL);
  CHECK(r != VK_SUCCESS, "device ext of an unknown device succeeded");
  CHECK(g_chain[0].enum_extension_calls == 2 && g_chain[0].enum_layer_calls == 1,
        "unknown device forwarded to somebody else's chain");
  return vk_test_report("test_vk_enumerate");
}
