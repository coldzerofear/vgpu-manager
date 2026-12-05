/*
 * Copyright (c) 2026, vgpu-manager authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* An application that opens a Vulkan driver itself and looks its entry points
 * up gets the library's, which run the layer over the driver; the loader,
 * looking the same names up to build its chain, gets the driver's. The
 * preloaded library's dlsym decides, the way it does for the CUDA names.
 *
 * Runs itself twice with the library preloaded, with VGPU_VULKAN_ENABLE=1 and
 * without. No GPU. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>

#include "vk_test.h"

static const char *const k_entries[] = {"vk_icdGetInstanceProcAddr", "vk_icdGetPhysicalDeviceProcAddr",
                                        "vkGetInstanceProcAddr", "vkCreateInstance"};
static const char *const k_plain[] = {"vk_icdNegotiateLoaderICDInterfaceVersion", "vkEnumerateInstanceVersion"};
#define N(a) (sizeof(a) / sizeof(a[0]))

static int in_object(const void *addr, const char *soname) {
  Dl_info info;
  return addr && dladdr(addr, &info) && info.dli_fname && strstr(info.dli_fname, soname);
}

static void checks(int enabled) {
  CHECK(in_object(dlsym(RTLD_DEFAULT, "nvmlInit"), "libvgpu-control"), "the interceptor is not active");
  void *icd = dlopen(VGPU_FAKE_ICD_PATH, RTLD_NOW | RTLD_LOCAL);
  REQUIRE(icd != NULL, "dlopen: %s", dlerror());
  void *as_loader = dlopen(VGPU_LOADER_CALLER_PATH, RTLD_NOW | RTLD_LOCAL);
  REQUIRE(as_loader != NULL, "dlopen: %s", dlerror());
  void *(*loader_dlsym)(void *, const char *) =
      (void *(*)(void *, const char *))dlsym(as_loader, "loader_caller_dlsym");
  REQUIRE(loader_dlsym != NULL, "no loader_caller_dlsym");

  for (size_t i = 0; i < N(k_entries); i++) {
    void *got = dlsym(icd, k_entries[i]);
    if (enabled) {
      CHECK(in_object(got, "libvgpu-control"), "%s of a driver, asked by the application: not wrapped",
            k_entries[i]);
    } else {
      CHECK(in_object(got, "fake_icd"), "%s wrapped without VGPU_VULKAN_ENABLE=1", k_entries[i]);
    }
    CHECK(in_object(loader_dlsym(icd, k_entries[i]), "fake_icd"), "%s asked by the loader: wrapped",
          k_entries[i]);
  }
  for (size_t i = 0; i < N(k_plain); i++) {
    CHECK(in_object(dlsym(icd, k_plain[i]), "fake_icd"), "%s wrapped", k_plain[i]);
  }
  /* the same names in a library that is not a driver (it lacks the ICD
   * interface): the loader's own exports, for one */
  void *loader = dlopen(VGPU_FAKE_VULKAN_PATH, RTLD_NOW | RTLD_LOCAL);
  REQUIRE(loader != NULL, "dlopen: %s", dlerror());
  CHECK(in_object(dlsym(loader, "vkGetInstanceProcAddr"), "fake_vulkan"), "the loader's export wrapped");
  CHECK(in_object(dlsym(loader, "vkCreateInstance"), "fake_vulkan"), "the loader's export wrapped");
}

static int run(char **argv, const char *mode, int enabled) {
  pid_t child = fork();
  REQUIRE(child >= 0, "fork");
  if (child == 0) {
    setenv("LD_PRELOAD", VGPU_SO_PATH, 1);
    if (enabled) {
      setenv("VGPU_VULKAN_ENABLE", "1", 1);
    } else {
      unsetenv("VGPU_VULKAN_ENABLE");
    }
    char *args[] = {argv[0], (char *)mode, NULL};
    execv("/proc/self/exe", args);
    _exit(127);
  }
  int status;
  REQUIRE(waitpid(child, &status, 0) == child, "waitpid");
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the %s run failed (status 0x%x)", mode, status);
  return 0;
}

int main(int argc, char **argv) {
#ifdef VGPU_SANITIZED
  (void)argc;
  (void)argv;
  (void)checks;
  (void)run;
  puts("SKIP: a sanitized library does not export dlsym");
  return 77;
#else
  if (argc == 2) {
    checks(strcmp(argv[1], "enabled") == 0);
    return vk_test_report(argv[1]);
  }
  run(argv, "enabled", 1);
  run(argv, "disabled", 0);
  return vk_test_report("test_vk_icd_dlsym");
#endif
}
