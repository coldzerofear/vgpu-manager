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
# limitations under the License.
#
# B4 matrix for Vulkan SM limiting (docs/vulkan_sm_limit_design.md 8). Collects
# only; the numbers are worked out afterwards from the files it leaves.
#
# Usage: ./run_b4.sh <out-dir> <libvgpu-control.so> <main libvgpu-control.so> <blender> [groups]
#   groups: any of 1 2 3 4 5 6 (default 12345; 6 is the 3 x 30 min stability run)
#     1  Vulkan alone (probe; Blender at 50), hard and soft, 20/50/80
#     2  CUDA alone, same matrix, this library and main's
#     3  Blender + CUDA in one container, 50, hard and soft, and each alone
#     4  two containers on one card (session mode): Vulkan 20 + Vulkan 50,
#        Vulkan 30 + CUDA 50
#     5  two cards in one container, 20 and 60
#     6  30 min: Blender (looping) + vkcube in one container, hard 50
#
# Needs what run_b1.sh needs, two cards for group 5, xvfb-run and vkcube for 6.
set -o errexit -o nounset -o pipefail

OUT="$1"
SO="$(readlink -f "$2")"
SO_MAIN="$(readlink -f "$3")"
BLENDER="$4"
WHICH="${5:-12345}"
HERE="$(cd "$(dirname "$0")" && pwd)"
INC="$HERE/../../../include"
VKINC="$HERE/../../../third_party/vulkan-headers"
CUDA_HOME="${CUDA_HOME:-/usr/local/cuda}"
REPS="${REPS:-3}"
source "$HERE/driver_link.sh"
vgpu_use_lib "$SO" || exit 1
mkdir -p "$OUT"
W="$(mktemp -d)"
trap 'vgpu_restore_lib; rm -rf "$W"' EXIT
BIN="$W/bin"
mkdir -p "$BIN" "$W/xdg/vulkan/implicit_layer.d"

CFLAGS=(-O2 -Wall -Wextra -Werror -I"$HERE" -I"$INC" -I"$VKINC")
gcc "${CFLAGS[@]}" "$HERE/vk_sm_probe.c" -o "$BIN/vk_sm_probe" -ldl
gcc "${CFLAGS[@]}" "$HERE/nvml_util_sampler.c" -o "$BIN/nvml_util_sampler" -ldl
gcc "${CFLAGS[@]}" -shared -fPIC -fvisibility=hidden "$HERE/vk_count_layer.c" \
  -o "$BIN/libVkLayer_vgpu_count.so" -lpthread
"$CUDA_HOME/bin/nvcc" -O2 "$HERE/cuda_spin_load.cu" -o "$BIN/cuda_spin_load"
cat >"$BIN/VkLayer_vgpu_count.json" <<'JSON'
{"file_format_version": "1.1.2", "layer": {"name": "VK_LAYER_VGPU_count", "type": "GLOBAL",
 "library_path": "./libVkLayer_vgpu_count.so", "api_version": "1.3.0",
 "implementation_version": "1", "description": "B1 submit counter"}}
JSON
cat >"$W/xdg/vulkan/implicit_layer.d/vgpu.json" <<JSON
{"file_format_version": "1.2.0", "layer": {"name": "VK_LAYER_VGPU_MANAGER_vgpu", "type": "INSTANCE",
 "library_path": "$SO", "api_version": "1.4.370", "implementation_version": "1",
 "enable_environment": {"VGPU_VULKAN_ENABLE": "1"}, "disable_environment": {"VGPU_VULKAN_DISABLE": "1"},
 "description": "vgpu b4"}}
JSON
UUID0="$(nvidia-smi --query-gpu=uuid --format=csv,noheader -i 0)"
UUID1="$(nvidia-smi --query-gpu=uuid --format=csv,noheader -i 1 2>/dev/null || true)"
COUNT=(VK_LAYER_PATH="$BIN" VK_INSTANCE_LAYERS=VK_LAYER_VGPU_count)
{
  echo "date: $(date -u +%FT%TZ)"
  sha1sum "$SO" "$SO_MAIN" | awk '{print $1}'
  nvidia-smi --query-gpu=index,name,driver_version --format=csv,noheader
} >"$OUT/env.txt"

