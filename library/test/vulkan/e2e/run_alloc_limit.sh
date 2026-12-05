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
# V4 on a real driver: vkAllocateMemory under a 2 GiB limit (design 6.5,
# acceptance 1-6). Host compatibility mode: every process on the GPU counts,
# and processes that stand for one Pod share one session directory -- the same
# vgpu.config and the same device lock files -- as containers of a Pod share
# their vGPU's.
#
# NO_CUDA=1 runs the Vulkan-only items in a namespace without libcuda (a
# graphics,utility container): no CUDA tool is built and 2a/2b are skipped.
#
# Usage:  [NO_CUDA=1] run_alloc_limit.sh <path/to/libvgpu-control.so> <out-dir>
set -o errexit -o nounset -o pipefail
export USAGE="<libvgpu-control.so> <out-dir>"
# shellcheck source=common.sh
source "$(dirname "$0")/common.sh"
build_probe vk_probe
build_probe vk_import_probe
NO_CUDA="${NO_CUDA:-0}"
CUDA_HOME="${CUDA_HOME:-/usr/local/cuda}"
if [[ "$NO_CUDA" != 1 ]]; then
  gcc -std=gnu11 -O2 -I"$LIBDIR/include" -I"$CUDA_HOME/include" "$HERE/../probes/vk_cuda_probe.c" \
    -o "$WORK/vk_cuda_probe" -ldl
  gcc -std=gnu11 -O2 -I"$CUDA_HOME/include" "$LIBDIR/tools/mem_occupy_tool.c" -o "$WORK/mem_occupy_tool" \
    -L"$CUDA_HOME/lib64/stubs" -lcuda
fi
status=0
fail() { echo "FAIL: $*"; status=1; }
field() { sed -E "s/.* $2=(-?[0-9]+).*/\1/" <<<"$1"; } # line, name
MIB=$((1 << 20))
LIMIT=(MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=2g)
# A Pod: the layer for Vulkan, the preloaded library for CUDA, one session.
pod() { local s="$1"; shift; layered "$s" env "${LIMIT[@]}" "$@"; }
cuda_pod() { local s="$1"; shift; layered "$s" env "${LIMIT[@]}" LD_PRELOAD="$SO" "$@"; }
waitfor() { for _ in $(seq 200); do grep -q "$2" "$1" 2>/dev/null && return 0; sleep 0.1; done; return 1; }

echo "== 1. 256 MiB blocks until refused"
pod a1 "$WORK/vk_probe" fill 256 >"$OUT/10_fill.log" 2>&1
r=$(grep "^RESULT FILL" "$OUT/10_fill.log"); echo "$r"
blocks=$(field "$r" allocated_blocks)
(( blocks >= 6 && blocks <= 8 )) || fail "refused after $blocks blocks"
[[ $(field "$r" last_result) == -2 ]] || fail "not refused with VK_ERROR_OUT_OF_DEVICE_MEMORY"
peak=$(grep "^BURST" "$OUT/10_fill.log" | tail -1 | sed -E 's/.* gfx_delta=([0-9]+).*/\1/')
echo "   NVML growth of the process at the last block: $((peak / MIB)) MiB"

if [[ "$NO_CUDA" != 1 ]]; then
  echo "== 2a. CUDA holds 1 GiB first, then Vulkan"
  cuda_pod a2 sh -c "exec \"$WORK/mem_occupy_tool\" 0 1024 120" >"$OUT/20_cuda_holder.log" 2>&1 &
  holder=$!
  for _ in $(seq 100); do nvidia-smi --query-compute-apps=name --format=csv,noheader | grep -q mem_occupy_tool && break; sleep 0.2; done
  sleep 2
  nvidia-smi --query-compute-apps=name,used_memory --format=csv,noheader >"$OUT/20_apps_with_holder.log" || true
  pod a2 "$WORK/vk_probe" fill 256 >"$OUT/21_vk_after_cuda.log" 2>&1
  r=$(grep "^RESULT FILL" "$OUT/21_vk_after_cuda.log"); echo "$r"
  blocks=$(field "$r" allocated_blocks)
  (( blocks >= 2 && blocks <= 4 )) || fail "Vulkan after CUDA got $blocks blocks"
  pkill -x mem_occupy_tool || true
  wait "$holder" 2>/dev/null || true

  echo "== 2b. Vulkan holds 1 GiB first, then CUDA"
  mkfifo "$WORK/vk.in"
  pod a3 "$WORK/vk_probe" hold 1024 <"$WORK/vk.in" >"$OUT/23_vk_holder.log" 2>&1 &
  vkholder=$!
  exec 7>"$WORK/vk.in"
  waitfor "$OUT/23_vk_holder.log" "^READY" || fail "Vulkan holder not ready"
  cuda_pod a3 "$WORK/vk_cuda_probe" cu-orphan 256 8 keep >"$OUT/24_cuda_after_vk.log" 2>&1 || true
  grep "^RESULT CU-ORPHAN" "$OUT/24_cuda_after_vk.log" || fail "CUDA was never refused"
  round=$(field "$(grep "^RESULT CU-ORPHAN" "$OUT/24_cuda_after_vk.log")" refused_at_round)
  (( round >= 3 && round <= 5 )) || fail "CUDA after Vulkan refused at round $round"
  exec 7>&-
  wait "$vkholder" || true
