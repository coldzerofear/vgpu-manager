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

/* The preloaded dlsym interceptor must leave Vulkan names alone: an application
 * doing dlsym(RTLD_DEFAULT, "vkGetInstanceProcAddr") has to get the loader's,
 * never this layer's. A stand-in libvulkan provides the "real" definitions.
 *
 * Re-execs itself once with LD_PRELOAD=libvgpu-control.so. No GPU. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <unistd.h>

#include "vk_test.h"

static const char *const k_names[] = {
    "vkGetInstanceProcAddr", "vkGetDeviceProcAddr",
    "vkCreateInstance",      "vkDestroyInstance",
    "vkAllocateMemory",      "vkEnumerateInstanceExtensionProperties"};
#define NNAMES (sizeof(k_names) / sizeof(k_names[0]))

static int in_object(const void *addr, const char *soname) {
  Dl_info info;
  return addr && dladdr(addr, &info) && info.dli_fname && strstr(info.dli_fname, soname);
}

int main(int argc, char **argv) {
  (void)argc;
#ifdef VGPU_SANITIZED
  (void)argv;
  (void)k_names;
  (void)in_object;
  puts("SKIP: a sanitized library does not export dlsym");
  return 77;
#else
  if (getenv("VGPU_VK_DLSYM_PRELOADED") == NULL) {
    setenv("LD_PRELOAD", VGPU_SO_PATH, 1);
    setenv("VGPU_VK_DLSYM_PRELOADED", "1", 1);
    execv("/proc/self/exe", argv);
    perror("execv");
    return 1;
  }
  /* controls: the interceptor is in front, and the library has its one Vulkan
   * export -- without these every check below would pass on a bare process */
  CHECK(in_object(dlsym(RTLD_DEFAULT, "nvmlInit"), "libvgpu-control"),
        "the interceptor is not active");
  CHECK(in_object(dlsym(RTLD_DEFAULT, "vkNegotiateLoaderLayerInterfaceVersion"), "libvgpu-control"),
        "vkNegotiateLoaderLayerInterfaceVersion does not resolve to the library");

  for (size_t i = 0; i < NNAMES; i++) {
    CHECK(dlsym(RTLD_DEFAULT, k_names[i]) == NULL, "%s resolves with no loader present", k_names[i]);
    CHECK(dlsym(RTLD_NEXT, k_names[i]) == NULL, "RTLD_NEXT %s resolves with no loader present",
          k_names[i]);
  }
  void *loader = dlopen(VGPU_FAKE_VULKAN_PATH, RTLD_NOW | RTLD_GLOBAL);
  REQUIRE(loader != NULL, "dlopen: %s", dlerror());
  for (size_t i = 0; i < NNAMES; i++) {
    CHECK(in_object(dlsym(loader, k_names[i]), "fake_vulkan"), "%s by handle", k_names[i]);
    CHECK(in_object(dlsym(RTLD_DEFAULT, k_names[i]), "fake_vulkan"), "%s by RTLD_DEFAULT", k_names[i]);
    CHECK(in_object(dlsym(RTLD_NEXT, k_names[i]), "fake_vulkan"), "%s by RTLD_NEXT", k_names[i]);
  }
  return vk_test_report("test_vk_dlsym");
#endif
}
