#!/usr/bin/env bash
#
# Copyright 2026 coldzerofear
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     https://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# Vulkan SM limiting (docs/vulkan_sm_limit_design.md 6.1): a pure Vulkan
# process -- the library loaded only as the layer -- is held to its core
# limit by charging its submits to the SM token bucket. The probe submits a
# busy compute shader back to back (3.7 ms per submit, about 99% alone); its
# own NVML reading is averaged from 8 s on (the first seconds are the
# controller's ramp and the cost estimate's first samples).
#   1. hard 30: steady reading 30 +- 6
#   2. soft 20 / 50, the card to itself (burst to the soft limit): 50 +- 8
#   3. no limit: about 99 (control: the load is real)
#
# Usage:  run_sm_limit.sh <path/to/libvgpu-control.so> <out-dir>
set -o errexit -o nounset -o pipefail
export USAGE="<libvgpu-control.so> <out-dir>"
# shellcheck source=common.sh
source "$(dirname "$0")/common.sh"
gcc -std=gnu11 -O2 -I"$HERE/../probes" -I"$LIBDIR/include" "$HERE/../probes/vk_sm_probe.c" \
  -o "$WORK/vk_sm_probe" -ldl
gcc -std=gnu11 -O2 -I"$HERE/../probes" -I"$LIBDIR/include" "$HERE/../probes/nvml_util_sampler.c" \
  -o "$WORK/nvml_util_sampler" -ldl
status=0
fail() { echo "FAIL: $*"; status=1; }

# limited <name> [VAR=value ...]: the probe for 25 s under the given limits;
# prints the mean of its own NVML samples from 8 s on.
limited() {
  local name="$1"
  shift
  RUN_SECONDS=26 "$WORK/nvml_util_sampler" "$UUID" >"$OUT/$name.nvml" 2>&1 &
  local s=$!
  layered "$name" env MANAGER_VISIBLE_DEVICES="$UUID" RUN_SECONDS=25 ITERS=200000 DEPTH=2 "$@" \
    "$WORK/vk_sm_probe" >"$OUT/$name.probe" 2>&1 &
  local p=$!
  wait "$p" || true
  wait "$s" || true
  # the probe is the only process on the card: the pid with the most samples
  awk '/^SAMPLE/ { split($2, p, "="); split($3, m, "="); split($4, t, "=");
      n[p[2]]++; if (!(p[2] in t0)) t0[p[2]] = t[2];
      if (t[2] - t0[p[2]] >= 8000000) { s[p[2]] += m[2]; k[p[2]]++ } }
    END { best = ""; for (q in n) if (best == "" || n[q] > n[best]) best = q;
      if (best != "" && k[best]) printf "%.1f %d\n", s[best] / k[best], k[best]; else print "0 0" }' \
    "$OUT/$name.nvml"
}
within() { awk -v x="$1" -v lo="$2" -v hi="$3" 'BEGIN { exit !(x >= lo && x <= hi) }'; }

echo "== 1. hard 30"
read -r hard n < <(limited hard30 CUDA_CORE_LIMIT=30)
echo "reading $hard over $n samples; probe: $(grep SUMMARY "$OUT/hard30.probe" || true)"
within "$hard" 24 36 || fail "hard 30: steady reading $hard"

echo "== 2. soft 20 / 50, alone on the card"
read -r soft n < <(limited soft CUDA_CORE_LIMIT=20 CUDA_CORE_SOFT_LIMIT=50)
echo "reading $soft over $n samples; probe: $(grep SUMMARY "$OUT/soft.probe" || true)"
within "$soft" 42 58 || fail "soft 20/50: steady reading $soft"

echo "== 3. no limit"
read -r free n < <(limited free)
echo "reading $free over $n samples; probe: $(grep SUMMARY "$OUT/free.probe" || true)"
within "$free" 90 100 || fail "no limit: reading $free, the load is not real"

echo "exit status $status"
exit "$status"
