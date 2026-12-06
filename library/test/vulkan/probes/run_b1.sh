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
# B1 measurements for Vulkan SM limiting (docs/vulkan_sm_limit_design.md §5):
# what one submit costs, how NVML sees a Vulkan process, and the unlimited
# baseline of the mixed Vulkan + CUDA case. Nothing here limits anything,
# except part Q of the baseline, which reproduces the pre-B behaviour.
#
# Usage: ./run_b1.sh <out-dir> <blender-binary> <libvgpu-control.so> [parts]
#   parts: any of N M S C B Q (default all)
#     N  NVML sampling period and latency for a Vulkan process
#     M  probe matrix: per-submit GPU time x pacing, NVML vs timestamps
#     S  per-submit cost switching mid-run
#     C  vkcube on Xvfb, submits counted by an explicit layer
#     B  Blender EEVEE (Vulkan backend), submits counted by the layer
#     Q  same-container Blender + CUDA, no limit and limit 50
#
# Needs: NVIDIA driver and Vulkan ICD, gcc, Vulkan headers, a CUDA toolkit
# (CUDA_HOME, default /usr/local/cuda), xvfb-run and vkcube for part C, an
# otherwise idle GPU 0 (the first NVIDIA Vulkan device must be NVML index 0).
set -o errexit -o nounset -o pipefail

OUT="$1"
BLENDER="$2"
SO="$3"
PARTS="${4:-NMSCBQ}"
HERE="$(cd "$(dirname "$0")" && pwd)"
INC="$HERE/../../../include"
CUDA_HOME="${CUDA_HOME:-/usr/local/cuda}"
REPS="${REPS:-3}"
source "$HERE/driver_link.sh"
vgpu_use_lib "$SO" || exit 1
mkdir -p "$OUT"
BIN="$(mktemp -d)"
trap 'vgpu_restore_lib; rm -rf "$BIN"' EXIT

CFLAGS=(-O2 -Wall -Wextra -Werror -I"$HERE" -I"$INC")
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
UUID="$(nvidia-smi --query-gpu=uuid --format=csv,noheader -i 0)"
COUNT=(env VK_LAYER_PATH="$BIN" VK_INSTANCE_LAYERS=VK_LAYER_VGPU_count)

{
  echo "date: $(date -u +%FT%TZ)"
  nvidia-smi --query-gpu=index,name,driver_version --format=csv,noheader
  "$BIN/vk_sm_probe" </dev/null 2>&1 | grep -E '^(ENV|SM) ' | sed 's/vk_uuid=[^ ]*//' || true
} >"$OUT/env.txt" 2>&1 || true

# sampler <seconds> <log>: background NVML sampler on GPU 0
sampler() { RUN_SECONDS="$1" "$BIN/nvml_util_sampler" "$UUID" >"$2" 2>&1 & }

# probe_run <name> <seconds> [VAR=value ...]: probe plus sampler
probe_run() {
  local name="$1" secs="$2"
  shift 2
  sampler "$((secs + 1))" "$OUT/$name.nvml"
  local s=$!
  env RUN_SECONDS="$secs" "$@" "$BIN/vk_sm_probe" >"$OUT/$name.probe" 2>&1 &
  local p=$!
  wait "$p"
  echo "pid=$p" >>"$OUT/$name.probe"
  wait "$s" || true
}

if [[ "$PARTS" == *N* ]]; then
  probe_run n_full 15 ITERS=200000 DEPTH=2
  probe_run n_half 15 ITERS=200000 DEPTH=1 GAP_US=3600
fi

if [[ "$PARTS" == *M* ]]; then
  for rep in $(seq 1 "$REPS"); do
    for it in 20000 200000 2000000; do
      # gap = roughly one submit's GPU time: about half busy
      gap=$((it * 18 / 1000))
      probe_run "m_${it}_full_$rep" 12 ITERS="$it" DEPTH=2
      probe_run "m_${it}_half_$rep" 12 ITERS="$it" DEPTH=1 GAP_US="$gap"
    done
  done
fi

if [[ "$PARTS" == *S* ]]; then
  for rep in $(seq 1 "$REPS"); do
    probe_run "s_up_$rep" 20 ITERS=20000 ITERS2=2000000 DEPTH=2
    probe_run "s_down_$rep" 20 ITERS=2000000 ITERS2=20000 DEPTH=2
  done
