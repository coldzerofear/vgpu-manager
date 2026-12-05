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

/* The layer over a driver opened without the loader (icd_wrap.c): chain 0 of
 * the mock plays the driver. An application that starts from the driver's
 * vk_icdGetInstanceProcAddr must meet the same limit as one that goes through
 * the loader; under a layer that is already there, nothing is layered twice. */
#include <pthread.h>
#include <semaphore.h>
#include <sys/wait.h>
#include <unistd.h>

#include "include/vulkan/hooks_alloc.h"
#include "include/vulkan/hooks_memory.h"
#include "include/vulkan/icd_wrap.h"
#include "mock_chain.h"

#define GIB (1ULL << 30)
#define MIB (1ULL << 20)

static const uint8_t k_uuid_a[VK_UUID_SIZE] = {0xaa, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
#define UUID_A "GPU-aa010203-0405-0607-0809-0a0b0c0d0e0f"

static mock_handle_t g_a = {&g_key_one};

/* One NVIDIA device, slot 0, limited to 2 GiB. */
static void driver_setup(void) {
  stub_reset();
  memset(&g_chain[0], 0, sizeof(g_chain[0]));
  g_chain[0].physical_count = 1;
  g_chain[0].physicals[0] = MOCK_PHYS(&g_a);
  g_chain[0].vendor[0] = 0x10DE;
  g_chain[0].driver_writes_uuid[0] = 1;
  memcpy(g_chain[0].uuid[0], k_uuid_a, VK_UUID_SIZE);
  VkPhysicalDeviceMemoryProperties *m = &g_chain[0].memory;
  m->memoryHeapCount = 1;
  m->memoryHeaps[0] = (VkMemoryHeap){10 * GIB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
  m->memoryTypeCount = 1;
  m->memoryTypes[0] = (VkMemoryType){VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0};
  snprintf(g_stub.slot_uuid[0], sizeof(g_stub.slot_uuid[0]), "%s", UUID_A);
  g_stub.slot_active[0] = 1;
  g_stub.memory_limit[0] = 1;
  g_stub.total_memory[0] = g_stub.real_memory[0] = 2 * GIB;
  g_chain[0].instance = MOCK_INSTANCE(&g_instance_one);
  g_chain[0].device = MOCK_DEVICE(&g_device_one);
}

static VkResult allocate_with(PFN_vkAllocateMemory f, uint64_t size) {
  VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                               .allocationSize = size,
                               .memoryTypeIndex = 0};
  VkDeviceMemory mem = VK_NULL_HANDLE;
  return f(MOCK_DEVICE(&g_device_one), &info, NULL, &mem);
}

static void entry_points(void) {
  PFN_vkGetInstanceProcAddr driver = mock_gipa(0);
  void *gipa = vgpu_vk_icd_wrap("vk_icdGetInstanceProcAddr", driver, NULL);
  CHECK(gipa != NULL && gipa != (void *)driver, "vk_icdGetInstanceProcAddr not wrapped");
  CHECK(vgpu_vk_icd_wrap("vkGetInstanceProcAddr", driver, NULL) == gipa,
        "the exported vkGetInstanceProcAddr is not the same wrapper");
  CHECK(vgpu_vk_icd_wrap("vkCreateInstance", driver, NULL) != NULL, "vkCreateInstance not wrapped");
  CHECK(vgpu_vk_icd_wrap("vk_icdGetPhysicalDeviceProcAddr", driver, NULL) != NULL,
        "vk_icdGetPhysicalDeviceProcAddr not wrapped");
  CHECK(vgpu_vk_icd_wrap("vkEnumerateInstanceVersion", driver, NULL) == NULL, "a global command wrapped");
  CHECK(vgpu_vk_icd_wrap("vk_icdNegotiateLoaderICDInterfaceVersion", driver, NULL) == NULL,
        "the negotiation wrapped");
  CHECK(vgpu_vk_icd_wrap("vkAllocateMemory", driver, NULL) == NULL, "a device command wrapped by name");
  CHECK(vgpu_vk_icd_wrap("vk_icdGetInstanceProcAddr", NULL, NULL) == NULL, "wrapped with no driver");
}

/* An application with only the driver: instance, device, allocations. */
static void layered_over_driver(void) {
  driver_setup();
  PFN_vkGetInstanceProcAddr gipa =
      (PFN_vkGetInstanceProcAddr)vgpu_vk_icd_wrap("vk_icdGetInstanceProcAddr", mock_gipa(0), NULL);
  REQUIRE(gipa != NULL, "no wrapper");
  PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
  REQUIRE(create_instance != NULL, "no vkCreateInstance");
  CHECK(gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion") == SENTINEL(0),
        "a global command did not go to the driver");
  VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  VkInstance instance = VK_NULL_HANDLE;
  REQUIRE(create_instance(&ici, NULL, &instance) == VK_SUCCESS, "create instance");
  CHECK(instance == MOCK_INSTANCE(&g_instance_one) && g_chain[0].create_instance_calls == 1,
        "the driver did not create the instance");
  CHECK(vgpu_vk_layer_knows_instance(instance), "the layer did not register the instance");
  CHECK(g_stub.load_calls > 0, "the library's configuration was not loaded");

  CHECK(gipa(instance, "vkGetPhysicalDeviceMemoryProperties") ==
            (PFN_vkVoidFunction)vgpu_vk_GetPhysicalDeviceMemoryProperties,
        "memory properties are the driver's");
  CHECK(gipa(instance, "vkGetPhysicalDeviceFeatures") == SENTINEL(0), "an unhooked command not the driver's");
  CHECK(gipa(instance, "vkAllocateMemory") == (PFN_vkVoidFunction)vgpu_vk_AllocateMemory,
        "vkAllocateMemory by GIPA is the driver's");

  PFN_vkCreateDevice create_device = (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
  REQUIRE(create_device != NULL, "no vkCreateDevice");
  VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  VkDevice device = VK_NULL_HANDLE;
  REQUIRE(create_device(MOCK_PHYS(&g_a), &dci, NULL, &device) == VK_SUCCESS, "create device");
  CHECK(device == MOCK_DEVICE(&g_device_one) && g_chain[0].create_device_calls == 1,
        "the driver did not create the device");

  PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
  REQUIRE(gdpa != NULL, "no vkGetDeviceProcAddr");
  PFN_vkAllocateMemory allocate = (PFN_vkAllocateMemory)gdpa(device, "vkAllocateMemory");
  CHECK(allocate == vgpu_vk_AllocateMemory, "vkAllocateMemory by GDPA is the driver's");

  g_stub.pod_used[0] = 1 * GIB;
  CHECK(allocate_with(allocate, 512 * MIB) == VK_SUCCESS && g_chain[0].allocate_calls == 1,
        "an allocation within the limit was not passed on");
  g_stub.pod_used[0] = 1792 * MIB;
  CHECK(allocate_with(allocate, 512 * MIB) == VK_ERROR_OUT_OF_DEVICE_MEMORY && g_chain[0].allocate_calls == 1,
        "an allocation over the limit went to the driver");
  CHECK(g_stub.lock_calls == g_stub.unlock_calls, "locks %d/%d", g_stub.lock_calls, g_stub.unlock_calls);

  PFN_vkDestroyDevice destroy_device = (PFN_vkDestroyDevice)gdpa(device, "vkDestroyDevice");
  destroy_device(device, NULL);
  PFN_vkDestroyInstance destroy_instance = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
  destroy_instance(instance, NULL);
  CHECK(g_chain[0].destroy_instance_calls == 1 && !vgpu_vk_layer_knows_instance(instance),
        "the instance was not destroyed through the layer");
}

/* A loader the program carries itself (not libvulkan) that loaded the layer:
 * the layer is above the driver already. Its next create is the wrapped one. */
static PFN_vkCreateInstance g_wrapped_create;
static PFN_vkGetInstanceProcAddr g_wrapped_gipa;

static VKAPI_ATTR VkResult VKAPI_CALL outer_create(const VkInstanceCreateInfo *c, const VkAllocationCallbacks *a,
                                                  VkInstance *o) {
  return g_wrapped_create(c, a, o);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL outer_gipa(VkInstance i, const char *name) {
  if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)outer_create;
  return g_wrapped_gipa(i, name);
}

static void under_a_layer(void) {
  driver_setup();
  g_wrapped_gipa = (PFN_vkGetInstanceProcAddr)vgpu_vk_icd_wrap("vk_icdGetInstanceProcAddr", mock_gipa(0), NULL);
  g_wrapped_create = (PFN_vkCreateInstance)vgpu_vk_icd_wrap("vkCreateInstance", mock_gipa(0), NULL);
  REQUIRE(g_wrapped_gipa != NULL && g_wrapped_create != NULL, "no wrapper");
  VkLayerInstanceLink next = {.pfnNextGetInstanceProcAddr = outer_gipa};
  VkLayerInstanceCreateInfo link = {.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO,
                                    .function = VK_LAYER_LINK_INFO,
                                    .u.pLayerInfo = &next};
  VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pNext = &link};
  VkInstance instance = VK_NULL_HANDLE;
  REQUIRE(vgpu_vk_layer_create_instance(&ici, NULL, &instance) == VK_SUCCESS, "create instance");
  CHECK(g_chain[0].create_instance_calls == 1, "the driver created %d instances",
        g_chain[0].create_instance_calls);
  /* below the outer layer, the wrapper only passes through */
  CHECK(g_wrapped_gipa(instance, "vkAllocateMemory") == SENTINEL(0),
        "layered twice: the wrapper hooks an instance a layer above owns");
  CHECK(g_wrapped_gipa(instance, "vkGetPhysicalDeviceMemoryProperties") == (PFN_vkVoidFunction)mock_memory_0,
        "layered twice: memory properties hooked below the layer");
  PFN_vkCreateDevice wrapped_create_device = (PFN_vkCreateDevice)g_wrapped_gipa(instance, "vkCreateDevice");
  VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  VkDevice device = VK_NULL_HANDLE;
  REQUIRE(wrapped_create_device(MOCK_PHYS(&g_a), &dci, NULL, &device) == VK_SUCCESS, "create device");
  CHECK(g_chain[0].create_device_calls == 1, "the device was not the driver's");
  vgpu_vk_device_t entry;
  CHECK(!vgpu_vk_device_find(device, &entry), "layered twice: the wrapper registered the device");

  /* the application destroys it through the layer above, whose next is the
   * wrapper's destroy: the driver destroys it, and the handle is forgotten */
  PFN_vkDestroyInstance destroy =
      (PFN_vkDestroyInstance)vgpu_vk_layer_get_instance_proc_addr(instance, "vkDestroyInstance");
  destroy(instance, NULL);
  CHECK(g_chain[0].destroy_instance_calls == 1, "the driver destroyed %d instances",
        g_chain[0].destroy_instance_calls);

  /* the driver hands the same handle value out again, to an application with
   * no layer above: layered this time */
  PFN_vkCreateInstance direct = (PFN_vkCreateInstance)g_wrapped_gipa(VK_NULL_HANDLE, "vkCreateInstance");
  VkInstanceCreateInfo plain = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  REQUIRE(direct(&plain, NULL, &instance) == VK_SUCCESS, "create again");
  CHECK(g_wrapped_gipa(instance, "vkAllocateMemory") == (PFN_vkVoidFunction)vgpu_vk_AllocateMemory,
        "a reused handle stayed passed through");
  ((PFN_vkDestroyInstance)g_wrapped_gipa(instance, "vkDestroyInstance"))(instance, NULL);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL other_driver_0(VkInstance i, const char *n) {
  (void)i, (void)n;
  return NULL;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL other_driver_1(VkInstance i, const char *n) {
  (void)i, (void)n;
  return NULL;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL other_driver_2(VkInstance i, const char *n) {
  (void)i, (void)n;
  return NULL;
}

/* fork() while another thread holds the lock the wrapper's tables share with
 * the layer's registry: the child must still be able to wrap a driver and
 * look an instance up (lupine-server forks per connection). */
static sem_t g_held, g_release;

static void *holder(void *arg) {
  (void)arg;
  vgpu_vk_dispatch_lock();
  sem_post(&g_held);
  sem_wait(&g_release);
  vgpu_vk_dispatch_unlock();
  return NULL;
}

static void fork_while_locked(void) {
  REQUIRE(sem_init(&g_held, 0, 0) == 0 && sem_init(&g_release, 0, 0) == 0, "sem_init");
  pthread_t t;
  REQUIRE(pthread_create(&t, NULL, holder, NULL) == 0, "pthread_create");
  sem_wait(&g_held);
  fflush(NULL);
  pid_t child = fork();
  REQUIRE(child >= 0, "fork");
  if (child == 0) {
    alarm(10); /* stuck on the inherited lock: SIGALRM */
    PFN_vkGetInstanceProcAddr gipa =
        (PFN_vkGetInstanceProcAddr)vgpu_vk_icd_wrap("vk_icdGetInstanceProcAddr", mock_gipa(0), NULL);
    int ok = gipa != NULL && gipa(MOCK_INSTANCE(&g_instance_two), "vkSomething") == SENTINEL(0);
    _exit(ok ? 0 : 1);
  }
  sem_post(&g_release);
  pthread_join(t, NULL);
  int status = 0;
  REQUIRE(waitpid(child, &status, 0) == child, "waitpid");
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the child could not use the wrapper (status 0x%x%s)",
        status, WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM ? ", deadlocked" : "");
}

/* After entry_points and the rest: mock 0 holds a slot already. */
static void slots(void) {
  CHECK(vgpu_vk_icd_wrap("vk_icdGetInstanceProcAddr", other_driver_0, NULL) != NULL, "second driver");
  CHECK(vgpu_vk_icd_wrap("vk_icdGetInstanceProcAddr", other_driver_1, NULL) != NULL, "third driver");
  void *fourth = vgpu_vk_icd_wrap("vk_icdGetInstanceProcAddr", other_driver_2, NULL);
  CHECK(fourth != NULL, "fourth driver");
  CHECK(vgpu_vk_icd_wrap("vk_icdGetInstanceProcAddr", mock_gipa(1), NULL) == NULL,
        "a fifth driver took a slot");
  CHECK(vgpu_vk_icd_wrap("vk_icdGetInstanceProcAddr", other_driver_2, NULL) == fourth,
        "a driver got a second slot");
}

int main(void) {
  entry_points();
  layered_over_driver();
  under_a_layer();
  fork_while_locked();
  slots();
  return vk_test_report("test_vk_icd_wrap");
}