else
  echo "== 2a/2b skipped: NO_CUDA=1, no libcuda to run CUDA with"
fi

echo "== 3. host memory types with the device memory full"
pod a4 "$WORK/vk_probe" hostfull 256 >"$OUT/30_hostfull.log" 2>&1 || fail "a host type was refused"
grep "^RESULT HOSTFULL" "$OUT/30_hostfull.log"

echo "== 4. Vulkan export + import in one process, 1 GiB limit, 600 MiB"
layered a5 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=1g "$WORK/vk_import_probe" same 600 \
  >"$OUT/40_import_same.log" 2>&1 || true
r=$(grep "^RESULT SAME" "$OUT/40_import_same.log" || true); echo "$r"
[[ $(field "$r" export_alloc) == 0 && $(field "$r" import) == 0 ]] || fail "export + import refused"

echo "== 5. eight threads at once, 64 MiB blocks"
pod a6 "$WORK/vk_probe" threads 64 8 >"$OUT/50_threads.log" 2>&1
r=$(grep "^RESULT THREADS" "$OUT/50_threads.log"); echo "$r"
# the process's own NVML usage: what it had before plus what the threads got
own=$(( $(field "$r" base_gfx) + $(field "$r" nvml_delta) ))
echo "   process usage $((own / MIB)) MiB"
(( own <= 2048 * MIB )) || fail "threads went past the limit"
(( own > 2048 * MIB - 64 * MIB - 32 * MIB )) || fail "threads stopped early"

echo "== 6. two processes at once, 128 MiB blocks"
# Both bring their device up first and start filling on the same signal, and
# keep what they got until both are done: they really compete.
mkfifo "$WORK/pa.in" "$WORK/pb.in"
pod a7 "$WORK/vk_probe" fillgate 128 <"$WORK/pa.in" >"$OUT/60_proc_a.log" 2>&1 &
pa=$!
pod a7 "$WORK/vk_probe" fillgate 128 <"$WORK/pb.in" >"$OUT/61_proc_b.log" 2>&1 &
pb=$!
exec 8>"$WORK/pa.in" 9>"$WORK/pb.in"
if ! waitfor "$OUT/60_proc_a.log" "^READY" || ! waitfor "$OUT/61_proc_b.log" "^READY"; then fail "not ready"; fi
printf g >&8
printf g >&9
if ! waitfor "$OUT/60_proc_a.log" "^RESULT FILL" || ! waitfor "$OUT/61_proc_b.log" "^RESULT FILL"; then fail "no result"; fi
held=$(nvidia-smi --query-compute-apps=used_memory --format=csv,noheader,nounits | paste -sd+ | bc)
ra=$(grep "^RESULT FILL" "$OUT/60_proc_a.log"); rb=$(grep "^RESULT FILL" "$OUT/61_proc_b.log")
exec 8>&- 9>&-
wait "$pa" "$pb"
echo "$ra"; echo "$rb"
sum=$(( $(field "$ra" allocated_bytes) + $(field "$rb" allocated_bytes) ))
base=$(( $(sed -E 's/.* base_gfx=([0-9]+).*/\1/' <<<"$(grep "^CONFIG" "$OUT/60_proc_a.log")") * 2 ))
echo "   together $((sum / MIB)) MiB allocated, $(( (sum + base) / MIB )) MiB with both processes' own use;" \
  "NVML compute list while both held: ${held} MiB"
(( sum + base <= 2048 * MIB )) || fail "two processes went past the limit"
(( sum + base > 2048 * MIB - 128 * MIB - 32 * MIB )) || fail "two processes stopped early"

if [[ -e /etc/vgpu-manager/config ]]; then echo "NOTE: /etc/vgpu-manager/config exists"; fi
echo "exit status $status"
exit "$status"
