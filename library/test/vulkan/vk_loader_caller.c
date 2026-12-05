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

/* Built as a file named libvulkan.so: a dlsym made from here is the loader's,
 * as far as the library can tell (test_vk_icd_dlsym). */
#include <dlfcn.h>

/* Not a tail call, or the caller dlsym sees would be the test itself. */
__attribute__((noinline)) void *loader_caller_dlsym(void *handle, const char *symbol) {
  void *volatile found = dlsym(handle, symbol);
  return found;
}
