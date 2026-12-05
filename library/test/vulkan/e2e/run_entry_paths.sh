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
# Does any way of getting vkAllocateMemory get past the limit? A 2 GiB limit,
# 256 MiB blocks, at most 16: every path through the loader must be refused
# at the same block as vkGetDeviceProcAddr. The known ways around the layer --
# the ICD opened without the loader, the switches that take the layer out, a
# rewritten manifest search path -- are measured and reported: the limit
# guards against applications overrunning by accident, not against a tenant
# who sets out to (design L-5, Q-21). Also the memory the driver allocates
# without vkAllocateMemory.
#
# Usage:  run_entry_paths.sh <path/to/libvgpu-control.so> <out-dir>
set -o errexit -o nounset -o pipefail
export USAGE="<libvgpu-control.so> <out-dir>"
# shellcheck source=common.sh
source "$(dirname "$0")/common.sh"
build_probe vk_entry_probe
status=0
fail() { echo "FAIL: $*"; status=1; }

LIMIT=(MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=2g)
mkdir -p "$WORK/implicit"
sed 's/"description"/"enable_environment": {"VGPU_VULKAN_ENABLE": "1"},\n    "disable_environment": {"VGPU_VULKAN_DISABLE": "1"},\n    "description"/' \
  "$WORK/layers/vgpu_manager_layer.json" >"$WORK/implicit/vgpu_manager_implicit_layer.json"
# shellcheck disable=SC2317  # reached through run()
implicit() { # session, command...: as on a node -- the implicit layer, and the library preloaded
  local session="$WORK/sessions/$1"
  shift
  mkdir -p "$session/config"
  env VK_ADD_IMPLICIT_LAYER_PATH="$WORK/implicit" XDG_DATA_HOME="$WORK/xdg" VGPU_CONFIG_SESSION_PATH="$session" \
    MANAGER_COMPATIBILITY_MODE=0 LD_PRELOAD="$SO" "${LIMIT[@]}" "$@"
}
# the implicit manifest also where loaders without VK_ADD_IMPLICIT_LAYER_PATH look
mkdir -p "$WORK/xdg/vulkan/implicit_layer.d"
cp "$WORK/implicit/vgpu_manager_implicit_layer.json" "$WORK/xdg/vulkan/implicit_layer.d/"

blocks() { sed -n 's/^RESULT ENTRY .* blocks=\([0-9]*\) .*/\1/p' "$OUT/$1.log"; }
run() { # name, runner..., probe args
  local name="$1"
  shift
  "$@" >"$OUT/$name.log" 2>&1 || true
  grep -E "^(PATH|RESULT|ICD)" "$OUT/$name.log" | sed -e "s/$UUID/<gpu>/g" -e "s/^/$name: /"
}

echo "== 1. without the layer (control): the cap of 16 blocks, nothing refuses"
run 10_no_layer env "${LIMIT[@]}" "$WORK/vk_entry_probe" fill gdpa 256 16
[[ "$(blocks 10_no_layer)" == 16 ]] || fail "control refused without the layer"

echo "== 2. every path through the loader, layer on"
for path in gdpa gipa gipa_gdpa export rtld_default; do
  extra=()
  [[ $path == rtld_default ]] && extra=(PROBE_VK_GLOBAL=1)
  run "2x_$path" layered "e$path" env "${LIMIT[@]}" "${extra[@]}" "$WORK/vk_entry_probe" fill "$path" 256 16
done
ref="$(blocks 2x_gdpa)"
[[ -n "$ref" && "$ref" -lt 16 ]] || fail "the reference path was not refused"
for path in gipa gipa_gdpa export rtld_default; do
  [[ "$(blocks "2x_$path")" == "$ref" ]] || fail "$path: $(blocks "2x_$path") blocks, the reference $ref"
done

echo "== 3. the NVIDIA ICD opened directly (no loader to load the layer), library preloaded as on a node"
# Not covered (L-5): the fix stays on its own branch, fix/vulkan-direct-icd (Q-21).
run 30_icd_direct implicit d0 env VGPU_VULKAN_ENABLE=1 "$WORK/vk_entry_probe" fill icd 256 16
run 31_icd_not_enabled implicit d1 "$WORK/vk_entry_probe" fill icd 256 16
[[ "$(blocks 30_icd_direct)" == 16 ]] || fail "driver opened directly: $(blocks 30_icd_direct) blocks, expected the uncovered 16"

