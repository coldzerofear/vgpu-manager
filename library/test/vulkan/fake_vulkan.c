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

/* Stands in for libvulkan.so.1 (it carries that soname). test_vk_dlsym only
 * needs it to own the names; test_vk_physdev loads it RTLD_LOCAL, the way volk
 * does, and lets the layer ask it for the instance extensions. */
#include <string.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

int fake_vulkan_enumerations;

void vkGetInstanceProcAddr(void) {}
void vkGetDeviceProcAddr(void) {}
void vkCreateInstance(void) {}
void vkDestroyInstance(void) {}
void vkAllocateMemory(void) {}

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char *layer,
                                                                      uint32_t *count,
                                                                      VkExtensionProperties *props) {
  static const char *const names[] = {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
                                      VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME};
  const uint32_t n = sizeof(names) / sizeof(names[0]);
  (void)layer;
  fake_vulkan_enumerations++;
  if (props == NULL) {
    *count = n;
    return VK_SUCCESS;
  }
  uint32_t i = 0;
  for (; i < *count && i < n; i++) {
    memset(&props[i], 0, sizeof(props[i]));
    strcpy(props[i].extensionName, names[i]);
  }
  *count = i;
  return i < n ? VK_INCOMPLETE : VK_SUCCESS;
}
