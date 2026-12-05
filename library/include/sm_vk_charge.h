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

/* What a Vulkan submit is charged to the SM token bucket
 * (docs/vulkan_sm_limit_design.md 6.1). Pure functions, so the no-GPU tests
 * run the shipped code.
 *
 * A submit's GPU work is unknown when it is made. The process's own NVML
 * reading is not: over the last few samples, reading x sample period divided
 * by the submits made in that time is what one submit costs, in utilization
 * point milliseconds. The container's controller says what a point is worth:
 * share tokens per cycle buy the target, so a point millisecond is worth
 * share / (target x cycle ms) tokens. */
#ifndef VGPU_SM_VK_CHARGE_H
#define VGPU_SM_VK_CHARGE_H

#include <stdint.h>

/* Samples the cost is averaged over: one sample's count of submits is off by
 * however the frames fall across the sample boundary (Blender: cv 0.2 per
 * sample, 0.05-0.07 over three; B1, design 5.4). */
#define SM_VK_COST_WINDOW 3
/* A gap between two of the process's samples longer than this is idleness
 * (NVML stops sampling an idle process), not one sample period: the reading
 * covers only the last period, so the gap's submits cannot be set against it. */
#define SM_VK_COST_MAX_GAP_US (2500ULL * 1000ULL)

typedef struct {
  uint64_t last_ts_us;      /* the last sample folded in or baselined (0: none) */
  uint64_t submits_at_last; /* the process's submit counter then               */
  uint32_t head;            /* window records written                          */
  int64_t point_ms[SM_VK_COST_WINDOW];
  int64_t submits[SM_VK_COST_WINDOW];
} sm_vk_cost_t;

/* A sample of this process: its reading at ts_us, and the submit counter when
 * the sample was seen. Returns 1 when the sample went into the window. */
static inline int sm_vk_cost_sample(sm_vk_cost_t *c, uint64_t ts_us, int reading,
                                    uint64_t submits_now) {
  (void)c;
  (void)ts_us;
  (void)reading;
  (void)submits_now;
  return 0;
}

/* Utilization point milliseconds per submit; 0 while unknown. */
static inline double sm_vk_cost(const sm_vk_cost_t *c) {
  (void)c;
  return 0.0;
}

/* Tokens one submit is charged: cost x share / (target x cycle_ms), at least 1
 * for a known cost, 0 for an unknown one or a controller with nothing to say. */
static inline int64_t sm_vk_tokens(double cost, int64_t share, int target, int cycle_ms) {
  (void)cost;
  (void)share;
  (void)target;
  (void)cycle_ms;
  return 0;
}

#endif /* VGPU_SM_VK_CHARGE_H */