echo "== 4. the layer installed as on a node (implicit), and the switches that take it out"
run 40_implicit implicit i0 env VGPU_VULKAN_ENABLE=1 "$WORK/vk_entry_probe" fill gdpa 256 16
run 41_implicit_gipa implicit i1 env VGPU_VULKAN_ENABLE=1 "$WORK/vk_entry_probe" fill gipa 256 16
run 42_loader_disable implicit i2 env VGPU_VULKAN_ENABLE=1 VK_LOADER_LAYERS_DISABLE='~implicit~' \
  "$WORK/vk_entry_probe" fill gdpa 256 16
run 43_disable_env implicit i3 env VGPU_VULKAN_ENABLE=1 VGPU_VULKAN_DISABLE=1 "$WORK/vk_entry_probe" fill gdpa 256 16
run 44_not_enabled implicit i4 "$WORK/vk_entry_probe" fill gdpa 256 16
# as the plugin injects it: the layer forced on by name. Does a container's
# VGPU_VULKAN_ENABLE=0 still take it out (the classic path lets the pod
# override the injected 1)? VGPU_VULKAN_DISABLE=1 is read by the layer itself.
run 45_injected_enable_zero implicit i5 env VK_LOADER_LAYERS_ENABLE="$LAYER" VGPU_VULKAN_ENABLE=0 \
  "$WORK/vk_entry_probe" fill gdpa 256 16
run 46_injected_disable implicit i6 env VK_LOADER_LAYERS_ENABLE="$LAYER" VGPU_VULKAN_ENABLE=1 VGPU_VULKAN_DISABLE=1 \
  "$WORK/vk_entry_probe" fill gdpa 256 16
for c in 42_loader_disable 43_disable_env 44_not_enabled 45_injected_enable_zero 46_injected_disable; do
  echo "$c: $(blocks "$c") blocks"
done
[[ "$(blocks 46_injected_disable)" == 16 ]] || fail "VGPU_VULKAN_DISABLE=1 under an injected enable: $(blocks 46_injected_disable) blocks"
# the loader no longer consults enable_environment once the layer is forced on
# by name: VGPU_VULKAN_ENABLE=0 does not take it out (the user guide says so)
[[ "$(blocks 45_injected_enable_zero)" == "$ref" ]] ||
  fail "VGPU_VULKAN_ENABLE=0 under an injected enable: $(blocks 45_injected_enable_zero) blocks, the reference $ref"
[[ "$(blocks 40_implicit)" == "$ref" ]] || fail "implicit layer: $(blocks 40_implicit) blocks, the reference $ref"
[[ "$(blocks 41_implicit_gipa)" == "$ref" ]] || fail "implicit layer, gipa: $(blocks 41_implicit_gipa) blocks"

echo "== 6. the implicit manifest search path rewritten to an empty directory"
mkdir -p "$WORK/no_layers"
run 60_implicit_path_empty implicit p0 env VGPU_VULKAN_ENABLE=1 VK_IMPLICIT_LAYER_PATH="$WORK/no_layers" \
  "$WORK/vk_entry_probe" fill gdpa 256 16
run 61_implicit_path_empty_enable implicit p1 env VGPU_VULKAN_ENABLE=1 VK_IMPLICIT_LAYER_PATH="$WORK/no_layers" \
  VK_LOADER_LAYERS_ENABLE="$LAYER" "$WORK/vk_entry_probe" fill gdpa 256 16
# the same directory holding our manifest: the variable itself is honoured
mkdir -p "$WORK/only_ours"
cp "$WORK/implicit/vgpu_manager_implicit_layer.json" "$WORK/only_ours/"
run 62_implicit_path_ours implicit p2 env VGPU_VULKAN_ENABLE=1 VK_IMPLICIT_LAYER_PATH="$WORK/only_ours" \
  "$WORK/vk_entry_probe" fill gdpa 256 16
for c in 60_implicit_path_empty 61_implicit_path_empty_enable 62_implicit_path_ours; do
  echo "$c: $(blocks "$c") blocks"
done
[[ "$(blocks 62_implicit_path_ours)" == "$ref" ]] || fail "VK_IMPLICIT_LAYER_PATH with our manifest: $(blocks 62_implicit_path_ours) blocks"

echo "== 5. memory the driver allocates without vkAllocateMemory (layer on, 2 GiB limit)"
for kind in query descriptor cmdbuf; do
  run "50_$kind" layered "m$kind" env "${LIMIT[@]}" "$WORK/vk_entry_probe" implicit "$kind" 32
done

if [[ -e /etc/vgpu-manager/config ]]; then echo "NOTE: /etc/vgpu-manager/config exists"; fi
echo "exit status $status"
exit "$status"
