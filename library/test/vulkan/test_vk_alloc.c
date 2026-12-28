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

/* vkAllocateMemory under the container's limit (design 6.5), over the mocked
 * chain and stubbed library services. */
#include <stdint.h>
#include <stdlib.h>

#include "include/orphan.h"
#include "include/vulkan/hooks_memory.h"
#include "include/vulkan/physdev.h"
#include "include/vulkan/vk_budget.h"

#include "mock_chain.h"

#define GIB (1ULL << 30)
#define MIB (1ULL << 20)

/* made-up UUIDs */
static const uint8_t k_uuid_a[VK_UUID_SIZE] = {0xa1, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
                                               0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe};
static const uint8_t k_uuid_b[VK_UUID_SIZE] = {0xb1, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
                                               0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe};
#define UUID_A "GPU-a1234567-89ab-cdef-1032-547698badcfe"
#define UUID_B "GPU-b1234567-89ab-cdef-1032-547698badcfe"

static mock_handle_t g_a = {&g_key_one}, g_b = {&g_key_one};

/* types: 0 VRAM, 1 host, 2 ReBAR (VRAM, host visible), 3 host cached */
#define TYPE_VRAM 0
#define TYPE_HOST 1
#define TYPE_REBAR 2

/* Two NVIDIA devices: A is slot 1, B is slot 0, both limited to 2 GiB. */
static void setup_with(int a_resolves) {
  stub_reset();
  memset(&g_chain[0], 0, sizeof(g_chain[0]));
  g_chain[0].physical_count = 2;
  g_chain[0].physicals[0] = MOCK_PHYS(&g_a);
  g_chain[0].physicals[1] = MOCK_PHYS(&g_b);
  g_chain[0].vendor[0] = g_chain[0].vendor[1] = 0x10DE;
  g_chain[0].driver_writes_uuid[0] = a_resolves;
  g_chain[0].driver_writes_uuid[1] = 1;
  memcpy(g_chain[0].uuid[0], k_uuid_a, VK_UUID_SIZE);
  memcpy(g_chain[0].uuid[1], k_uuid_b, VK_UUID_SIZE);
  VkPhysicalDeviceMemoryProperties *m = &g_chain[0].memory;
  m->memoryHeapCount = 3;
  m->memoryHeaps[0] = (VkMemoryHeap){10 * GIB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
  m->memoryHeaps[1] = (VkMemoryHeap){32 * GIB, 0};
  m->memoryHeaps[2] = (VkMemoryHeap){256 * MIB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
  m->memoryTypeCount = 4;
  m->memoryTypes[0] = (VkMemoryType){VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0};
  m->memoryTypes[1] = (VkMemoryType){VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1};
  m->memoryTypes[2] = (VkMemoryType){VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 2};
  m->memoryTypes[3] = (VkMemoryType){VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 1};
  snprintf(g_stub.slot_uuid[1], sizeof(g_stub.slot_uuid[1]), "%s", UUID_A);
  snprintf(g_stub.slot_uuid[0], sizeof(g_stub.slot_uuid[0]), "%s", UUID_B);
  for (int s = 0; s < 2; s++) {
    g_stub.slot_active[s] = 1;
    g_stub.memory_limit[s] = 1;
    g_stub.total_memory[s] = g_stub.real_memory[s] = 2 * GIB;
  }
  VkInstance out;
  REQUIRE(layer_create_instance(0, &g_instance_one, VK_SUCCESS, &out) == VK_SUCCESS, "create instance");
}

static void setup(void) { setup_with(1); }

static void device_on(mock_handle_t *phys, const void *chain) {
  VkDevice out;
  REQUIRE(layer_create_device_with(0, phys, &g_device_one, VK_SUCCESS, chain, &out) == VK_SUCCESS,
          "create device");
}

static void teardown(void) {
  layer_destroy_device(&g_device_one);
  layer_destroy_instance(&g_instance_one);
}

static VkResult allocate_next(uint32_t type, uint64_t size, const void *next) {
  VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                               .pNext = next,
                               .allocationSize = size,
                               .memoryTypeIndex = type};
  PFN_vkAllocateMemory f = (PFN_vkAllocateMemory)g_gdpa(MOCK_DEVICE(&g_device_one), "vkAllocateMemory");
  REQUIRE(f != NULL, "GDPA(vkAllocateMemory) = NULL");
  VkDeviceMemory mem = VK_NULL_HANDLE;
  return f(MOCK_DEVICE(&g_device_one), &info, NULL, &mem);
}

static VkResult allocate(uint32_t type, uint64_t size) { return allocate_next(type, size, NULL); }

static int locks_balanced(void) { return g_stub.lock_calls == g_stub.unlock_calls; }

static void pure_functions(void) {
  setup();
  CHECK(vgpu_vk_vram_types(&g_chain[0].memory) == 0x5, "vram types 0x%x, want 0x5",
        vgpu_vk_vram_types(&g_chain[0].memory));
  layer_destroy_instance(&g_instance_one);
  CHECK(!vgpu_vk_over_limit(1 * GIB, 1 * GIB, 2 * GIB), "exactly at the limit refused");
  CHECK(vgpu_vk_over_limit(1 * GIB, 1 * GIB + 1, 2 * GIB), "one byte over allowed");
  CHECK(vgpu_vk_over_limit(0, UINT64_MAX, 2 * GIB), "huge size wrapped");
  CHECK(vgpu_vk_over_limit(UINT64_MAX, 1, 2 * GIB), "huge usage wrapped");
  CHECK(vgpu_vk_over_limit(3 * GIB, 0, 2 * GIB), "already over, zero size allowed");

  VkImportMemoryFdInfoKHR fd = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
                                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                                .fd = 3};
  CHECK(vgpu_vk_is_import(&fd), "fd import");
  fd.fd = -1;
  CHECK(!vgpu_vk_is_import(&fd), "fd -1 is an import");
  fd.fd = 3;
  fd.handleType = 0;
  CHECK(!vgpu_vk_is_import(&fd), "handleType 0 is an import");
  static int host_memory;
  VkImportMemoryHostPointerInfoEXT host = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                           .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                           .pHostPointer = &host_memory};
  CHECK(vgpu_vk_is_import(&host), "host pointer import");
  host.pHostPointer = NULL;
  CHECK(!vgpu_vk_is_import(&host), "NULL host pointer is an import");
  VkBaseInStructure win32 = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
  CHECK(vgpu_vk_is_import(&win32), "win32 import");
  VkBaseInStructure android = {.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
  CHECK(vgpu_vk_is_import(&android), "android import");
  VkBaseInStructure zircon = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_ZIRCON_HANDLE_INFO_FUCHSIA};
  CHECK(vgpu_vk_is_import(&zircon), "fuchsia import");
  VkExportMemoryAllocateInfo export_info = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
  CHECK(!vgpu_vk_is_import(&export_info), "export is an import");
  fd.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
  export_info.pNext = &fd;
  CHECK(vgpu_vk_is_import(&export_info), "import behind another structure missed");
  CHECK(!vgpu_vk_is_import(NULL), "empty chain is an import");
}