fi

if [[ "$PARTS" == *C* ]]; then
  for rep in $(seq 1 "$REPS"); do
    for mode in 0 2; do
      name="c_mode${mode}_$rep"
      sampler 16 "$OUT/$name.nvml"
      s=$!
      "${COUNT[@]}" VK_COUNT_OUT="$OUT/$name.count" timeout 15 \
        xvfb-run -a -s "-screen 0 1280x720x24" vkcube --c 1000000 --present_mode "$mode" \
        >"$OUT/$name.log" 2>&1 || true
      wait "$s" || true
    done
  done
fi

blender_render() {
  "$BLENDER" -b --factory-startup --gpu-backend vulkan -E BLENDER_EEVEE_NEXT -s 1 -e 400 \
    -o "$1/#" -a
}

if [[ "$PARTS" == *B* ]]; then
  for rep in $(seq 1 "$REPS"); do
    name="b_$rep"
    W="$(mktemp -d)"
    sampler 41 "$OUT/$name.nvml"
    s=$!
    "${COUNT[@]}" VK_COUNT_OUT="$OUT/$name.count" timeout 40 \
      bash -c "$(declare -f blender_render); BLENDER='$BLENDER' blender_render '$W'" \
      >"$OUT/$name.log" 2>&1 || true
    wait "$s" || true
    rm -rf "$W"
  done
fi

# Part Q: the pre-B behaviour of the mixed case, one session (host
# compatibility mode, every GPU process belongs to the container).
if [[ "$PARTS" == *Q* ]]; then
  W="$(mktemp -d)"
  mkdir -p "$W/sess/config" "$W/xdg/vulkan/implicit_layer.d"
  cat >"$W/xdg/vulkan/implicit_layer.d/vgpu.json" <<JSON
{"file_format_version": "1.2.0", "layer": {"name": "VK_LAYER_VGPU_MANAGER_vgpu", "type": "INSTANCE",
 "library_path": "$SO", "api_version": "1.4.370", "implementation_version": "1",
 "enable_environment": {"VGPU_VULKAN_ENABLE": "1"}, "disable_environment": {"VGPU_VULKAN_DISABLE": "1"},
 "description": "vgpu b1"}}
JSON
  for rep in $(seq 1 "$REPS"); do
    for limit in 0 50; do
      rm -rf "$W/sess" && mkdir -p "$W/sess/config"
      POD=(env XDG_DATA_HOME="$W/xdg" VGPU_CONFIG_SESSION_PATH="$W/sess" MANAGER_COMPATIBILITY_MODE=0
        MANAGER_VISIBLE_DEVICES="$UUID" CUDA_VISIBLE_DEVICES=0 LD_PRELOAD="$SO" CUDA_MEM_LIMIT=8g
        LOGGER_LEVEL=2 VGPU_VULKAN_ENABLE=1 VGPU_VULKAN_MEMORY_LIMIT=1 VGPU_VULKAN_CORE_LIMIT=1 VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu)
      [[ "$limit" == 0 ]] || POD+=(CUDA_CORE_LIMIT="$limit")
      tag="q_l${limit}_$rep"
      "${POD[@]}" "$BIN/cuda_spin_load" 20 >"$OUT/${tag}_cuda_alone.txt" 2>&1
      "${POD[@]}" "${COUNT[@]}" VK_COUNT_OUT="$OUT/${tag}_both.count" timeout 40 \
        bash -c "$(declare -f blender_render); BLENDER='$BLENDER' blender_render '$W/f'" \
        >"$OUT/${tag}_both_blender.log" 2>&1 &
      b=$!
      sleep 8
      sampler 21 "$OUT/${tag}_both.nvml"
      s=$!
      "${POD[@]}" "$BIN/cuda_spin_load" 20 >"$OUT/${tag}_both_cuda.txt" 2>&1
      wait "$s" || true
      kill "$b" 2>/dev/null || true
      wait "$b" || true
      rm -rf "$W/f"
    done
  done
  rm -rf "$W"
fi
echo ALLDONE >"$OUT/done.txt"
