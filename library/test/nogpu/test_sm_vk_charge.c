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

/* The Vulkan submit charge (include/sm_vk_charge.h, design 6.1): the cost
 * per submit from the process's own samples, and its price in tokens. */
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "include/sm_vk_charge.h"

static int checks, failures;
#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    checks++;                                                                  \
    if (!(cond)) {                                                             \
      failures++;                                                              \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fprintf(stderr, "\n");                                                   \
    }                                                                          \
  } while (0)

#define SEC 1000000ULL
static double dabs(double x) { return x < 0 ? -x : x; }
static int near(double a, double b) { return dabs(a - b) <= 1e-9 * (dabs(b) + 1.0); }

/* The first sample only sets the baseline: its reading covers time before
 * the counter's start. */
static void first_sample_baselines(void) {
  sm_vk_cost_t c;
  memset(&c, 0, sizeof(c));
  CHECK(sm_vk_cost_sample(&c, 10 * SEC, 40, 500) == 0, "first sample folded");
  CHECK(sm_vk_cost(&c) == 0.0, "cost after one sample: %f", sm_vk_cost(&c));
  CHECK(sm_vk_cost_sample(&c, 11 * SEC, 50, 600) == 1, "second sample not folded");
  /* 50 points over 1000 ms, 100 submits: 500 point ms each */
  CHECK(near(sm_vk_cost(&c), 500.0), "cost %f, want 500", sm_vk_cost(&c));
}

/* The window: the last three samples' sums, older ones drop out. */
static void window_of_three(void) {
  sm_vk_cost_t c;
  memset(&c, 0, sizeof(c));
  sm_vk_cost_sample(&c, 1 * SEC, 0, 0);
  sm_vk_cost_sample(&c, 2 * SEC, 50, 100);  /* 50000 / 100 */
  sm_vk_cost_sample(&c, 3 * SEC, 50, 300);  /* 50000 / 200 */
  CHECK(near(sm_vk_cost(&c), 100000.0 / 300.0), "two samples: %f", sm_vk_cost(&c));
  sm_vk_cost_sample(&c, 4 * SEC, 30, 400);  /* 30000 / 100 */
  CHECK(near(sm_vk_cost(&c), 130000.0 / 400.0), "three samples: %f", sm_vk_cost(&c));
  sm_vk_cost_sample(&c, 5 * SEC, 30, 500);  /* 30000 / 100; the first drops out */
  CHECK(near(sm_vk_cost(&c), 110000.0 / 400.0), "window slid: %f", sm_vk_cost(&c));
}

/* The period is each sample's own (time since the previous one). */
static void uneven_periods(void) {
  sm_vk_cost_t c;
  memset(&c, 0, sizeof(c));
  sm_vk_cost_sample(&c, 1 * SEC, 0, 0);
  sm_vk_cost_sample(&c, 1 * SEC + 500000, 40, 10); /* 40 x 500 ms / 10 */
  CHECK(near(sm_vk_cost(&c), 2000.0), "half-second period: %f", sm_vk_cost(&c));
}

/* One long submit spanning a sample: no submit in that period, its time is
 * still the submits' cost, and nothing divides by zero. */
static void a_period_without_submits(void) {
  sm_vk_cost_t c;
  memset(&c, 0, sizeof(c));
  sm_vk_cost_sample(&c, 1 * SEC, 0, 0);
  CHECK(sm_vk_cost_sample(&c, 2 * SEC, 99, 0) == 1, "sample without submits not folded");
  CHECK(sm_vk_cost(&c) == 0.0, "cost without any submit: %f", sm_vk_cost(&c));
  sm_vk_cost_sample(&c, 3 * SEC, 99, 1);
  CHECK(near(sm_vk_cost(&c), 198000.0), "cost over two periods, one submit: %f", sm_vk_cost(&c));
}

