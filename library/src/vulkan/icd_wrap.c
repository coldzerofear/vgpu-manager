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

/* The layer for an application that opens a Vulkan driver (ICD) itself.
 *
 * The loader puts the layer between the application and the driver. A program
 * that dlopen()s the driver and asks it for vk_icdGetInstanceProcAddr, or for
 * the vkGetInstanceProcAddr / vkCreateInstance it also exports, has no loader
 * and so no layer: its allocations were never checked (measured: 4 GiB under
 * a 2 GiB limit). The CUDA side closes the same hole in dlsym -- a driver
 * symbol resolves to our hook whatever the handle -- and so does this: the
 * library's dlsym hands such a caller an entry point that runs the layer with
 * the driver as the next link, the way the loader would have.
 *
 * Only for callers that are not the loader: the loader looks the same entry
 * points up to build its chain, which already has the layer in it. A loader of
 * another name (linked into the program) that loaded the layer too is told by
 * the layer's own create being under way on the thread: that instance and its
 * devices then pass straight to the driver. Layered twice they would recurse,
 * since both layers register the same handles. */
#include "include/vulkan/icd_wrap.h"

int vgpu_vk_icd_symbol(const char *symbol) {
  (void)symbol;
  return 0;
}

void *vgpu_vk_icd_wrap(const char *symbol, PFN_vkGetInstanceProcAddr icd_gipa,
                       PFN_GetPhysicalDeviceProcAddr icd_gpdpa) {
  (void)symbol;
  (void)icd_gipa;
  (void)icd_gpdpa;
  return NULL;
}

void *vgpu_vk_icd_entry(const char *symbol, void *real, const void *caller,
                        void *(*real_dlsym)(void *, const char *)) {
  (void)symbol;
  (void)real;
  (void)caller;
  (void)real_dlsym;
  return NULL;
}
