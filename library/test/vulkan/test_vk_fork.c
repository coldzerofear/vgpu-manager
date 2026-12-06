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

/* fork() while another thread holds the layer's registry lock: lupine-server
 * forks per connection, and the child must be able to enter the layer again. */
#include <pthread.h>
#include <semaphore.h>
#include <sys/wait.h>
#include <unistd.h>

#include "include/vulkan/dispatch.h"

#include "mock_chain.h"

static sem_t g_held, g_release;

static void *holder(void *arg) {
  (void)arg;
  vgpu_vk_dispatch_lock();
  sem_post(&g_held);
  sem_wait(&g_release);
  vgpu_vk_dispatch_unlock();
  return NULL;
}

int main(void) {
  layer_open();
  VkResult r = layer_create_instance(0, &g_instance_one, VK_SUCCESS, NULL);
  REQUIRE(r == VK_SUCCESS, "create = %d", r);
  REQUIRE(sem_init(&g_held, 0, 0) == 0 && sem_init(&g_release, 0, 0) == 0, "sem_init");

  pthread_t t;
  REQUIRE(pthread_create(&t, NULL, holder, NULL) == 0, "pthread_create");
  sem_wait(&g_held);
  fflush(NULL);
  pid_t child = fork();
  REQUIRE(child >= 0, "fork");
  if (child == 0) {
    alarm(10); /* a child stuck on the inherited mutex dies of SIGALRM */
    vgpu_vk_instance_t entry;
    int found = vgpu_vk_instance_find(MOCK_INSTANCE(&g_instance_one), &entry);
    PFN_vkVoidFunction f = via_gipa(&g_instance_one);
    VkResult rc = layer_create_instance(1, &g_instance_two, VK_SUCCESS, NULL);
    int ok = found && f == SENTINEL(0) && rc == VK_SUCCESS && via_gipa(&g_instance_two) == SENTINEL(1);
    if (!ok) fprintf(stderr, "child: found=%d forwarded=%d create=%d\n", found, f == SENTINEL(0), rc);
    _exit(ok ? 0 : 1);
  }
  sem_post(&g_release);
  pthread_join(t, NULL);
  int status = 0;
  REQUIRE(waitpid(child, &status, 0) == child, "waitpid");
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "child could not re-enter the layer (status 0x%x%s)", status,
        WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM ? ", deadlocked" : "");

  /* the parent's lock is unaffected */
  CHECK(via_gipa(&g_instance_one) == SENTINEL(0), "parent lost its registration");
  return vk_test_report("test_vk_fork");
}