# ctr <session> <mode> [VAR=value ...]: CTR becomes the environment of one
# container (its own session directory, so its own sm_node); mode 0 host,
# 300 session.
ctr() {
  local s="$W/sess/$1" mode="$2"
  shift 2
  mkdir -p "$s/config"
  CTR=(env XDG_DATA_HOME="$W/xdg" VGPU_CONFIG_SESSION_PATH="$s" MANAGER_COMPATIBILITY_MODE="$mode"
    MANAGER_VISIBLE_DEVICES="$UUID0" CUDA_VISIBLE_DEVICES=0 VGPU_VULKAN_ENABLE=1 VGPU_VULKAN_MEMORY_LIMIT=1 VGPU_VULKAN_CORE_LIMIT=1
    VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu "$@")
}
fresh() { rm -rf "$W/sess"; mkdir -p "$W/sess"; }
limits() { # hard|soft|free L: LIM becomes the limit variables
  case "$1" in
    hard) LIM=(CUDA_CORE_LIMIT="$2") ;;
    soft) LIM=(CUDA_CORE_LIMIT="$(($2 / 2))" CUDA_CORE_SOFT_LIMIT="$2") ;;
    *) LIM=() ;;
  esac
}
sampler() { RUN_SECONDS="$1" "$BIN/nvml_util_sampler" "${3:-$UUID0}" >"$2" 2>&1 & }
blender_for() { # seconds frames-dir: render the default scene over and over
  local until=$((SECONDS + $1))
  while ((SECONDS < until)); do
    timeout $((until - SECONDS)) "$BLENDER" -b --factory-startup --gpu-backend vulkan \
      -E BLENDER_EEVEE_NEXT -s 1 -e 100000 -o "$2/#" -a || true
  done
}

if [[ "$WHICH" == *1* ]]; then
  for rep in $(seq 1 "$REPS"); do
    for mode in free hard soft; do
      for L in 20 50 80; do
        [[ $mode == free && $L != 50 ]] && continue
        tag="g1_${mode}_${L}_$rep"
        fresh
        sampler 27 "$OUT/$tag.nvml"; s=$!
        limits "$mode" "$L"; ctr c 0 ${LIM[@]+"${LIM[@]}"}; "${CTR[@]}" RUN_SECONDS=25 ITERS=200000 DEPTH=2 "$BIN/vk_sm_probe" \
          >"$OUT/$tag.probe" 2>&1 || true
        wait "$s" || true
      done
    done
    for mode in free hard; do
      tag="g1_blender_${mode}_50_$rep"
      fresh
      sampler 31 "$OUT/$tag.nvml"; s=$!
      limits "$mode" 50; ctr c 0 ${LIM[@]+"${LIM[@]}"}; "${CTR[@]}" "${COUNT[@]}" VK_COUNT_OUT="$OUT/$tag.count" \
        bash -c "$(declare -f blender_for); BLENDER='$BLENDER' blender_for 30 '$W/f'" >"$OUT/$tag.blender.log" 2>&1 || true
      wait "$s" || true
      rm -rf "$W/f"
    done
  done
fi

if [[ "$WHICH" == *2* ]]; then
  for rep in $(seq 1 "$REPS"); do
    for lib in b main; do
      L_SO="$SO"; [[ $lib == main ]] && L_SO="$SO_MAIN"
      vgpu_use_lib "$L_SO" || exit 1
      for mode in free hard soft; do
        for L in 20 50 80; do
          [[ $mode == free && $L != 50 ]] && continue
          [[ $mode == free && $lib == main ]] && continue
          tag="g2_${lib}_${mode}_${L}_$rep"
          fresh
          sampler 23 "$OUT/$tag.nvml"; s=$!
              limits "$mode" "$L"; ctr c 0 ${LIM[@]+"${LIM[@]}"}; "${CTR[@]}" LD_PRELOAD="$L_SO" "$BIN/cuda_spin_load" 21 \
            >"$OUT/$tag.cuda" 2>&1 || true
          wait "$s" || true
        done
      done
    done
  done
fi

if [[ "$WHICH" == *3* ]]; then
  vgpu_use_lib "$SO" || exit 1
  for rep in $(seq 1 "$REPS"); do
    for mode in hard soft; do
      fresh
      tag="g3_${mode}_$rep"
      limits "$mode" 50; ctr c 0 ${LIM[@]+"${LIM[@]}"}; "${CTR[@]}" "${COUNT[@]}" VK_COUNT_OUT="$OUT/$tag.count" \
        bash -c "$(declare -f blender_for); BLENDER='$BLENDER' blender_for 34 '$W/f'" >"$OUT/$tag.blender.log" 2>&1 &
      b=$!
      sleep 8
      sampler 23 "$OUT/$tag.nvml"; s=$!
      limits "$mode" 50; ctr c 0 ${LIM[@]+"${LIM[@]}"}; "${CTR[@]}" LD_PRELOAD="$SO" "$BIN/cuda_spin_load" 21 >"$OUT/$tag.cuda" 2>&1 || true
      wait "$s" || true
      wait "$b" || true
      rm -rf "$W/f"
    done
  done
fi

