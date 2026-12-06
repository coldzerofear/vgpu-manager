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
 * the sample was seen. Returns 1 when the sample went into the window. The
 * first sample, one after a long gap, and a counter that went backwards (a
 * forked child counts afresh) only set the baseline: the submits since then
 * cannot be set against the reading. Older and repeated samples are ignored. */
static inline int sm_vk_cost_sample(sm_vk_cost_t *c, uint64_t ts_us, int reading,
                                    uint64_t submits_now) {
  if (ts_us <= c->last_ts_us) {
    return 0;
  }
  uint64_t gap = ts_us - c->last_ts_us;
  int fold = c->last_ts_us != 0 && gap <= SM_VK_COST_MAX_GAP_US && submits_now >= c->submits_at_last;
  if (fold) {
    uint32_t k = c->head % SM_VK_COST_WINDOW;
    c->point_ms[k] = (int64_t)(reading < 0 ? 0 : reading) * (int64_t)(gap / 1000ULL);
    c->submits[k] = (int64_t)(submits_now - c->submits_at_last);
    c->head++;
  }
  c->last_ts_us = ts_us;
  c->submits_at_last = submits_now;
  return fold;
}

/* Where the process's own sample query starts (NVML returns every sample
 * after it, averaged per process): just after the last sample taken in, so a
 * new sample is not mixed with the one already counted -- the same sample
 * read 59, then 99, on a 2080 Ti with a fixed look-back. Before any sample,
 * one sample period and a half back from now_us. */
static inline uint64_t sm_vk_query_since(const sm_vk_cost_t *c, uint64_t now_us) {
  if (c->last_ts_us != 0) {
    return c->last_ts_us;
  }
  return now_us > 1500000ULL ? now_us - 1500000ULL : 0;
}

/* Utilization point milliseconds per submit; 0 while unknown. */
static inline double sm_vk_cost(const sm_vk_cost_t *c) {
  uint32_t n = c->head < SM_VK_COST_WINDOW ? c->head : SM_VK_COST_WINDOW;
  int64_t points = 0, submits = 0;
  for (uint32_t i = 0; i < n; i++) {
    points += c->point_ms[i];
    submits += c->submits[i];
  }
  return submits > 0 ? (double)points / (double)submits : 0.0;
}

/* Tokens one submit is charged: cost x share / (target x cycle_ms), at least 1
 * for a known cost, 0 for an unknown one. Bounded at a quarter of int64 so the
 * bucket's arithmetic cannot overflow.
 *
 * Without a share (none yet, or the controller cut it to 0) a point is priced
 * at the device's pool per cycle buying 100 points. A pure Vulkan process
 * charges nothing before its first samples, so the controller's first
 * estimate is 0; priced at that, the submits would stay free for good. Priced
 * at the pool, they hand the controller a consumption, and the share it then
 * estimates prices a submit the same. */
static inline int64_t sm_vk_tokens(double cost, int64_t share, int target, int cycle_ms,
                                   int64_t pool) {
  if (!(cost > 0.0) || target <= 0 || cycle_ms <= 0) {
    return 0;
  }
  double t;
  if (share > 0) {
    t = cost * (double)share / ((double)target * (double)cycle_ms);
  } else if (pool > 0) {
    t = cost * (double)pool / (100.0 * (double)cycle_ms);
  } else {
    return 0;
  }
  const double cap = (double)(INT64_MAX / 4);
  if (t >= cap) {
    return INT64_MAX / 4;
  }
  int64_t tokens = (int64_t)(t + 0.5);
  return tokens < 1 ? 1 : tokens;
}

/* Whether a Vulkan submit is already paid for by the process's CUDA launches
 * (design 9). A process with CUDA kernels and Vulkan submits on one card is
 * charged by its CUDA launches; its NVML reading holds both loads, so a
 * Vulkan price derived from that reading charges the CUDA work a second time,
 * a few hundred milliseconds per submit.
 *
 * `launched` says whether the process launched CUDA work on the card since
 * the last call. The window starts at the call that sees it, not at the
 * launch (the hot path reads no clock): a submit after a long pause is
 * spared for one window after a single earlier launch at most. */
#define SM_VK_CUDA_WINDOW_NS (2000LL * 1000LL * 1000LL)

typedef struct {
  int64_t last_ns; /* when a CUDA launch was last seen */
  int seen;        /* 0 until the first one            */
} sm_vk_cuda_t;

static inline int sm_vk_cuda_covers(sm_vk_cuda_t *s, int launched, int64_t now_ns) {
  if (launched) {
    s->last_ns = now_ns;
    s->seen = 1;
  }
  return s->seen && now_ns - s->last_ns <= SM_VK_CUDA_WINDOW_NS;
}

#endif /* VGPU_SM_VK_CHARGE_H */