static void within_and_over(void) {
  setup();
  device_on(&g_a, NULL);
  PFN_vkVoidFunction ours = g_gdpa(MOCK_DEVICE(&g_device_one), "vkAllocateMemory");
  CHECK(ours != NULL && ours != SENTINEL(0) && ours != SENTINEL(1), "GDPA does not hook vkAllocateMemory");
  CHECK(g_gipa(MOCK_INSTANCE(&g_instance_one), "vkAllocateMemory") == ours, "GIPA and GDPA differ");

  g_stub.pod_used[1] = 1 * GIB;
  VkResult r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_SUCCESS && g_chain[0].allocate_calls == 1, "within the limit: %d", r);
  CHECK(g_chain[0].locks_held_at_allocate == 1, "lock not held across the driver call (%d)",
        g_chain[0].locks_held_at_allocate);
  CHECK(locks_balanced() && g_stub.lock_order[0] == 1, "locks %d/%d on %d", g_stub.lock_calls,
        g_stub.unlock_calls, g_stub.lock_order[0]);
  CHECK(g_stub.used_calls == 1 && g_stub.oom_calls == 0, "used=%d oom=%d", g_stub.used_calls, g_stub.oom_calls);

  g_stub.pod_used[1] = 1792 * MIB;
  r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY, "over the limit: %d", r);
  CHECK(g_chain[0].allocate_calls == 1, "the driver was asked anyway");
  CHECK(locks_balanced(), "a lock was left held");
  CHECK(g_stub.oom_calls == 1 && g_stub.oom_host == 1, "oom metric %d on %d", g_stub.oom_calls, g_stub.oom_host);

  /* the driver fails with the lock held: its error, the lock released */
  g_stub.pod_used[1] = 0;
  g_chain[0].allocate_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
  r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY && g_chain[0].allocate_calls == 2 && locks_balanced(),
        "driver failure: %d, locks %d/%d", r, g_stub.lock_calls, g_stub.unlock_calls);
  g_chain[0].allocate_result = VK_SUCCESS;
  teardown();
}