if [[ "$WHICH" == *4* ]]; then
  vgpu_use_lib "$SO" || exit 1
  for rep in $(seq 1 "$REPS"); do
    fresh
    tag="g4a_$rep"
    sampler 27 "$OUT/$tag.nvml"; s=$!
    ctr c1 300 CUDA_CORE_LIMIT=20; "${CTR[@]}" RUN_SECONDS=25 ITERS=200000 DEPTH=2 "$BIN/vk_sm_probe" >"$OUT/${tag}_c1.probe" 2>&1 &
    p1=$!; echo "$p1" >"$W/sess/c1/pids.config"
    ctr c2 300 CUDA_CORE_LIMIT=50; "${CTR[@]}" RUN_SECONDS=25 ITERS=200000 DEPTH=2 "$BIN/vk_sm_probe" >"$OUT/${tag}_c2.probe" 2>&1 &
    p2=$!; echo "$p2" >"$W/sess/c2/pids.config"
    echo "c1=$p1 c2=$p2" >"$OUT/$tag.pids"
    wait "$p1" "$p2" || true
    wait "$s" || true
    fresh
    tag="g4b_$rep"
    sampler 27 "$OUT/$tag.nvml"; s=$!
    ctr c1 300 CUDA_CORE_LIMIT=30; "${CTR[@]}" RUN_SECONDS=25 ITERS=200000 DEPTH=2 "$BIN/vk_sm_probe" >"$OUT/${tag}_c1.probe" 2>&1 &
    p1=$!; echo "$p1" >"$W/sess/c1/pids.config"
    ctr c2 300 CUDA_CORE_LIMIT=50; "${CTR[@]}" LD_PRELOAD="$SO" "$BIN/cuda_spin_load" 25 >"$OUT/${tag}_c2.cuda" 2>&1 &
    p2=$!; echo "$p2" >"$W/sess/c2/pids.config"
    echo "c1=$p1 c2=$p2" >"$OUT/$tag.pids"
    wait "$p1" "$p2" || true
    wait "$s" || true
  done
fi

if [[ "$WHICH" == *5* && -n "$UUID1" ]]; then
  vgpu_use_lib "$SO" || exit 1
  for rep in $(seq 1 "$REPS"); do
    fresh
    tag="g5_$rep"
    sampler 27 "$OUT/${tag}_gpu0.nvml" "$UUID0"; s0=$!
    sampler 27 "$OUT/${tag}_gpu1.nvml" "$UUID1"; s1=$!
    two=(MANAGER_VISIBLE_DEVICES="$UUID0,$UUID1" "CUDA_VISIBLE_DEVICES=0,1" CUDA_CORE_LIMIT_0=20 CUDA_CORE_LIMIT_1=60)
    ctr c 0; "${CTR[@]}" "${two[@]}" VK_PROBE_DEVICE=0 RUN_SECONDS=25 ITERS=200000 DEPTH=2 "$BIN/vk_sm_probe" >"$OUT/${tag}_d0.probe" 2>&1 &
    p0=$!
    ctr c 0; "${CTR[@]}" "${two[@]}" VK_PROBE_DEVICE=1 RUN_SECONDS=25 ITERS=200000 DEPTH=2 "$BIN/vk_sm_probe" >"$OUT/${tag}_d1.probe" 2>&1 &
    p1=$!
    wait "$p0" "$p1" || true
    wait "$s0" "$s1" || true
  done
fi

if [[ "$WHICH" == *6* ]]; then
  vgpu_use_lib "$SO" || exit 1
  for rep in $(seq 1 "$REPS"); do
    fresh
    tag="g6_$rep"
    sampler 1805 "$OUT/$tag.nvml"; s=$!
    ctr c 0 CUDA_CORE_LIMIT=50; "${CTR[@]}" "${COUNT[@]}" VK_COUNT_OUT="$OUT/${tag}_blender.count" \
      bash -c "$(declare -f blender_for); BLENDER='$BLENDER' blender_for 1800 '$W/f'" >"$OUT/${tag}_blender.log" 2>&1 &
    b=$!
    ctr c 0 CUDA_CORE_LIMIT=50; "${CTR[@]}" "${COUNT[@]}" VK_COUNT_OUT="$OUT/${tag}_vkcube.count" \
      timeout 1800 xvfb-run -a -s "-screen 0 1280x720x24" vkcube --c 2000000000 --present_mode 0 \
      >"$OUT/${tag}_vkcube.log" 2>&1 &
    c=$!
    rc_b=0; rc_c=0
    wait "$b" || rc_b=$?
    wait "$c" || rc_c=$?
    echo "blender_rc=$rc_b vkcube_rc=$rc_c" >"$OUT/$tag.rc"
    wait "$s" || true
    rm -rf "$W/f"
  done
fi
echo ALLDONE >"$OUT/done.txt"
