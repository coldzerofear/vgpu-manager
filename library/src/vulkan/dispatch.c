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

#include <pthread.h>

#include "include/vulkan/dispatch.h"

/* Not implemented yet: a bare mutex, no fork handling, nothing registered. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

void vgpu_vk_dispatch_lock(void) { pthread_mutex_lock(&g_lock); }
void vgpu_vk_dispatch_unlock(void) { pthread_mutex_unlock(&g_lock); }

int vgpu_vk_instance_add(const vgpu_vk_instance_t *entry) {
  (void)entry;
  return -1;
}

int vgpu_vk_device_add(const vgpu_vk_device_t *entry) {
  (void)entry;
  return -1;
}

static int find_nothing(void) {
  vgpu_vk_dispatch_lock();
  vgpu_vk_dispatch_unlock();
  return 0;
}

int vgpu_vk_instance_find(VkInstance instance, vgpu_vk_instance_t *out) {
  (void)instance;
  (void)out;
  return find_nothing();
}

int vgpu_vk_instance_find_by_key(const void *key, vgpu_vk_instance_t *out) {
  (void)key;
  (void)out;
  return find_nothing();
}

int vgpu_vk_device_find(VkDevice device, vgpu_vk_device_t *out) {
  (void)device;
  (void)out;
  return find_nothing();
}

void vgpu_vk_instance_remove(uint64_t id) { (void)id; }
void vgpu_vk_device_remove(uint64_t id) { (void)id; }