/* The same admission as the CUDA path's physical allocations (D-5): the
 * container's virtual total, used + vmem + size <= total_memory, with the vmem
 * of dead processes cleaned and read again when only it stands in the way;
 * nothing else (Q-27: no physical-slice check, as for cuMemCreate). Over the
 * total is the CUDA path's TOTAL_LIMIT. */
static void virtual_total(void) {
  setup();
  device_on(&g_a, NULL);
  /* not oversold: total == real == 2 GiB; another process's vmem fills it */
  g_stub.pod_used[1] = 1 * GIB;
  g_stub.vmem_used[1] = g_stub.vmem_after_cleanup[1] = 768 * MIB;
  VkResult r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY, "over the virtual total: %d", r);
  CHECK(g_stub.cleanup_calls == 1, "stale vmem not cleaned before refusing (%d)", g_stub.cleanup_calls);
  CHECK(g_stub.oom_calls == 1 && g_stub.oom_reason == METRICS_OOM_TOTAL_LIMIT, "oom %d reason %d",
        g_stub.oom_calls, (int)g_stub.oom_reason);
  CHECK(g_chain[0].allocate_calls == 0 && locks_balanced(), "the driver was asked anyway");

  /* the vmem belonged to a dead process: cleaned, read again, admitted */
  g_stub.vmem_after_cleanup[1] = 0;
  r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_SUCCESS && g_chain[0].allocate_calls == 1, "admitted after the cleanup: %d", r);
  CHECK(g_stub.cleanup_calls == 2, "cleanup calls %d", g_stub.cleanup_calls);

  /* the vmem alone is no reason to clean: within the total, nothing read twice */
  g_stub.vmem_used[1] = 256 * MIB;
  int cleanups = g_stub.cleanup_calls;
  r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_SUCCESS && g_stub.cleanup_calls == cleanups, "cleaned within the total: %d", r);
  teardown();
}

/* Oversold: the virtual total is 4 GiB, the physical slice 2 GiB. Q-27: held
 * to the total only, as CUDA's calls that cannot fall back to UVA are; the
 * physical card's own limit is left to the driver. */
static void oversold_admission(void) {
  setup();
  g_stub.memory_oversold[1] = 1;
  g_stub.total_memory[1] = 4 * GIB;
  device_on(&g_a, NULL);
  /* within both */
  g_stub.pod_used[1] = 1 * GIB;
  g_stub.vmem_used[1] = g_stub.vmem_after_cleanup[1] = 1 * GIB;
  VkResult r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_SUCCESS, "within the slice and the total: %d", r);
  /* over the slice, within the total (1792 + 1024 vmem + 512 <= 4096): admitted */
  g_stub.pod_used[1] = 1792 * MIB;
  int calls = g_chain[0].allocate_calls;
  r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_SUCCESS && g_chain[0].allocate_calls == calls + 1, "over the slice within the total refused: %d",
        r);
  /* the driver's own answer when the card is really full goes back as it is */
  g_chain[0].allocate_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
  g_stub.oom_calls = 0;
  r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY && g_chain[0].allocate_calls == calls + 2,
        "the driver's out-of-memory not passed through: %d", r);
  g_chain[0].allocate_result = VK_SUCCESS;
  /* over the total by the usage alone */
  g_stub.pod_used[1] = 3840 * MIB;
  g_stub.vmem_used[1] = g_stub.vmem_after_cleanup[1] = 0;
  g_stub.oom_calls = 0;
  r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY && g_stub.oom_calls == 1 && g_stub.oom_reason == METRICS_OOM_TOTAL_LIMIT,
        "over the total: %d, oom %d", r, g_stub.oom_calls);
  /* within the slice, over the total because of the vmem */
  g_stub.pod_used[1] = 1 * GIB;
  g_stub.vmem_used[1] = g_stub.vmem_after_cleanup[1] = 2816 * MIB;
  g_stub.oom_calls = 0;
  r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY, "over the virtual total: %d", r);
  CHECK(g_stub.oom_calls == 1 && g_stub.oom_reason == METRICS_OOM_TOTAL_LIMIT, "oom %d reason %d",
        g_stub.oom_calls, (int)g_stub.oom_reason);
  teardown();
}

