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
# V6, the parts that need no cluster (design §8 V6), on a host with a GPU:
#   1. the layer as the implicit layer it is deployed as (enable_environment),
#      switched off by VK_LOADER_LAYERS_DISABLE=~implicit~ and back on by
#      VK_LOADER_LAYERS_ENABLE -- what Blender does and what V5 injects
#   2. a real application: Blender rendering with its Vulkan backend, without
#      and with a limit -- peak NVML usage, refusals, whether it finished
# The CUDA regression is `make -C library test`, `test-gpu-sanitize` and
# `test-probes`, run separately (long).
#
# Usage:  run_v6_host.sh <path/to/libvgpu-control.so> <out-dir> [blender-binary]
set -o errexit -o nounset -o pipefail
export USAGE="<libvgpu-control.so> <out-dir> [blender-binary]"
# shellcheck source=common.sh
source "$(dirname "$0")/common.sh"
BLENDER="${3:-}"
build_probe vk_probe
status=0
fail() { echo "FAIL: $*"; status=1; }

# The deployed form: an implicit layer gated by enable_environment.
mkdir -p "$WORK/implicit"
sed 's/"description"/"enable_environment": {"VGPU_VULKAN_ENABLE": "1"},\n    "disable_environment": {"VGPU_VULKAN_DISABLE": "1"},\n    "description"/' \
  "$WORK/layers/vgpu_manager_layer.json" >"$WORK/implicit/vgpu_manager_implicit_layer.json"
# Also where a loader without VK_ADD_IMPLICIT_LAYER_PATH looks: the one on the
# test host (1.3.275) ignores that variable, and the layer silently stayed out.
mkdir -p "$WORK/xdg/vulkan/implicit_layer.d"
cp "$WORK/implicit/vgpu_manager_implicit_layer.json" "$WORK/xdg/vulkan/implicit_layer.d/"
implicit() { # session, extra env..., command: as on a node, the library preloaded too
  local session="$WORK/sessions/$1"
  shift
  mkdir -p "$session/config"
  env VK_ADD_IMPLICIT_LAYER_PATH="$WORK/implicit" XDG_DATA_HOME="$WORK/xdg" VGPU_CONFIG_SESSION_PATH="$session" \
    MANAGER_COMPATIBILITY_MODE=0 MANAGER_VISIBLE_DEVICES="$UUID" LD_PRELOAD="$SO" LOGGER_LEVEL=4 "$@"
}
loaded() { grep -q "vulkan layer: instance .* created" "$OUT/$1.log"; }

echo "== 1. implicit layer switches"
implicit i0 "$WORK/vk_probe" icd >"$OUT/10_not_enabled.log" 2>&1 || true
implicit i1 env VGPU_VULKAN_ENABLE=1 "$WORK/vk_probe" icd >"$OUT/11_enabled.log" 2>&1 || true
implicit i2 env VGPU_VULKAN_ENABLE=1 VK_LOADER_LAYERS_DISABLE='~implicit~' "$WORK/vk_probe" icd \
  >"$OUT/12_disabled_by_app.log" 2>&1 || true
implicit i3 env VGPU_VULKAN_ENABLE=1 VK_LOADER_LAYERS_DISABLE='~implicit~' VK_LOADER_LAYERS_ENABLE="$LAYER" \
  "$WORK/vk_probe" icd >"$OUT/13_enabled_back.log" 2>&1 || true
implicit i4 env VGPU_VULKAN_ENABLE=1 VGPU_VULKAN_DISABLE=1 "$WORK/vk_probe" icd >"$OUT/14_disable_env.log" 2>&1 || true
for c in 10_not_enabled 11_enabled 12_disabled_by_app 13_enabled_back 14_disable_env; do
  if loaded "$c"; then echo "$c: layer loaded"; else echo "$c: layer not loaded"; fi
done
! loaded 10_not_enabled || fail "loaded without VGPU_VULKAN_ENABLE"
loaded 11_enabled || fail "not loaded with VGPU_VULKAN_ENABLE=1"
! loaded 12_disabled_by_app || fail "VK_LOADER_LAYERS_DISABLE did not take it out (control)"
loaded 13_enabled_back || fail "VK_LOADER_LAYERS_ENABLE did not bring it back"
! loaded 14_disable_env || fail "loaded with VGPU_VULKAN_DISABLE=1"

