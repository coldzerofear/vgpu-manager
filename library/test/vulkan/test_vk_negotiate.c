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

/* Loader <-> layer negotiation, against the built libvgpu-control.so: this is
 * the one symbol the loader looks up by name.
 *
 * RTLD_LAZY: the library references GLIBC_PRIVATE symbols that only resolve on
 * the preload path, and nothing here reaches them. */
#include <dlfcn.h>

#include <vulkan/vk_layer.h>

#include "vk_test.h"

static int in_library(const void *addr) {
  Dl_info info;
  return addr && dladdr(addr, &info) && info.dli_fname && strstr(info.dli_fname, "libvgpu-control");
}

int main(void) {
  void *so = dlopen(VGPU_SO_PATH, RTLD_LAZY | RTLD_LOCAL);
  REQUIRE(so != NULL, "dlopen %s: %s", VGPU_SO_PATH, dlerror());
  PFN_vkNegotiateLoaderLayerInterfaceVersion negotiate =
      (PFN_vkNegotiateLoaderLayerInterfaceVersion)dlsym(so, "vkNegotiateLoaderLayerInterfaceVersion");
  REQUIRE(negotiate != NULL, "vkNegotiateLoaderLayerInterfaceVersion is not exported");

  /* no v1 fallback names: a preloaded process using Vulkan would bind them */
  CHECK(dlsym(so, "vkGetInstanceProcAddr") == NULL, "vkGetInstanceProcAddr is exported");
  CHECK(dlsym(so, "vkGetDeviceProcAddr") == NULL, "vkGetDeviceProcAddr is exported");

  VkResult r = negotiate(NULL);
  CHECK(r != VK_SUCCESS, "NULL struct accepted");

  VkNegotiateLayerInterface v1 = {.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT,
                                  .loaderLayerInterfaceVersion = 1};
  r = negotiate(&v1);
  CHECK(r == VK_ERROR_INITIALIZATION_FAILED, "interface version 1 = %d", r);
  CHECK(v1.pfnGetInstanceProcAddr == NULL && v1.pfnGetDeviceProcAddr == NULL,
        "pointers written for a refused version");

  const uint32_t offered[] = {2, 5};
  for (int i = 0; i < 2; i++) {
    VkNegotiateLayerInterface n = {.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT,
                                   .loaderLayerInterfaceVersion = offered[i]};
    n.pfnGetPhysicalDeviceProcAddr = (PFN_GetPhysicalDeviceProcAddr)&in_library;
    r = negotiate(&n);
    CHECK(r == VK_SUCCESS, "version %u = %d", offered[i], r);
    CHECK(n.loaderLayerInterfaceVersion == 2, "version %u answered with %u", offered[i],
          n.loaderLayerInterfaceVersion);
    CHECK(in_library((void *)n.pfnGetInstanceProcAddr), "GIPA not filled from the library");
    CHECK(in_library((void *)n.pfnGetDeviceProcAddr), "GDPA not filled from the library");
    CHECK(n.pfnGetPhysicalDeviceProcAddr == NULL, "pfnGetPhysicalDeviceProcAddr not cleared");
  }
  return vk_test_report("test_vk_negotiate");
}