/* Q-11: memory types the next layer does not report (none at all) cannot be
 * told apart, so all of them are checked (C-5), host types included. */
static void types_unknown(void) {
  setup();
  g_chain[0].memory.memoryTypeCount = 0;
  device_on(&g_a, NULL);
  g_stub.pod_used[1] = 2 * GIB;
  VkResult r = allocate(TYPE_HOST, 64 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY, "unknown memory types let through: %d", r);
  CHECK(g_stub.used_calls == 1, "not checked (%d usage reads)", g_stub.used_calls);
  teardown();
}

static void memory_types(void) {
  setup();
  device_on(&g_a, NULL);
  g_stub.pod_used[1] = 2 * GIB;
  VkResult r = allocate(TYPE_HOST, 4 * GIB);
  CHECK(r == VK_SUCCESS && g_stub.lock_calls == 0 && g_stub.used_calls == 0, "host memory checked: %d", r);
  r = allocate(3, 4 * GIB);
  CHECK(r == VK_SUCCESS && g_stub.lock_calls == 0, "host cached memory checked: %d", r);
  r = allocate(TYPE_REBAR, 64 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY, "ReBAR memory not checked: %d", r);
  r = allocate(31, 64 * MIB); /* no such type: the driver's to refuse */
  CHECK(r == VK_SUCCESS && g_chain[0].allocate_calls == 3, "unknown type not forwarded: %d", r);
  teardown();
}

static void imports(void) {
  setup();
  device_on(&g_a, NULL);
  g_stub.pod_used[1] = 2 * GIB;
  VkImportMemoryFdInfoKHR fd = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
                                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                                .fd = 3};
  VkResult r = allocate_next(TYPE_VRAM, 512 * MIB, &fd);
  CHECK(r == VK_SUCCESS && g_stub.used_calls == 0 && g_stub.lock_calls == 0, "import checked: %d", r);
  fd.fd = -1;
  r = allocate_next(TYPE_VRAM, 512 * MIB, &fd);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY && locks_balanced(), "fake import not checked: %d", r);
  VkExportMemoryAllocateInfo export_info = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
  r = allocate_next(TYPE_VRAM, 512 * MIB, &export_info);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY, "exportable allocation not checked: %d", r);
  teardown();
}

static void usage_unknown(void) {
  setup();
  device_on(&g_a, NULL);
  g_stub.lock_fails = 1;
  VkResult r = allocate(TYPE_VRAM, 1 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY && g_chain[0].allocate_calls == 0 &&
        g_stub.used_calls == 0, "allocation after lock failure: %d", r);
  g_stub.lock_fails = 0;
  g_stub.used_fails = 1;
  r = allocate(TYPE_VRAM, 1 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY, "allocated without knowing the usage: %d", r);
  CHECK(g_chain[0].allocate_calls == 0 && g_stub.lock_calls == g_stub.unlock_calls + 1, "driver %d, locks %d/%d", g_chain[0].allocate_calls,
        g_stub.lock_calls, g_stub.unlock_calls);
  g_stub.used_fails = 0;
  CHECK(allocate(TYPE_VRAM, 1 * MIB) == VK_SUCCESS && g_chain[0].allocate_calls == 1,
        "allocation did not recover after a complete sample");
  teardown();
}

