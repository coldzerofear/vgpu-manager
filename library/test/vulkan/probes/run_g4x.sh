#!/usr/bin/env bash
#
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
#
# B4 group 4, low limits next to a neighbour (docs/vulkan_sm_limit_design.md 8.4):
# two containers on one card (session mode, each its own sm_node and pid list),
# Vulkan 20 + CUDA 50 and Vulkan 30 + CUDA 50, and each of the three alone with
# the same limit. Per run: the container readings (NVML), the Vulkan probe's
# submits/s and the CUDA load's kernels/s.
#
# Usage: ./run_g4x.sh <out-dir> <libvgpu-control.so>      REPS (default 3), SECS (default 25)
set -o errexit -o nounset -o pipefail

OUT="$1"
SO="$(readlink -f "$2")"
HERE="$(cd "$(dirname "$0")" && pwd)"
INC="$HERE/../../../include"
VKINC="$HERE/../../../third_party/vulkan-headers"
CUDA_HOME="${CUDA_HOME:-/usr/local/cuda}"
REPS="${REPS:-3}"
SECS="${SECS:-25}"
source "$HERE/driver_link.sh"
mkdir -p "$OUT"
W="$(mktemp -d)"
trap 'vgpu_restore_lib; rm -rf "$W"' EXIT
vgpu_use_lib "$SO" || exit 1
BIN="$W/bin"
mkdir -p "$BIN" "$W/xdg/vulkan/implicit_layer.d"
CFLAGS=(-O2 -Wall -Wextra -Werror -I"$HERE" -I"$INC" -I"$VKINC")
gcc "${CFLAGS[@]}" "$HERE/vk_sm_probe.c" -o "$BIN/vk_sm_probe" -ldl
gcc "${CFLAGS[@]}" "$HERE/nvml_util_sampler.c" -o "$BIN/nvml_util_sampler" -ldl
"$CUDA_HOME/bin/nvcc" -O2 "$HERE/cuda_spin_load.cu" -o "$BIN/cuda_spin_load"
cat >"$W/xdg/vulkan/implicit_layer.d/vgpu.json" <<JSON
{"file_format_version": "1.2.0", "layer": {"name": "VK_LAYER_VGPU_MANAGER_vgpu", "type": "INSTANCE",
 "library_path": "$SO", "api_version": "1.4.370", "implementation_version": "1",
 "enable_environment": {"VGPU_VULKAN_ENABLE": "1"}, "disable_environment": {"VGPU_VULKAN_DISABLE": "1"},
 "description": "vgpu g4x"}}
JSON
UUID0="$(nvidia-smi --query-gpu=uuid --format=csv,noheader -i 0)"
{
  echo "date: $(date -u +%FT%TZ)"
  sha1sum "$SO" | awk '{print $1}'
  nvidia-smi --query-gpu=index,name,driver_version --format=csv,noheader -i 0
} >"$OUT/env.txt"

ctr() { # <session> <limit>: CTR becomes the environment of one container
  local s="$W/sess/$1"
  mkdir -p "$s/config"
  CTR=(env XDG_DATA_HOME="$W/xdg" VGPU_CONFIG_SESSION_PATH="$s" MANAGER_COMPATIBILITY_MODE=300
    MANAGER_VISIBLE_DEVICES="$UUID0" CUDA_VISIBLE_DEVICES=0 VGPU_VULKAN_ENABLE=1 VGPU_VULKAN_MEMORY_LIMIT=1 VGPU_VULKAN_CORE_LIMIT=1
    VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu CUDA_CORE_LIMIT="$2")
}
vk() { # tag session limit: a Vulkan container
  ctr "$2" "$3"
  "${CTR[@]}" RUN_SECONDS="$SECS" ITERS=200000 DEPTH=2 "$BIN/vk_sm_probe" >"$OUT/$1_$2.probe" 2>&1 &
  echo $! >"$W/sess/$2/pids.config"
  PIDS+=($!)
  echo "$2=$!" >>"$OUT/$1.pids"
}
cu() { # tag session limit: a CUDA container
  ctr "$2" "$3"
  "${CTR[@]}" LD_PRELOAD="$SO" "$BIN/cuda_spin_load" "$SECS" >"$OUT/$1_$2.cuda" 2>&1 &
  echo $! >"$W/sess/$2/pids.config"
  PIDS+=($!)
  echo "$2=$!" >>"$OUT/$1.pids"
}
run() { # tag, then the containers as function calls given in CASE
  rm -rf "$W/sess"
  mkdir -p "$W/sess"
  PIDS=()
  RUN_SECONDS=$((SECS + 2)) "$BIN/nvml_util_sampler" "$UUID0" >"$OUT/$1.nvml" 2>&1 &
  local s=$!
  eval "$2"
  wait "${PIDS[@]}" || true
  wait "$s" || true
}
for rep in $(seq 1 "$REPS"); do
  run "g4x_v20alone_$rep" 'vk g4x_v20alone_'$rep' c1 20'
  run "g4x_v30alone_$rep" 'vk g4x_v30alone_'$rep' c1 30'
  run "g4x_c50alone_$rep" 'cu g4x_c50alone_'$rep' c2 50'
  run "g4x_v20c50_$rep" 'vk g4x_v20c50_'$rep' c1 20; cu g4x_v20c50_'$rep' c2 50'
  run "g4x_v30c50_$rep" 'vk g4x_v30c50_'$rep' c1 30; cu g4x_v30c50_'$rep' c2 50'
done
echo "done" >"$OUT/rc.txt"