/* Old, repeated and long-gapped samples. */
static void stale_and_gaps(void) {
  sm_vk_cost_t c;
  memset(&c, 0, sizeof(c));
  sm_vk_cost_sample(&c, 10 * SEC, 0, 0);
  sm_vk_cost_sample(&c, 11 * SEC, 50, 100);
  double before = sm_vk_cost(&c);
  CHECK(sm_vk_cost_sample(&c, 11 * SEC, 99, 900) == 0, "the same sample folded twice");
  CHECK(sm_vk_cost_sample(&c, 10 * SEC, 99, 900) == 0, "an older sample folded");
  CHECK(near(sm_vk_cost(&c), before), "cost moved on a stale sample");
  /* idle 5 s: baselined again, the window kept */
  CHECK(sm_vk_cost_sample(&c, 16 * SEC, 99, 2000) == 0, "a sample after a long gap folded");
  CHECK(near(sm_vk_cost(&c), before), "cost moved over the gap");
  CHECK(sm_vk_cost_sample(&c, 17 * SEC, 20, 2100) == 1, "the sample after the new baseline");
  CHECK(near(sm_vk_cost(&c), 70000.0 / 200.0), "cost after the gap: %f", sm_vk_cost(&c));
  /* a counter that went backwards (a forked child's fresh counter) baselines */
  CHECK(sm_vk_cost_sample(&c, 18 * SEC, 20, 5) == 0, "a counter gone backwards folded");
}

/* The price: share tokens per 100 ms cycle buy the target. */
#define POOL (68LL * 1024LL * 32LL) /* a 2080 Ti's pool */
static void tokens(void) {
  /* 500 point ms per submit, share 3000 for target 50: 500 x 3000 / (50 x 100) */
  CHECK(sm_vk_tokens(500.0, 3000, 50, 100, POOL) == 300, "tokens %lld, want 300",
        (long long)sm_vk_tokens(500.0, 3000, 50, 100, POOL));
  CHECK(sm_vk_tokens(0.0, 3000, 50, 100, POOL) == 0, "unknown cost charged");
  CHECK(sm_vk_tokens(500.0, 3000, 0, 100, POOL) == 0, "no target, charged");
  CHECK(sm_vk_tokens(500.0, 3000, 50, 0, POOL) == 0, "no cycle, charged");
  CHECK(sm_vk_tokens(0.001, 3000, 50, 100, POOL) == 1, "a tiny known cost is free");
  /* never past a quarter of int64, however large the inputs */
  int64_t big = sm_vk_tokens(1e12, INT64_MAX / 2, 1, 1, POOL);
  CHECK(big > 0 && big <= INT64_MAX / 4, "huge charge %lld", (long long)big);
  /* the pure-Vulkan fixed point: charges at k = share / target over a
   * window reproduce share x reading / target per cycle */
  double cost = 0.376 * 1000.0; /* 3.76 ms per submit at 100 points: 0.376 point s */
  int64_t share = 40000;
  int64_t per_cycle = sm_vk_tokens(cost, share, 30, 100, POOL) * 26; /* 263 submits/s, per 100 ms */
  CHECK(llabs(per_cycle - share * 99 / 30) < share / 20, "per cycle %lld, want about %lld",
        (long long)per_cycle, (long long)(share * 99 / 30));
}

/* No share yet. A pure Vulkan process's submits cost nothing until its first
 * samples, so the controller's first estimate is 0 (consumption 0 against a
 * reading of 99), and priced at that share they would stay free for good --
 * hard 30 read 99 on a 2080 Ti. Without a share a point is priced at a full
 * pool per cycle buying 100 points; the charges then give the controller a
 * consumption to estimate from. */
static void no_share_yet(void) {
  /* 500 x POOL / (100 x 100) */
  int64_t want = (int64_t)(500.0 * (double)POOL / 10000.0 + 0.5);
  CHECK(sm_vk_tokens(500.0, 0, 50, 100, POOL) == want, "share 0: %lld, want %lld",
        (long long)sm_vk_tokens(500.0, 0, 50, 100, POOL), (long long)want);
  CHECK(sm_vk_tokens(500.0, -5, 50, 100, POOL) == want, "negative share: %lld",
        (long long)sm_vk_tokens(500.0, -5, 50, 100, POOL));
  CHECK(sm_vk_tokens(500.0, 0, 50, 100, 0) == 0, "no share and no pool, charged");
  /* the controller's next estimate from those charges, C x u / m with C the
   * process's charges per cycle and m its reading, is a positive share whose
   * price equals the fallback's: no jump at the switch */
  double c = 376.0;
  int reading = 99, target = 30, n_per_cycle = 26;
  int64_t charged = sm_vk_tokens(c, 0, target, 100, POOL) * n_per_cycle;
  int64_t est_share = charged * target / reading;
  int64_t again = sm_vk_tokens(c, est_share, target, 100, POOL);
  int64_t first = sm_vk_tokens(c, 0, target, 100, POOL);
  CHECK(est_share > 0 && llabs(again - first) <= first / 20 + 1, "price %lld after the first estimate, %lld before",
        (long long)again, (long long)first);
}