static void unresolved_and_unmanaged(void) {
  setup_with(0); /* A's UUID cannot be read */
  device_on(&g_a, NULL);
  VkResult r = allocate(TYPE_VRAM, 1 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY && g_chain[0].allocate_calls == 0, "UNRESOLVED allowed: %d", r);
  CHECK(locks_balanced(), "locks after UNRESOLVED");
  r = allocate(TYPE_HOST, 1 * MIB);
  CHECK(r == VK_SUCCESS, "host memory of an UNRESOLVED device refused: %d", r);
  teardown();

  setup();
  g_stub.slot_active[1] = 0; /* A is not this container's */
  layer_destroy_instance(&g_instance_one);
  VkInstance out;
  REQUIRE(layer_create_instance(0, &g_instance_one, VK_SUCCESS, &out) == VK_SUCCESS, "create instance");
  device_on(&g_a, NULL);
  g_stub.pod_used[1] = 100 * GIB;
  r = allocate(TYPE_VRAM, 4 * GIB);
  CHECK(r == VK_SUCCESS && g_stub.lock_calls == 0 && g_stub.used_calls == 0, "unmanaged device checked: %d", r);
  teardown();

  setup();
  g_stub.memory_limit[1] = 0;
  device_on(&g_a, NULL);
  g_stub.pod_used[1] = 100 * GIB;
  r = allocate(TYPE_VRAM, 4 * GIB);
  CHECK(r == VK_SUCCESS && g_stub.lock_calls == 0, "unlimited device checked: %d", r);
  /* no limit, so no orphan could get past one: not tracked, and its exports
   * never depend on the registry */
  VkExportMemoryAllocateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
  r = allocate_next(TYPE_VRAM, 256 * MIB, &exp);
  CHECK(r == VK_SUCCESS && g_stub.track_calls == 0, "exportable memory of an unlimited device tracked: %d, %d",
        r, g_stub.track_calls);
  teardown();
}

static void device_group(void) {
  setup();
  VkPhysicalDevice members[2] = {MOCK_PHYS(&g_a), MOCK_PHYS(&g_b)};
  VkDeviceGroupDeviceCreateInfo group = {.sType = VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO,
                                         .physicalDeviceCount = 2,
                                         .pPhysicalDevices = members};
  device_on(&g_a, &group);
  VkResult r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_SUCCESS && g_chain[0].locks_held_at_allocate == 2, "group: %d, %d locks held", r,
        g_chain[0].locks_held_at_allocate);
  CHECK(g_stub.lock_calls == 2 && g_stub.lock_order[0] == 0 && g_stub.lock_order[1] == 1,
        "lock order %d,%d: not ascending host index", g_stub.lock_order[0], g_stub.lock_order[1]);
  CHECK(g_stub.used_calls == 2 && locks_balanced(), "members checked %d", g_stub.used_calls);
  g_stub.pod_used[0] = 1792 * MIB; /* B, slot 0, is full */
  r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY && g_stub.oom_host == 0 && locks_balanced(),
        "a full member let through: %d", r);
  teardown();

  /* a group that leaves out the creator is not this device's: the creator alone */
  setup();
  VkPhysicalDevice other[1] = {MOCK_PHYS(&g_b)};
  group.physicalDeviceCount = 1;
  group.pPhysicalDevices = other;
  device_on(&g_a, &group);
  r = allocate(TYPE_VRAM, 512 * MIB);
  CHECK(r == VK_SUCCESS && g_stub.lock_calls == 1 && g_stub.lock_order[0] == 1, "creator alone: %d locks",
        g_stub.lock_calls);
  teardown();
}

static void disabled(void) {
  setenv("VGPU_VULKAN_DISABLE", "1", 1);
  setup();
  device_on(&g_a, NULL);
  g_stub.pod_used[1] = 100 * GIB;
  VkResult r = allocate(TYPE_VRAM, 4 * GIB);
  CHECK(r == VK_SUCCESS && g_stub.lock_calls == 0 && g_stub.used_calls == 0, "disabled layer checked: %d", r);
  VkPhysicalDeviceMemoryProperties p;
  LAYER_FN(MOCK_INSTANCE(&g_instance_one), vkGetPhysicalDeviceMemoryProperties)(MOCK_PHYS(&g_a), &p);
  CHECK(p.memoryHeaps[0].size == 10 * GIB, "disabled layer cut a heap");
  teardown();
  unsetenv("VGPU_VULKAN_DISABLE");
  setup();
  device_on(&g_a, NULL);
  g_stub.pod_used[1] = 100 * GIB;
  r = allocate(TYPE_VRAM, 4 * GIB);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY, "not enforced again after VGPU_VULKAN_DISABLE went: %d", r);
  teardown();
}

/* vulkan_memory_limit in vgpu.config is what turns the memory limit on for
 * the layer: with it 0 nothing is checked and no heap is cut, on a card whose
 * memory limit is set and whose container is over it (the control: with 1, the
 * same allocation is refused). */
