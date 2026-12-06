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
# B4 group 6, frame times (docs/vulkan_sm_limit_design.md 8.6): Blender (looping
# render) and vkcube in one container, hard 50 and unlimited, DUR seconds each,
# REPS times. The count layer writes every present-to-present interval.
#
# Usage: ./run_g6b.sh <out-dir> <libvgpu-control.so> <blender>
#   DUR (default 300), REPS (default 3). Needs xvfb-run and vkcube.
set -o errexit -o nounset -o pipefail

OUT="$1"
SO="$(readlink -f "$2")"
BLENDER="$3"
HERE="$(cd "$(dirname "$0")" && pwd)"
INC="$HERE/../../../include"
VKINC="$HERE/../../../third_party/vulkan-headers"
DUR="${DUR:-300}"
REPS="${REPS:-3}"
source "$HERE/driver_link.sh"
vgpu_use_lib "$SO" || exit 1
mkdir -p "$OUT"
W="$(mktemp -d)"
trap 'vgpu_restore_lib; rm -rf "$W"' EXIT
BIN="$W/bin"
mkdir -p "$BIN" "$W/xdg/vulkan/implicit_layer.d"

CFLAGS=(-O2 -Wall -Wextra -Werror -I"$HERE" -I"$INC" -I"$VKINC")
gcc "${CFLAGS[@]}" "$HERE/nvml_util_sampler.c" -o "$BIN/nvml_util_sampler" -ldl
gcc "${CFLAGS[@]}" -shared -fPIC -fvisibility=hidden "$HERE/vk_count_layer.c" \
  -o "$BIN/libVkLayer_vgpu_count.so" -lpthread
cat >"$BIN/VkLayer_vgpu_count.json" <<'JSON'
{"file_format_version": "1.1.2", "layer": {"name": "VK_LAYER_VGPU_count", "type": "GLOBAL",
 "library_path": "./libVkLayer_vgpu_count.so", "api_version": "1.3.0",
 "implementation_version": "1", "description": "B1 submit counter"}}
JSON
cat >"$W/xdg/vulkan/implicit_layer.d/vgpu.json" <<JSON
{"file_format_version": "1.2.0", "layer": {"name": "VK_LAYER_VGPU_MANAGER_vgpu", "type": "INSTANCE",
 "library_path": "$SO", "api_version": "1.4.370", "implementation_version": "1",
 "enable_environment": {"VGPU_VULKAN_ENABLE": "1"}, "disable_environment": {"VGPU_VULKAN_DISABLE": "1"},
 "description": "vgpu g6b"}}
JSON
UUID0="$(nvidia-smi --query-gpu=uuid --format=csv,noheader -i 0)"
COUNT=(VK_LAYER_PATH="$BIN" VK_INSTANCE_LAYERS=VK_LAYER_VGPU_count)
{
  echo "date: $(date -u +%FT%TZ)"
  sha1sum "$SO" | awk '{print $1}'
  nvidia-smi --query-gpu=index,name,driver_version --format=csv,noheader -i 0
} >"$OUT/env.txt"

blender_for() { # seconds frames-dir: render the default scene over and over
  local until=$((SECONDS + $1))
  while ((SECONDS < until)); do
    timeout $((until - SECONDS)) "$BLENDER" -b --factory-startup --gpu-backend vulkan \
      -E BLENDER_EEVEE_NEXT -s 1 -e 100000 -o "$2/#" -a || true
  done
}

for rep in $(seq 1 "$REPS"); do
  for mode in free hard; do
    tag="g6b_${mode}_$rep"
    rm -rf "$W/sess" "$W/f"
    mkdir -p "$W/sess/config"
    LIM=(); [[ $mode == hard ]] && LIM=(CUDA_CORE_LIMIT=50)
    ENVC=(env XDG_DATA_HOME="$W/xdg" VGPU_CONFIG_SESSION_PATH="$W/sess" MANAGER_COMPATIBILITY_MODE=0
      MANAGER_VISIBLE_DEVICES="$UUID0" CUDA_VISIBLE_DEVICES=0 VGPU_VULKAN_ENABLE=1 VGPU_VULKAN_MEMORY_LIMIT=1 VGPU_VULKAN_CORE_LIMIT=1
      VK_LOADER_LAYERS_ENABLE=VK_LAYER_VGPU_MANAGER_vgpu ${LIM[@]+"${LIM[@]}"})
    RUN_SECONDS=$((DUR + 5)) "$BIN/nvml_util_sampler" "$UUID0" >"$OUT/$tag.nvml" 2>&1 &
    s=$!
    "${ENVC[@]}" "${COUNT[@]}" VK_COUNT_OUT="$OUT/${tag}_blender.count" \
      bash -c "$(declare -f blender_for); BLENDER='$BLENDER' blender_for $DUR '$W/f'" >"$OUT/${tag}_blender.log" 2>&1 &
    b=$!
    "${ENVC[@]}" "${COUNT[@]}" VK_COUNT_OUT="$OUT/${tag}_vkcube.count" \
      timeout "$DUR" xvfb-run -a -s "-screen 0 1280x720x24" vkcube --c 2000000000 --present_mode 0 \
      >"$OUT/${tag}_vkcube.log" 2>&1 &
    c=$!
    rc_b=0; rc_c=0
    wait "$b" || rc_b=$?
    wait "$c" || rc_c=$?
    echo "blender_rc=$rc_b vkcube_rc=$rc_c" >"$OUT/$tag.rc"
    wait "$s" || true
  done
done
echo ALLDONE >"$OUT/done.txt"