if [[ -n "$BLENDER" ]]; then
  echo "== 2. Blender, Vulkan backend, the default scene, 10 frames"
  # peak = the highest per-process NVML usage of blender while it runs
  render() { # log, limit (empty: none), "noenable" to leave out VK_LOADER_LAYERS_ENABLE
    local log="$1" limit="$2" peak=0 pid enable=(VK_LOADER_LAYERS_ENABLE="$LAYER")
    # V5 injects VK_LOADER_LAYERS_ENABLE because Blender sets
    # VK_LOADER_LAYERS_DISABLE itself and would turn the implicit layer off
    [[ "${3:-}" == noenable ]] && enable=()
    if [[ -n "$limit" ]]; then
      implicit "b$log" env VGPU_VULKAN_ENABLE=1 "${enable[@]}" CUDA_MEM_LIMIT="$limit" "$BLENDER" -b --factory-startup \
        --gpu-backend vulkan -E BLENDER_EEVEE_NEXT -s 1 -e 10 -o "$WORK/frames_$log/#" -a >"$OUT/$log.log" 2>&1 &
    else
      "$BLENDER" -b --factory-startup --gpu-backend vulkan -E BLENDER_EEVEE_NEXT -s 1 -e 10 \
        -o "$WORK/frames_$log/#" -a >"$OUT/$log.log" 2>&1 &
    fi
    pid=$!
    while kill -0 "$pid" 2>/dev/null; do
      local now
      now=$(nvidia-smi --query-compute-apps=used_memory --format=csv,noheader,nounits | sort -n | tail -1)
      [[ -n "$now" ]] && (( now > peak )) && peak=$now
      sleep 0.2
    done
    local rc=0
    wait "$pid" || rc=$?
    local frames refusals
    frames=$(find "$WORK/frames_$log" -type f 2>/dev/null | wc -l)
    refusals=$(grep -c "vkAllocateMemory: host device .* out of memory" "$OUT/$log.log" || true)
    # whether the layer was in the process at all: no instance, no limit
    layers=$(grep -c "vulkan layer: instance .* created" "$OUT/$log.log" || true)
    echo "RESULT BLENDER case=$log limit=${limit:-none} exit=$rc frames=$frames peak_mib=$peak refusals=$refusals layer_instances=$layers" |
      tee -a "$OUT/20_blender.txt"
  }
  render 20_unlimited ""
  render 21_limit_2g 2g
  render 22_limit_512m 512m
  render 24_limit_512m_not_enabled_back 512m noenable

  echo "== 3. how often Blender asks for the memory budget (Q-1), 2 GiB limit"
  # Every budget query writes one DETAIL line per device-local heap; heap 0 is
  # one of them on every NVIDIA card, so its lines count the queries.
  start=$(date +%s.%N)
  implicit bq env VGPU_VULKAN_ENABLE=1 VK_LOADER_LAYERS_ENABLE="$LAYER" CUDA_MEM_LIMIT=2g LOGGER_LEVEL=5 "$BLENDER" -b --factory-startup \
    --gpu-backend vulkan -E BLENDER_EEVEE_NEXT -s 1 -e 10 -o "$WORK/frames_bq/#" -a >"$OUT/23_budget_queries.log" 2>&1 || true
  end=$(date +%s.%N)
  queries=$(grep -c "memory budget of host device .* heap 0:" "$OUT/23_budget_queries.log" || true)
  frames=$(find "$WORK/frames_bq" -type f 2>/dev/null | wc -l)
  echo "RESULT BUDGET_QUERIES queries=$queries frames=$frames seconds=$(awk -v a="$start" -v b="$end" 'BEGIN { printf "%.1f", b - a }')" |
    tee -a "$OUT/20_blender.txt"
else
  echo "== 2. skipped: no Blender binary given"
fi

if [[ -e /etc/vgpu-manager/config ]]; then echo "NOTE: /etc/vgpu-manager/config exists"; fi
echo "exit status $status"
exit "$status"
