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

/* Memory properties and VK_EXT_memory_budget as the container sees them
 * (design 6.4), over the mocked chain and stubbed library services. */
#include <stdint.h>

#include "include/vulkan/physdev.h"
#include "include/vulkan/vk_budget.h"

#include "mock_chain.h"

#define GIB (1ULL << 30)
#define MIB (1ULL << 20)

static const uint8_t k_uuid[VK_UUID_SIZE] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
                                             0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe};
#define UUID "GPU-01234567-89ab-cdef-1032-547698badcfe"

static mock_handle_t g_gpu = {&g_key_one};

/* One NVIDIA device, slot 1 of the container, behind chain 0: a 10 GiB
 * device-local heap, a 32 GiB host heap and a 256 MiB device-local BAR heap. */
static void setup(int limit) {
  stub_reset();
  memset(&g_chain[0], 0, sizeof(g_chain[0]));
  g_chain[0].physical_count = 1;
  g_chain[0].physicals[0] = MOCK_PHYS(&g_gpu);
  g_chain[0].vendor[0] = 0x10DE;
  g_chain[0].driver_writes_uuid[0] = 1;
  memcpy(g_chain[0].uuid[0], k_uuid, VK_UUID_SIZE);
  VkPhysicalDeviceMemoryProperties *m = &g_chain[0].memory;
  m->memoryHeapCount = 3;
  m->memoryHeaps[0] = (VkMemoryHeap){10 * GIB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
  m->memoryHeaps[1] = (VkMemoryHeap){32 * GIB, 0};
  m->memoryHeaps[2] = (VkMemoryHeap){256 * MIB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
  m->memoryTypeCount = 2;
  m->memoryTypes[0] = (VkMemoryType){VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0};
  m->memoryTypes[1] = (VkMemoryType){VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 1};
  g_chain[0].heap_budget[0] = 9 * GIB;
  g_chain[0].heap_usage[0] = 1 * GIB;
  g_chain[0].heap_budget[1] = 30 * GIB;
  g_chain[0].heap_usage[1] = 2 * GIB;
  g_chain[0].heap_budget[2] = 200 * MIB;
  g_chain[0].heap_usage[2] = 10 * MIB;
  snprintf(g_stub.slot_uuid[1], sizeof(g_stub.slot_uuid[1]), "%s", UUID);
  g_stub.slot_active[1] = 1;
  g_stub.memory_limit[1] = limit;
  g_stub.total_memory[1] = 2 * GIB;
  g_stub.real_memory[1] = 2 * GIB;
  VkInstance out;
  REQUIRE(layer_create_instance(0, &g_instance_one, VK_SUCCESS, &out) == VK_SUCCESS, "create");
  REQUIRE(vgpu_vk_physdev_host_index(MOCK_PHYS(&g_gpu)) == 1, "the device is not slot 1");
}

static void teardown(void) { layer_destroy_instance(&g_instance_one); }

static VkPhysicalDeviceMemoryProperties props1(void) {
  VkPhysicalDeviceMemoryProperties p;
  memset(&p, 0xcd, sizeof(p));
  LAYER_FN(MOCK_INSTANCE(&g_instance_one), vkGetPhysicalDeviceMemoryProperties)(MOCK_PHYS(&g_gpu), &p);
  return p;
}

/* _2 with a budget structure behind an unrelated one. */
typedef struct {
  VkPhysicalDeviceMemoryProperties2 props;
  VkPhysicalDeviceIDProperties other; /* stands for any structure the layer must not touch */
  VkPhysicalDeviceMemoryBudgetPropertiesEXT budget;
} query_t;

static void props2(query_t *q, int with_budget, const char *name) {
  memset(q, 0, sizeof(*q));
  q->budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
  q->other.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
  q->other.pNext = with_budget ? &q->budget : NULL;
  memset(q->other.deviceUUID, 0x5a, sizeof(q->other.deviceUUID));
  q->props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
  q->props.pNext = &q->other;
  PFN_vkGetPhysicalDeviceMemoryProperties2 f =
      (PFN_vkGetPhysicalDeviceMemoryProperties2)g_gipa(MOCK_INSTANCE(&g_instance_one), name);
  REQUIRE(f != NULL, "%s = NULL", name);
  f(MOCK_PHYS(&g_gpu), &q->props);
}

static void pure_functions(void) {
  VkPhysicalDeviceMemoryProperties p = {.memoryHeapCount = 3};
  p.memoryHeaps[0] = (VkMemoryHeap){10 * GIB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
  p.memoryHeaps[1] = (VkMemoryHeap){32 * GIB, 0};
  p.memoryHeaps[2] = (VkMemoryHeap){1 * GIB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
  vgpu_vk_clamp_heaps(&p, 2 * GIB);
  CHECK(p.memoryHeaps[0].size == 2 * GIB, "device-local heap: %llu", (unsigned long long)p.memoryHeaps[0].size);
  CHECK(p.memoryHeaps[1].size == 32 * GIB, "host heap changed");
  CHECK(p.memoryHeaps[2].size == 1 * GIB, "a heap below the cap grew or shrank");

  /* heapBudget = min(driver 9 GiB, heap 10 GiB, 2 GiB - the others' 512 MiB); this process 1 GiB of 1.5 */
  CHECK(vgpu_vk_heap_budget(9 * GIB, 10 * GIB, 2 * GIB, 1536 * MIB, 1 * GIB) == 1536 * MIB, "budget %llu",
        (unsigned long long)vgpu_vk_heap_budget(9 * GIB, 10 * GIB, 2 * GIB, 1536 * MIB, 1 * GIB));
  /* nobody else: the whole cap */
  CHECK(vgpu_vk_heap_budget(9 * GIB, 10 * GIB, 2 * GIB, 1 * GIB, 1 * GIB) == 2 * GIB, "budget alone");
  /* the driver has less to give than the container */
  CHECK(vgpu_vk_heap_budget(1200 * MIB, 10 * GIB, 2 * GIB, 1 * GIB, 1 * GIB) == 1200 * MIB,
        "driver's lower bound lost");
  /* (1) never above the heap's size, even when the driver's budget is */
  CHECK(vgpu_vk_heap_budget(300 * MIB, 256 * MIB, 2 * GIB, 0, 0) == 256 * MIB, "budget above the heap size");
  /* (2) the others hold the cap: the non-zero floor, never 0 or negative */
  CHECK(vgpu_vk_heap_budget(9 * GIB, 10 * GIB, 2 * GIB, 4 * GIB, 0) == VGPU_VK_BUDGET_FLOOR, "others over the limit");
  CHECK(vgpu_vk_heap_budget(9 * GIB, 10 * GIB, 2 * GIB, 2 * GIB, 0) == VGPU_VK_BUDGET_FLOOR, "others at the limit");
  /* ... and the floor itself is no larger than a tiny heap */
  CHECK(vgpu_vk_heap_budget(9 * GIB, 512 * 1024, 2 * GIB, 4 * GIB, 0) == 512 * 1024, "floor above the heap size");
  /* (3) the others are pod - self of one enumeration */
  CHECK(vgpu_vk_heap_budget(9 * GIB, 10 * GIB, 2 * GIB, 1536 * MIB, 512 * MIB) == 1 * GIB, "others from the enumeration");
  /* self above pod cannot happen in one enumeration; no others, not negative ones */
  CHECK(vgpu_vk_heap_budget(9 * GIB, 10 * GIB, 2 * GIB, 512 * MIB, 1 * GIB) == 2 * GIB, "self above the pod");
  /* no uint64 overflow at either end */
  CHECK(vgpu_vk_heap_budget(UINT64_MAX, UINT64_MAX, UINT64_MAX, 0, 0) == UINT64_MAX, "huge budget");
  CHECK(vgpu_vk_heap_budget(UINT64_MAX, UINT64_MAX, 2 * GIB, UINT64_MAX, UINT64_MAX) == 2 * GIB, "huge usage");
}

static void heaps_cut(void) {
  setup(1);
  VkPhysicalDeviceMemoryProperties p = props1();
  CHECK(p.memoryHeaps[0].size == 2 * GIB, "1.0 device-local heap %llu", (unsigned long long)p.memoryHeaps[0].size);
  CHECK(p.memoryHeaps[1].size == 32 * GIB, "1.0 host heap changed");
  CHECK(p.memoryHeaps[2].size == 256 * MIB, "1.0 small device-local heap changed");
  CHECK(p.memoryTypeCount == 2 && p.memoryTypes[1].heapIndex == 1, "memory types changed");
  CHECK(g_chain[0].memory_calls == 1, "not forwarded");
  query_t q;
  props2(&q, 0, "vkGetPhysicalDeviceMemoryProperties2");
  CHECK(q.props.memoryProperties.memoryHeaps[0].size == 2 * GIB, "_2 device-local heap");
  CHECK(q.props.memoryProperties.memoryHeaps[1].size == 32 * GIB, "_2 host heap changed");
  teardown();
}

static void unmanaged_or_unlimited(void) {
  setup(0); /* no memory limit */
  VkPhysicalDeviceMemoryProperties p = props1();
  CHECK(p.memoryHeaps[0].size == 10 * GIB, "cut without a limit");
  query_t q;
  props2(&q, 1, "vkGetPhysicalDeviceMemoryProperties2");
  CHECK(q.budget.heapUsage[0] == 1 * GIB && q.budget.heapBudget[0] == 9 * GIB, "budget without a limit");
  teardown();

  setup(1);
  g_stub.slot_active[1] = 0; /* not this container's */
  layer_destroy_instance(&g_instance_one);
  VkInstance out;
  REQUIRE(layer_create_instance(0, &g_instance_one, VK_SUCCESS, &out) == VK_SUCCESS, "create");
  REQUIRE(vgpu_vk_physdev_host_index(MOCK_PHYS(&g_gpu)) == VGPU_VK_UNMANAGED, "managed");
  p = props1();
  CHECK(p.memoryHeaps[0].size == 10 * GIB, "an unmanaged device was cut");
  CHECK(g_stub.used_calls == 0, "usage read for an unmanaged device");
  teardown();
}

/* Q-27: with oversold on, Vulkan is held to the total, as CUDA's calls that
 * cannot fall back to UVA are: the heap is cut to total_memory, not to the
 * physical slice real_memory, and the budget is reckoned from the total. */
static void oversold(void) {
  setup(1);
  g_stub.memory_oversold[1] = 1;
  g_stub.total_memory[1] = 4 * GIB;
  g_stub.real_memory[1] = 2 * GIB;
  VkPhysicalDeviceMemoryProperties p = props1();
  CHECK(p.memoryHeaps[0].size == 4 * GIB, "oversold heap %llu MiB, want total_memory (4096)",
        (unsigned long long)p.memoryHeaps[0].size / MIB);
  g_stub.pod_used[1] = 1 * GIB;
  g_stub.pod_self[1] = 512 * MIB;
  query_t q;
  props2(&q, 1, "vkGetPhysicalDeviceMemoryProperties2");
  CHECK(q.props.memoryProperties.memoryHeaps[0].size == 4 * GIB, "oversold heap (2) %llu MiB",
        (unsigned long long)q.props.memoryProperties.memoryHeaps[0].size / MIB);
  /* the others hold 512 MiB of the 4 GiB total: 3.5 GiB, past the 2 GiB slice */
  CHECK(q.budget.heapBudget[0] == 3584 * MIB, "oversold heapBudget %llu MiB, want 3584 (total - others)",
        (unsigned long long)q.budget.heapBudget[0] / MIB);
  teardown();
}

static void budget(void) {
  setup(1);
  g_stub.pod_used[1] = 1536 * MIB;
  g_stub.pod_self[1] = 1 * GIB;
  query_t q;
  props2(&q, 1, "vkGetPhysicalDeviceMemoryProperties2");
  /* this process 1 GiB, the container 1.5 GiB: the others 512 MiB of the 2 GiB cap */
  CHECK(q.budget.heapBudget[0] == 1536 * MIB, "heapBudget %llu", (unsigned long long)q.budget.heapBudget[0]);
  CHECK(q.budget.heapUsage[0] == 1 * GIB, "heapUsage changed: %llu (D-4)",
        (unsigned long long)q.budget.heapUsage[0]);
  CHECK(q.budget.heapBudget[1] == 30 * GIB && q.budget.heapUsage[1] == 2 * GIB, "host heap budget changed");
  CHECK(q.budget.heapBudget[2] == 200 * MIB, "small heap budget changed");

  CHECK(g_stub.used_calls == 1, "container usage read %d times", g_stub.used_calls);
  CHECK(g_stub.lock_calls == 1 && g_stub.unlock_calls == 1, "report did not synchronize the budget sample");

  /* (3) this process's share comes from the same enumeration as the pod's,
   * not from the driver's heapUsage (1 GiB here): the others are 1 GiB */
  g_stub.pod_self[1] = 512 * MIB;
  props2(&q, 1, "vkGetPhysicalDeviceMemoryProperties2");
  CHECK(q.budget.heapBudget[0] == 1 * GIB, "others taken from heapUsage: budget %llu",
        (unsigned long long)q.budget.heapBudget[0]);
  /* (2) the others fill the cap: the floor, not 0 */
  g_stub.pod_used[1] = 3 * GIB;
  g_stub.pod_self[1] = 0;
  props2(&q, 1, "vkGetPhysicalDeviceMemoryProperties2");
  CHECK(q.budget.heapBudget[0] == VGPU_VK_BUDGET_FLOOR, "budget %llu, want the floor",
        (unsigned long long)q.budget.heapBudget[0]);
  /* (1) a driver budget above the heap's size comes down to it */
  g_stub.pod_used[1] = 0;
  g_chain[0].heap_budget[2] = 300 * MIB;
  props2(&q, 1, "vkGetPhysicalDeviceMemoryProperties2");
  CHECK(q.budget.heapBudget[2] == 256 * MIB, "budget %llu above the 256 MiB heap",
        (unsigned long long)q.budget.heapBudget[2]);
  g_chain[0].heap_budget[2] = 200 * MIB;
  g_stub.pod_used[1] = 1536 * MIB;
  g_stub.pod_self[1] = 1 * GIB;

  /* NVML failed: preserve the driver's usage and report the extension floor. */
  g_stub.used_fails = 1;
  props2(&q, 1, "vkGetPhysicalDeviceMemoryProperties2");
  CHECK(q.budget.heapUsage[0] == 1 * GIB && q.budget.heapBudget[0] == VGPU_VK_BUDGET_FLOOR,
        "budget did not fall to its floor without usage");
  CHECK(q.props.memoryProperties.memoryHeaps[0].size == 2 * GIB, "heap not cut when usage failed");
  teardown();
}

static void no_budget_structure(void) {
  setup(1);
  query_t q;
  props2(&q, 0, "vkGetPhysicalDeviceMemoryProperties2");
  uint8_t pattern[VK_UUID_SIZE];
  memset(pattern, 0x5a, sizeof(pattern));
  CHECK(q.other.pNext == NULL && memcmp(q.other.deviceUUID, pattern, VK_UUID_SIZE) == 0,
        "an unrelated structure was touched");
  CHECK(q.budget.heapUsage[0] == 0, "a budget structure outside the chain was written");
  CHECK(g_stub.used_calls == 0, "usage read without a budget structure");
  teardown();
}

static void khr_alias(void) {
  setup(1);
  PFN_vkVoidFunction core = g_gipa(MOCK_INSTANCE(&g_instance_one), "vkGetPhysicalDeviceMemoryProperties2");
  PFN_vkVoidFunction khr = g_gipa(MOCK_INSTANCE(&g_instance_one), "vkGetPhysicalDeviceMemoryProperties2KHR");
  CHECK(core != NULL && core == khr, "KHR alias is not the same function");
  CHECK(core != SENTINEL(0), "_2 not hooked");
  g_stub.pod_used[1] = 1536 * MIB;
  g_stub.pod_self[1] = 1 * GIB;
  query_t q;
  props2(&q, 1, "vkGetPhysicalDeviceMemoryProperties2KHR");
  CHECK(q.budget.heapBudget[0] == 1536 * MIB && q.budget.heapUsage[0] == 1 * GIB, "KHR budget");
  /* a 1.0 instance: forwarded to the next layer's KHR entry */
  CHECK(g_chain[0].memory2_khr_calls == 1 && g_chain[0].memory2_calls == 0, "core=%d khr=%d",
        g_chain[0].memory2_calls, g_chain[0].memory2_khr_calls);
  teardown();
}

/* A physical device no instance owns: the layer has nothing to forward to and
 * must still leave the caller's output defined (all zero, sType/pNext kept). */
static void unknown_physical_device(void) {
  setup(1);
  PFN_vkGetPhysicalDeviceMemoryProperties f1 =
      LAYER_FN(MOCK_INSTANCE(&g_instance_one), vkGetPhysicalDeviceMemoryProperties);
  VkPhysicalDeviceMemoryProperties p, zero;
  memset(&p, 0xab, sizeof(p));
  memset(&zero, 0, sizeof(zero));
  f1(MOCK_PHYS(&g_phys_unknown), &p);
  CHECK(memcmp(&p, &zero, sizeof(p)) == 0, "1.0 output of an unknown device not zeroed");
  CHECK(g_chain[0].memory_calls == 0, "an unknown device was forwarded");
  f1(MOCK_PHYS(&g_phys_unknown), NULL); /* must not crash */

  PFN_vkGetPhysicalDeviceMemoryProperties2 f2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)g_gipa(
      MOCK_INSTANCE(&g_instance_one), "vkGetPhysicalDeviceMemoryProperties2");
  REQUIRE(f2 != NULL, "_2 = NULL");
  query_t q;
  memset(&q, 0xab, sizeof(q));
  q.props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
  q.props.pNext = &q.other;
  q.other.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
  q.other.pNext = &q.budget;
  q.budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
  q.budget.pNext = NULL;
  f2(MOCK_PHYS(&g_phys_unknown), &q.props);
  CHECK(memcmp(&q.props.memoryProperties, &zero, sizeof(zero)) == 0, "_2 memoryProperties not zeroed");
  CHECK(q.props.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2 && q.props.pNext == &q.other,
        "_2 sType/pNext changed");
  CHECK(q.other.pNext == &q.budget && q.other.deviceUUID[0] == 0xab, "an unrelated structure was touched");
  uint8_t zeros[sizeof(q.budget.heapBudget)] = {0};
  CHECK(memcmp(q.budget.heapBudget, zeros, sizeof(zeros)) == 0 && memcmp(q.budget.heapUsage, zeros, sizeof(zeros)) == 0,
        "budget arrays not zeroed");
  CHECK(q.budget.sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT && q.budget.pNext == NULL,
        "budget sType/pNext changed");
  f2(MOCK_PHYS(&g_phys_unknown), NULL); /* must not crash */
  CHECK(g_chain[0].memory2_calls == 0 && g_chain[0].memory2_khr_calls == 0, "an unknown device was forwarded (_2)");
  teardown();
}

int main(void) {
  layer_open();
  pure_functions();
  heaps_cut();
  unmanaged_or_unlimited();
  oversold();
  budget();
  no_budget_structure();
  khr_alias();
  unknown_physical_device();
  return vk_test_report("test_vk_memprops");
}