static void memory_switch_off(void) {
  setup();
  device_on(&g_a, NULL);
  g_stub.pod_used[1] = 100 * GIB;
  CHECK(allocate(TYPE_VRAM, 4 * GIB) == VK_ERROR_OUT_OF_DEVICE_MEMORY, "control: refused with vulkan_memory_limit 1");
  teardown();
  setup();
  g_stub.vulkan_memory_limit = 0;
  device_on(&g_a, NULL);
  g_stub.pod_used[1] = 100 * GIB;
  VkResult r = allocate(TYPE_VRAM, 4 * GIB);
  CHECK(r == VK_SUCCESS && g_stub.lock_calls == 0 && g_stub.used_calls == 0,
        "checked with vulkan_memory_limit 0: %d", r);
  VkPhysicalDeviceMemoryProperties p;
  LAYER_FN(MOCK_INSTANCE(&g_instance_one), vkGetPhysicalDeviceMemoryProperties)(MOCK_PHYS(&g_a), &p);
  CHECK(p.memoryHeaps[0].size == 10 * GIB, "heap cut with vulkan_memory_limit 0");
  teardown();
}

static void degenerate_calls(void) {
  setup();
  device_on(&g_a, NULL);
  g_stub.pod_used[1] = 100 * GIB;
  PFN_vkAllocateMemory f = (PFN_vkAllocateMemory)g_gdpa(MOCK_DEVICE(&g_device_one), "vkAllocateMemory");
  VkDeviceMemory mem;
  VkResult r = f(MOCK_DEVICE(&g_device_one), NULL, NULL, &mem);
  CHECK(r == VK_SUCCESS && g_chain[0].allocate_calls == 1 && g_stub.lock_calls == 0, "NULL info not forwarded");
  VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 1};
  r = f(MOCK_DEVICE(&g_device_one), &info, NULL, NULL);
  CHECK(r == VK_SUCCESS && g_chain[0].allocate_calls == 2, "NULL memory not forwarded");
  r = f(MOCK_DEVICE(&g_unregistered), &info, NULL, &mem);
  CHECK(r == VK_ERROR_INITIALIZATION_FAILED && g_chain[0].allocate_calls == 2, "unknown device: %d", r);
  teardown();
}

/* O3: exportable device memory is tracked, its fd exports watched and its
 * release reported (docs/library_orphan_export_accounting_design.md 3.5). */
static VkResult get_fd(VkExternalMemoryHandleTypeFlagBits type, int *fd) {
  VkMemoryGetFdInfoKHR info = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
                               .memory = (VkDeviceMemory)(uintptr_t)0x1000,
                               .handleType = type};
  PFN_vkGetMemoryFdKHR f = (PFN_vkGetMemoryFdKHR)g_gdpa(MOCK_DEVICE(&g_device_one), "vkGetMemoryFdKHR");
  REQUIRE(f != NULL, "GDPA(vkGetMemoryFdKHR) = NULL");
  return f(MOCK_DEVICE(&g_device_one), &info, fd);
}

static void free_memory(void) {
  PFN_vkFreeMemory f = (PFN_vkFreeMemory)g_gdpa(MOCK_DEVICE(&g_device_one), "vkFreeMemory");
  REQUIRE(f != NULL, "GDPA(vkFreeMemory) = NULL");
  f(MOCK_DEVICE(&g_device_one), (VkDeviceMemory)(uintptr_t)0x1000, NULL);
}

/* How many times the driver had freed memory when the release was reported. */
static int g_frees_at_release = -1;
static void note_frees(void) { g_frees_at_release = g_chain[0].free_calls; }

