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

/* Two short linked lists under one mutex: a process holds a handful of Vulkan
 * instances and devices, and they are looked up when function pointers are
 * resolved, not on a hot path. */
#include <pthread.h>
#include <stdlib.h>

#include "include/vulkan/dispatch.h"

typedef struct instance_node {
  vgpu_vk_instance_t entry;
  struct instance_node *next;
} instance_node_t;

typedef struct device_node {
  vgpu_vk_device_t entry;
  struct device_node *next;
} device_node_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_atfork_once = PTHREAD_ONCE_INIT;
static instance_node_t *g_instances;
static device_node_t *g_devices;
static uint64_t g_last_id;

/* The child has only the forking thread. Whoever held the mutex does not exist
 * there, so it is reinitialised, not unlocked. The lists stay as they were:
 * additions publish a complete node with one pointer store, and removals unlink
 * with one, so they are walkable at whatever instant the fork happened. */
static void reset_lock_in_child(void) { pthread_mutex_init(&g_lock, NULL); }

/* Registered on first use rather than from a constructor, which this library
 * must not have (hack/check_no_constructors.sh). */
static void register_atfork(void) { (void)pthread_atfork(NULL, NULL, reset_lock_in_child); }

void vgpu_vk_dispatch_lock(void) {
  pthread_once(&g_atfork_once, register_atfork);
  pthread_mutex_lock(&g_lock);
}

void vgpu_vk_dispatch_unlock(void) { pthread_mutex_unlock(&g_lock); }

int vgpu_vk_instance_add(const vgpu_vk_instance_t *entry) {
  instance_node_t *node = malloc(sizeof(*node));
  if (node == NULL) {
    return -1;
  }
  node->entry = *entry;
  vgpu_vk_dispatch_lock();
  node->entry.id = ++g_last_id;
  node->next = g_instances;
  __atomic_store_n(&g_instances, node, __ATOMIC_RELEASE);
  vgpu_vk_dispatch_unlock();
  return 0;
}

int vgpu_vk_device_add(const vgpu_vk_device_t *entry) {
  device_node_t *node = malloc(sizeof(*node));
  if (node == NULL) {
    return -1;
  }
  node->entry = *entry;
  vgpu_vk_dispatch_lock();
  node->entry.id = ++g_last_id;
  node->next = g_devices;
  __atomic_store_n(&g_devices, node, __ATOMIC_RELEASE);
  vgpu_vk_dispatch_unlock();
  return 0;
}

int vgpu_vk_instance_find(VkInstance instance, vgpu_vk_instance_t *out) {
  int found = 0;
  vgpu_vk_dispatch_lock();
  for (const instance_node_t *n = g_instances; n != NULL; n = n->next) {
    if (n->entry.instance == instance) {
      *out = n->entry;
      found = 1;
      break;
    }
  }
  vgpu_vk_dispatch_unlock();
  return found;
}

int vgpu_vk_instance_find_by_key(const void *key, vgpu_vk_instance_t *out) {
  int found = 0;
  vgpu_vk_dispatch_lock();
  for (const instance_node_t *n = g_instances; n != NULL; n = n->next) {
    if (n->entry.key == key) {
      *out = n->entry;
      found = 1;
      break;
    }
  }
  vgpu_vk_dispatch_unlock();
  return found;
}

int vgpu_vk_device_find(VkDevice device, vgpu_vk_device_t *out) {
  int found = 0;
  vgpu_vk_dispatch_lock();
  for (const device_node_t *n = g_devices; n != NULL; n = n->next) {
    if (n->entry.device == device) {
      *out = n->entry;
      found = 1;
      break;
    }
  }
  vgpu_vk_dispatch_unlock();
  return found;
}

int vgpu_vk_device_find_by_key(const void *key, vgpu_vk_device_t *out) {
  int found = 0;
  vgpu_vk_dispatch_lock();
  for (const device_node_t *n = g_devices; n != NULL; n = n->next) {
    if (n->entry.key == key) {
      *out = n->entry;
      found = 1;
      break;
    }
  }
  vgpu_vk_dispatch_unlock();
  return found;
}

void vgpu_vk_instance_remove(uint64_t id) {
  instance_node_t *gone = NULL;
  vgpu_vk_dispatch_lock();
  for (instance_node_t **p = &g_instances; *p != NULL; p = &(*p)->next) {
    if ((*p)->entry.id == id) {
      gone = *p;
      __atomic_store_n(p, gone->next, __ATOMIC_RELEASE);
      break;
    }
  }
  vgpu_vk_dispatch_unlock();
  free(gone);
}

void vgpu_vk_device_remove(uint64_t id) {
  device_node_t *gone = NULL;
  vgpu_vk_dispatch_lock();
  for (device_node_t **p = &g_devices; *p != NULL; p = &(*p)->next) {
    if ((*p)->entry.id == id) {
      gone = *p;
      __atomic_store_n(p, gone->next, __ATOMIC_RELEASE);
      break;
    }
  }
  vgpu_vk_dispatch_unlock();
  free(gone);
}
