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
# V3 on a real driver: heap sizes and VK_EXT_memory_budget as the container
# sees them, the latency of the budget query, and how often vulkaninfo asks.
# Host compatibility mode: every process on the GPU counts as the container's,
# which stands in for "another process of the same Pod".
#
# Usage:  run_memprops.sh <path/to/libvgpu-control.so> <out-dir> [latency-iterations]
set -o errexit -o nounset -o pipefail
export USAGE="<libvgpu-control.so> <out-dir> [latency-iterations]"
# shellcheck source=common.sh
source "$(dirname "$0")/common.sh"
ITERS="${3:-2000}"
build_probe vk_probe
status=0
expect() { # log, pattern
  if ! grep -qE "$2" "$OUT/$1.log"; then
    echo "FAIL: $1 lacks: $2"
    status=1
  fi
}
budget_line() { grep -E "^BUDGET heap=0 " "$OUT/$1.log" | sed -n 1p; }
available() { budget_line "$1" | sed -E 's/.*available_mib=(-?[0-9]+).*/\1/'; }

"$WORK/vk_probe" budget >"$OUT/10_no_layer.log" 2>&1
layered s11 env MANAGER_VISIBLE_DEVICES="$UUID" "$WORK/vk_probe" budget >"$OUT/11_no_limit.log" 2>&1
layered s12 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=2g "$WORK/vk_probe" budget >"$OUT/12_limit_2g.log" 2>&1
layered s13 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=4g CUDA_MEM_RATIO=2 CUDA_MEM_OVERSOLD=1 \
  "$WORK/vk_probe" budget >"$OUT/13_oversold.log" 2>&1
for c in 10_no_layer 11_no_limit 12_limit_2g 13_oversold; do echo "== $c"; grep "^BUDGET" "$OUT/$c.log"; done
size0() { budget_line "$1" | sed -E 's/.*size_mib=([0-9]+).*/\1/'; }
[[ $(size0 11_no_limit) == "$(size0 10_no_layer)" ]] || { echo "FAIL: heap changed without a limit"; status=1; }
expect 12_limit_2g "^BUDGET heap=0 flags=0x1 size_mib=2048 "
# Q-27: oversold, the heap is the total (4 GiB), not the physical slice
expect 13_oversold "^BUDGET heap=0 flags=0x1 size_mib=4096 "
# D-4 as VK_EXT_memory_budget defines it: heapBudget is lowered to what the
# container leaves this process, heapUsage stays this process's own usage.
field() { budget_line "$1" | sed -E "s/.*$2=(-?[0-9]+).*/\\1/"; }
for c in 12_limit_2g:2048 13_oversold:4096; do
  cap=${c#*:} c=${c%%:*}
  (( $(field "$c" budget_mib) <= cap )) || { echo "FAIL: $c heapBudget $(field "$c" budget_mib) MiB above the $cap MiB cap"; status=1; }
  (( $(field "$c" usage_mib) <= $(field 10_no_layer usage_mib) + 64 )) ||
    { echo "FAIL: $c heapUsage $(field "$c" usage_mib) MiB raised (no layer: $(field 10_no_layer usage_mib))"; status=1; }
done

# Another process holds 512 MiB (no layer, so it is only seen through NVML):
# what the container has left shrinks by about that much.
mkfifo "$WORK/hold.in"
"$WORK/vk_probe" hold 512 <"$WORK/hold.in" >"$OUT/20_holder.log" 2>&1 &
holder=$!
exec 7>"$WORK/hold.in"
for _ in $(seq 100); do grep -q "^READY" "$OUT/20_holder.log" && break; sleep 0.1; done
layered s21 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=2g "$WORK/vk_probe" budget >"$OUT/21_limit_2g_other_512.log" 2>&1
exec 7>&-
wait "$holder"
before=$(available 12_limit_2g) after=$(available 21_limit_2g_other_512)
echo "== another process holding 512 MiB: available ${before} -> ${after} MiB (delta $((before - after)))"
(( before - after >= 480 && before - after <= 600 )) || { echo "FAIL: available did not drop by about 512 MiB"; status=1; }

# Latency of the budget query, without and with the layer, with one GPU
# process (this one) and with eight more holding memory.
"$WORK/vk_probe" budget "$ITERS" >"$OUT/30_latency_no_layer.log" 2>&1
layered s31 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=2g "$WORK/vk_probe" budget "$ITERS" \
  >"$OUT/31_latency_layer.log" 2>&1
mkfifo "$WORK/many.in"
pids=()
for i in $(seq 8); do
  "$WORK/vk_probe" hold 64 <"$WORK/many.in" >"$OUT/32_holder_$i.log" 2>&1 &
  pids+=($!)
done
exec 8>"$WORK/many.in"
for i in $(seq 8); do
  for _ in $(seq 100); do grep -q "^READY" "$OUT/32_holder_$i.log" && break; sleep 0.1; done
done
layered s32 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=2g "$WORK/vk_probe" budget "$ITERS" \
  >"$OUT/32_latency_layer_9_processes.log" 2>&1
exec 8>&-
wait "${pids[@]}"
for c in 30_latency_no_layer 31_latency_layer 32_latency_layer_9_processes; do
  echo "== $c"
  grep "^RESULT budget_latency" "$OUT/$c.log"
done

# How often a real application asks: vulkaninfo, counted from the layer's
# DETAIL log (one line per device-local heap and budget query).
layered s40 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=2g LOGGER_LEVEL=5 vulkaninfo \
  >"$OUT/40_vulkaninfo.log" 2>&1 || true
echo "== vulkaninfo: $(grep -c "memory budget of host device" "$OUT/40_vulkaninfo.log") budget lines;" \
  "heaps as printed:"
grep -E "^\s+memoryHeaps\[|^\s+size +=|^\s+budget +=|^\s+usage +=" "$OUT/40_vulkaninfo.log" | sed -n 1,24p
layered s41 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=2g vulkaninfo --summary >"$OUT/41_vulkaninfo_summary.log" 2>&1 || true
if [[ -e /etc/vgpu-manager/config ]]; then echo "NOTE: /etc/vgpu-manager/config exists"; fi
echo "exit status $status"
exit "$status"