static void exportable_memory(void) {
  setup();
  device_on(&g_a, NULL);
  PFN_vkVoidFunction f = g_gdpa(MOCK_DEVICE(&g_device_one), "vkGetMemoryFdKHR");
  CHECK(f != SENTINEL(0) && f != SENTINEL(1), "vkGetMemoryFdKHR not hooked");
  f = g_gdpa(MOCK_DEVICE(&g_device_one), "vkFreeMemory");
  CHECK(f != SENTINEL(0) && f != SENTINEL(1), "vkFreeMemory not hooked");

  VkExportMemoryAllocateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
  VkResult r = allocate_next(TYPE_VRAM, 256 * MIB, &exp);
  CHECK(r == VK_SUCCESS && g_stub.track_calls == 1, "exportable allocation not tracked: %d, %d", r,
        g_stub.track_calls);
  CHECK(g_stub.track_kind == ORPHAN_KIND_VULKAN && g_stub.track_object == 0x1000 && g_stub.track_host == 1 &&
            g_stub.track_bytes == 256 * MIB,
        "tracked kind %d object 0x%llx host %d bytes %llu", g_stub.track_kind,
        (unsigned long long)g_stub.track_object, g_stub.track_host, (unsigned long long)g_stub.track_bytes);
  exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  allocate_next(TYPE_VRAM, MIB, &exp);
  CHECK(g_stub.track_calls == 2, "dma-buf exportable not tracked");
  allocate(TYPE_VRAM, MIB);
  CHECK(g_stub.track_calls == 2, "plain allocation tracked");
  exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
  allocate_next(TYPE_HOST, MIB, &exp);
  CHECK(g_stub.track_calls == 2, "exportable host memory tracked");
  g_stub.pod_used[1] = 2 * GIB;
  r = allocate_next(TYPE_VRAM, MIB, &exp);
  CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY && g_stub.track_calls == 2, "refused allocation tracked");
  g_stub.pod_used[1] = 0;
  g_chain[0].allocate_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
  allocate_next(TYPE_VRAM, MIB, &exp);
  CHECK(g_stub.track_calls == 2, "allocation the driver failed tracked");
  g_chain[0].allocate_result = VK_SUCCESS;

  int fd = -1;
  r = get_fd(VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, &fd);
  CHECK(r == VK_SUCCESS && fd == 77 && g_chain[0].get_fd_calls == 1, "vkGetMemoryFdKHR not forwarded");
  CHECK(g_stub.exported_calls == 1 && g_stub.exported_object == 0x1000 && g_stub.exported_fd == 77,
        "export not watched: %d calls, fd %d", g_stub.exported_calls, g_stub.exported_fd);
  get_fd(VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, &fd);
  CHECK(g_stub.exported_calls == 2, "dma-buf export not watched");
  g_chain[0].get_fd_result = VK_ERROR_TOO_MANY_OBJECTS;
  r = get_fd(VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, &fd);
  CHECK(r == VK_ERROR_TOO_MANY_OBJECTS && g_stub.exported_calls == 2, "failed export watched");
  g_chain[0].get_fd_result = VK_SUCCESS;
  /* R-2: an fd that cannot be watched is refused -- closed by the tracker,
   * the export failed with the error the upstream layer uses */
  g_stub.refuse_export = 1;
  fd = 5;
  r = get_fd(VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, &fd);
  CHECK(r == VK_ERROR_OUT_OF_HOST_MEMORY, "an unwatched export returned %d", r);
  CHECK(fd == -1, "the caller got fd %d from a refused export", fd);
  CHECK(g_stub.exported_calls == 3 && g_stub.exported_fd == 77, "the refused export was not offered for watching");
  g_stub.refuse_export = 0;

  g_stub.on_released = note_frees;
  free_memory();
  CHECK(g_chain[0].free_calls == 1 && g_stub.released_calls == 1 && g_stub.released_object == 0x1000,
        "release not reported: forwarded %d, reported %d", g_chain[0].free_calls, g_stub.released_calls);
  /* marked before the driver frees it, or an allocation checked in between
   * misses the memory (docs/library_orphan_export_accounting_design.md 3.5) */
  CHECK(g_frees_at_release == 0, "release reported after the driver freed the memory (%d frees before)",
        g_frees_at_release);
  teardown();

  /* a device without VK_KHR_external_memory_fd: the command stays absent */
  setup();
  g_chain[0].no_get_fd = 1;
  device_on(&g_a, NULL);
  CHECK(g_gdpa(MOCK_DEVICE(&g_device_one), "vkGetMemoryFdKHR") == NULL,
        "vkGetMemoryFdKHR offered on a device without the extension");
  teardown();

  /* unmanaged: nothing to charge it to */
  setup();
  g_stub.slot_active[1] = 0;
  layer_destroy_instance(&g_instance_one);
  VkInstance out;
  REQUIRE(layer_create_instance(0, &g_instance_one, VK_SUCCESS, &out) == VK_SUCCESS, "create instance");
  device_on(&g_a, NULL);
  allocate_next(TYPE_VRAM, MIB, &exp);
  CHECK(g_stub.track_calls == 0, "exportable memory of an unmanaged device tracked");
  teardown();
}

int main(void) {
  layer_open();
  pure_functions();
  within_and_over();
  memory_types();
  imports();
  usage_unknown();
  virtual_total();
  oversold_admission();
  types_unknown();
  unresolved_and_unmanaged();
  device_group();
  disabled();
  memory_switch_off();
  degenerate_calls();
  exportable_memory();
  return vk_test_report("test_vk_alloc");
}
