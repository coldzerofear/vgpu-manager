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

#include "include/vulkan/physdev.h"

/* Not implemented yet. */
void vgpu_vk_physdev_scan(const vgpu_vk_instance_t *instance) { (void)instance; }
int vgpu_vk_physdev_host_index(VkPhysicalDevice physical) {
  (void)physical;
  return VGPU_VK_UNRESOLVED;
}
void vgpu_vk_physdev_forget(uint64_t instance_id) { (void)instance_id; }
