#!/usr/bin/env bash
# Copyright (c) 2026, vgpu-manager authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# Q-34: one process, CUDA kernel loop + Vulkan submits on the same card
# (docs/vulkan_sm_limit_design.md 9). Collects only.
#
# Usage: ./run_q34.sh <out-dir> <libvgpu-control.so> [limit-list] [main libvgpu-control.so]
#   limit-list: modes to run, any of hard soft (default "hard soft"), limit 50
# Per mode and Vulkan rate (GAP_US 500000 = ~2 submits/s, 20000 = ~40/s), plus
# CUDA alone and Vulkan alone as references. REPS (default 1), SECS (default 25).
set -o errexit -o nounset -o pipefail

OUT="$1"
SO="$(readlink -f "$2")"
MODES="${3:-hard soft}"
SO_MAIN="${4:-}"
HERE="$(cd "$(dirname "$0")" && pwd)"
INC="$HERE/../../../include"
VKINC="$HERE/../../../third_party/vulkan-headers"
REPS="${REPS:-1}"
SECS="${SECS:-25}"
source "$HERE/driver_link.sh"
mkdir -p "$OUT"
W="$(mktemp -d)"
trap 'vgpu_restore_lib; rm -rf "$W"' EXIT
BIN="$W/bin"
mkdir -p "$BIN" "$W/xdg/vulkan/implicit_layer.d"

CFLAGS=(-O2 -Wall -Wextra -Werror -I"$HERE" -I"$INC" -I"$VKINC")
CUDA_HOME="${CUDA_HOME:-/usr/local/cuda}"
gcc "${CFLAGS[@]}" -c "$HERE/vk_mixed_probe.c" -o "$BIN/vk_mixed_probe.o"
"$CUDA_HOME/bin/nvcc" -O2 -c "$HERE/mixed_cuda.cu" -o "$BIN/mixed_cuda.o"
"$CUDA_HOME/bin/nvcc" "$BIN/vk_mixed_probe.o" "$BIN/mixed_cuda.o" -o "$BIN/vk_mixed_probe" -ldl -lpthread
gcc "${CFLAGS[@]}" "$HERE/nvml_util_sampler.c" -o "$BIN/nvml_util_sampler" -ldl
cat >"$W/xdg/vulkan/implicit_layer.d/vgpu.json" <<JSON
{"file_format_version": "1.2.0", "layer": {"name": "VK_LAYER_VGPU_MANAGER_vgpu", "type": "INSTANCE",
 "library_path": "$SO", "api_version": "1.4.370", "implementation_version": "1",
 "enable_environment": {"VGPU_VULKAN_ENABLE": "1"}, "disable_environment": {"VGPU_VULKAN_DISABLE": "1"},
 "description": "vgpu q34"}}
JSON
UUID0="$(nvidia-smi --query-gpu=uuid --format=csv,noheader -i 0)"
{
  echo "date: $(date -u +%FT%TZ)"
  sha1sum "$SO" | awk '{print $1}'
  nvidia-smi --query-gpu=index,name,driver_version --format=csv,noheader -i 0
} >"$OUT/env.txt"

run() { # tag so mode cuda_ms gap_us [ITERS]
  local tag="$1" so="$2" mode="$3" cms="$4" gap="$5" lim=()
  case "$mode" in
    hard) lim=(CUDA_CORE_LIMIT=50) ;;
    soft) lim=(CUDA_CORE_LIMIT=25 CUDA_CORE_SOFT_LIMIT=50) ;;
  esac
  vgpu_use_lib "$so" || exit 1
  rm -rf "$W/sess"
  mkdir -p "$W/sess/config"
  RUN_SECONDS=$((SECS + 2)) "$BIN/nvml_util_sampler" "$UUID0" >"$OUT/$tag.nvml" 2>&1 &
  local s=$!
  env XDG_DATA_HOME="$W/xdg" VGPU_CONFIG_SESSION_PATH="$W/sess" MANAGER_COMPATIBILITY_MODE=0 \
    MANAGER_VISIBLE_DEVICES="$UUID0" CUDA_VISIBLE_DEVICES=0 VGPU_VULKAN_ENABLE=1 VGPU_VULKAN_MEMORY_LIMIT=1 VGPU_VULKAN_CORE_LIMIT=1 \
    VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu LD_PRELOAD="$so" ${lim[@]+"${lim[@]}"} \
    MIXED_CUDA_MS="$cms" GAP_US="$gap" DEPTH=1 ITERS=200000 RUN_SECONDS="$SECS" \
    "$BIN/vk_mixed_probe" >"$OUT/$tag.probe" 2>&1 || true
  wait "$s" || true
}

for rep in $(seq 1 "$REPS"); do
  for mode in free $MODES; do
    for gap in 500000 20000; do
      run "mixed_${mode}_gap${gap}_$rep" "$SO" "$mode" 5 "$gap"
    done
  done
  for mode in $MODES; do
    run "cudaonly_${mode}_$rep" "$SO" "$mode" 5 10000000   # a Vulkan submit every 10 s: CUDA alone
    run "vkonly_${mode}_gap20000_$rep" "$SO" "$mode" 0 20000
  done
  if [[ -n "$SO_MAIN" ]]; then
    SO_MAIN="$(readlink -f "$SO_MAIN")"
    for mode in $MODES; do
      run "main_cudaonly_${mode}_$rep" "$SO_MAIN" "$mode" 5 10000000
    done
  fi
done
echo "done" >"$OUT/rc.txt"
