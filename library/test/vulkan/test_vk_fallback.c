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

/* GIPA / GDPA with a handle the layer never registered (a driver calling back
 * from inside create, a handle wrapped by a layer above) must not return NULL:
 * callers fill dispatch tables with the result and jump through it. First the
 * chain this thread is creating on, otherwise the first chain that ever created
 * successfully. */
#include <pthread.h>

#include "mock_chain.h"

static PFN_vkVoidFunction g_seen_in_create, g_seen_by_other_thread;

static void probe_gipa(void) { g_seen_in_create = via_gipa(&g_unregistered); }
static void probe_gdpa(void) { g_seen_in_create = via_gdpa(&g_unregistered); }

static void *other_thread_gipa(void *arg) {
  (void)arg;
  g_seen_by_other_thread = via_gipa(&g_unregistered);
  return NULL;
}
static void *other_thread_gdpa(void *arg) {
  (void)arg;
  g_seen_by_other_thread = via_gdpa(&g_unregistered);
  return NULL;
}

static void run_thread(void *(*fn)(void *)) {
  pthread_t t;
  REQUIRE(pthread_create(&t, NULL, fn, NULL) == 0, "pthread_create");
  pthread_join(t, NULL);
}

static void probe_gipa_two_threads(void) {
  probe_gipa();
  run_thread(other_thread_gipa);
}
static void probe_gdpa_two_threads(void) {
  probe_gdpa();
  run_thread(other_thread_gdpa);
}

int main(void) {
  layer_open();
  CHECK(via_gipa(&g_unregistered) == NULL, "GIPA fallback before any create");
  CHECK(via_gdpa(&g_unregistered) == NULL, "GDPA fallback before any create");

  /* instances: during the first create only the pending chain can answer */
  g_chain[0].during_create_instance = probe_gipa;
  VkResult r = layer_create_instance(0, &g_instance_one, VK_SUCCESS, NULL);
  REQUIRE(r == VK_SUCCESS, "create 0 = %d", r);
  CHECK(g_seen_in_create == SENTINEL(0), "pending GIPA not used during create");
  CHECK(via_gipa(&g_unregistered) == SENTINEL(0), "cached GIPA not used after create");

  g_chain[1].during_create_instance = probe_gipa_two_threads;
  r = layer_create_instance(1, &g_instance_two, VK_SUCCESS, NULL);
  REQUIRE(r == VK_SUCCESS, "create 1 = %d", r);
  CHECK(g_seen_in_create == SENTINEL(1), "pending GIPA must win over the cache");
  CHECK(g_seen_by_other_thread == SENTINEL(0), "pending GIPA leaked into another thread");
  CHECK(via_gipa(&g_unregistered) == SENTINEL(0), "the cache is written once");

  g_chain[1].during_create_instance = NULL;
  r = layer_create_instance(1, &g_instance_two, VK_ERROR_INCOMPATIBLE_DRIVER, NULL);
  CHECK(r == VK_ERROR_INCOMPATIBLE_DRIVER, "failed create = %d", r);
  CHECK(via_gipa(&g_unregistered) == SENTINEL(0), "pending GIPA survived a failed create");

  /* devices, the same */
  g_chain[0].during_create_device = probe_gdpa;
  r = layer_create_device(0, &g_phys_one, &g_device_one, VK_SUCCESS, NULL);
  REQUIRE(r == VK_SUCCESS, "create device 0 = %d", r);
  CHECK(g_seen_in_create == SENTINEL(0), "pending GDPA not used during create");
  CHECK(via_gdpa(&g_unregistered) == SENTINEL(0), "cached GDPA not used after create");

  g_chain[1].during_create_device = probe_gdpa_two_threads;
  r = layer_create_device(1, &g_phys_two, &g_device_two, VK_SUCCESS, NULL);
  REQUIRE(r == VK_SUCCESS, "create device 1 = %d", r);
  CHECK(g_seen_in_create == SENTINEL(1), "pending GDPA must win over the cache");
  CHECK(g_seen_by_other_thread == SENTINEL(0), "pending GDPA leaked into another thread");
  CHECK(via_gdpa(&g_unregistered) == SENTINEL(0), "the cache is written once");

  CHECK(g_gipa(VK_NULL_HANDLE, "vkSomething") == NULL, "NULL instance is not an unregistered handle");
  CHECK(g_gdpa(VK_NULL_HANDLE, "vkSomething") == NULL, "NULL device is not an unregistered handle");
  return vk_test_report("test_vk_fallback");
}