/* Where the process's own sample query starts: just after the last sample
 * taken in. NVML averages every sample after the time it is given, so a
 * window reaching back past that sample mixes the new one with it (the same
 * sample read 59, then 99, on a 2080 Ti). Before any sample: one sample
 * period and a half back. */
static void query_cursor(void) {
  sm_vk_cost_t c;
  memset(&c, 0, sizeof(c));
  CHECK(sm_vk_query_since(&c, 100 * SEC) == 100 * SEC - 1500000ULL, "first query from %llu",
        (unsigned long long)sm_vk_query_since(&c, 100 * SEC));
  sm_vk_cost_sample(&c, 99 * SEC, 40, 10);
  CHECK(sm_vk_query_since(&c, 100 * SEC) == 99 * SEC, "query from %llu, want the last sample",
        (unsigned long long)sm_vk_query_since(&c, 100 * SEC));
  CHECK(sm_vk_query_since(&c, 1000000ULL) == 99 * SEC, "a clock behind the sample moved the cursor");
  memset(&c, 0, sizeof(c));
  CHECK(sm_vk_query_since(&c, 1000000ULL) == 0, "first query before the epoch's first 1.5 s: %llu",
        (unsigned long long)sm_vk_query_since(&c, 1000000ULL));
}

/* A Vulkan submit is free while the process's CUDA launches pay for the card:
 * a CUDA launch was seen within the window. Not before the first launch, and
 * not once the window has run out without one. */
static void cuda_covers_vulkan(void) {
  const int64_t MS = 1000000LL, W = SM_VK_CUDA_WINDOW_NS;
  sm_vk_cuda_t s;
  memset(&s, 0, sizeof(s));
  CHECK(sm_vk_cuda_covers(&s, 0, 5000 * MS) == 0, "covered before any CUDA launch");
  CHECK(sm_vk_cuda_covers(&s, 0, 6000 * MS) == 0, "still covered with no launch");
  CHECK(sm_vk_cuda_covers(&s, 1, 7000 * MS) == 1, "a launch since the last submit does not cover");
  CHECK(sm_vk_cuda_covers(&s, 0, 7000 * MS + W / 2) == 1, "half a window after the launch");
  CHECK(sm_vk_cuda_covers(&s, 0, 7000 * MS + W) == 1, "exactly a window after the launch");
  CHECK(sm_vk_cuda_covers(&s, 0, 7000 * MS + W + 1) == 0, "covered past the window");
  CHECK(sm_vk_cuda_covers(&s, 0, 20000 * MS) == 0, "covered long after the last launch");
  /* a new launch renews it, one that came late too */
  CHECK(sm_vk_cuda_covers(&s, 1, 30000 * MS) == 1, "relaunch does not cover");
  CHECK(sm_vk_cuda_covers(&s, 0, 30000 * MS + W - 1) == 1, "inside the renewed window");
  /* a clock at zero is a time, not 'never' */
  memset(&s, 0, sizeof(s));
  CHECK(sm_vk_cuda_covers(&s, 1, 0) == 1, "launch at clock 0 does not cover");
  CHECK(sm_vk_cuda_covers(&s, 0, W) == 1, "window from clock 0");
  CHECK(sm_vk_cuda_covers(&s, 0, W + 1) == 0, "covered past the window from clock 0");
}

int main(void) {
  cuda_covers_vulkan();
  first_sample_baselines();
  window_of_three();
  uneven_periods();
  a_period_without_submits();
  stale_and_gaps();
  tokens();
  no_share_yet();
  query_cursor();
  fprintf(stderr, "test_sm_vk_charge: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
