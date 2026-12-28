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

#ifndef VGPU_VK_TEST_STUBS_H
#define VGPU_VK_TEST_STUBS_H

#include <vulkan/vulkan_core.h>

#include "include/metrics.h"

#define STUB_SLOTS 4

typedef struct {
  int load_calls, mapping_calls, uuid_lookups, loader_enumerations;
  char last_uuid[64];
  char slot_uuid[STUB_SLOTS][64];
  int slot_active[STUB_SLOTS];
  int loader_has_extcaps;
  int no_loader; /* dlsym(RTLD_DEFAULT) finds no loader */
  int real_dlsym; /* get_real_dlsym() is the real dlsym: no stub loader at all */
  /* the container's view of each slot */
  int memory_limit[STUB_SLOTS], memory_oversold[STUB_SLOTS];
  uint64_t total_memory[STUB_SLOTS], real_memory[STUB_SLOTS];
  uint64_t pod_used[STUB_SLOTS]; /* NVML usage of the container */
  uint64_t pod_self[STUB_SLOTS]; /* this process's entry of the same enumeration */
  int used_fails;                /* get_used_gpu_memory_by_host_index fails */
  int lock_fails;
  int used_calls, lock_calls, unlock_calls;
  int lock_order[8]; /* host indexes, in the order they were locked */
  int oom_calls, oom_host;
  /* orphan.h, as the layer drives it */
  int track_calls, track_kind, track_host, exported_calls, exported_fd, released_calls;
  uint64_t track_object, track_bytes, exported_object, released_object;
  void (*on_released)(void); /* called from orphan_track_released, for ordering checks */
  int refuse_export;          /* orphan_export_refused() answers 1: the fd could not be watched */
  metrics_oom_reason_t oom_reason;
  /* the container's virtual memory (vmem_node) per slot, and what is left of
   * it once the entries of dead processes are cleaned */
  uint64_t vmem_used[STUB_SLOTS], vmem_after_cleanup[STUB_SLOTS];
  int vmem_calls, cleanup_calls;
  /* vgpu_sm_attach_host: what the layer passed, and whether the slot limits cores */
  int core_limit[STUB_SLOTS];
  int attach_calls, attach_host, attach_sm_count, attach_threads_per_sm;
  int attach_fails; /* the limiter could not attach (no NVML handle) */
  /* vgpu_sm_vk_submit: one charge per submit, for this host */
  int charge_calls, charge_host;
  /* vgpu.config's Vulkan switches; stub_reset() turns both on */
  int vulkan_memory_limit, vulkan_core_limit;
} stub_state_t;

extern stub_state_t g_stub;
void stub_reset(void);

#endif /* VGPU_VK_TEST_STUBS_H */
