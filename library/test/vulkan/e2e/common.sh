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
# Shared by the real-driver scripts here: arguments, a throwaway work
# directory, a layer manifest in it (nothing under /etc or /usr is touched),
# the probes, and a way to run a command through the layer with a session of
# its own so that no configuration lands in /etc/vgpu-manager.
#
# Source it after `set -o errexit -o nounset -o pipefail`, with the script's
# usage string in USAGE. Sets SO, OUT, HERE, LIBDIR, LAYER, WORK, UUID.

SO="$(readlink -f "${1:?usage: $0 $USAGE}")"
OUT="${2:?usage: $0 $USAGE}"
HERE="$(cd "$(dirname "$0")" && pwd)"
LIBDIR="$(cd "$HERE/../../.." && pwd)"
# The library dlopens its own file at /etc/vgpu-manager/driver/ for its hooks: make that the build under test.
source "$HERE/../probes/driver_link.sh"
vgpu_use_lib "$SO" || exit 1
LAYER=VK_LAYER_VGPU_MANAGER_vgpu
# What the gates inject for the layer (vgpu.config's vulkan_memory_limit and
# vulkan_core_limit, here through their environment fallback): without them the
# layer only forwards, and a case that expects a limit would pass by not testing it.
export VGPU_VULKAN_MEMORY_LIMIT=1 VGPU_VULKAN_CORE_LIMIT=1
mkdir -p "$OUT"
WORK="$(mktemp -d)"
trap 'vgpu_restore_lib; rm -rf "$WORK"' EXIT
mkdir -p "$WORK/layers"
cat >"$WORK/layers/vgpu_manager_layer.json" <<JSON
{
  "file_format_version": "1.2.0",
  "layer": {
    "name": "$LAYER",
    "type": "INSTANCE",
    "library_path": "$SO",
    "api_version": "1.4.370",
    "implementation_version": "1",
    "description": "vgpu-manager Vulkan layer: per-pod GPU memory limit"
  }
}
JSON
UUID="$(nvidia-smi --query-gpu=uuid --format=csv,noheader -i 0)"
# The scripts configure this one GPU. In a container the runtime hides the
# others; on a host with more than one GPU, CUDA would enumerate them too, and
# the library stops on a CUDA device its configuration does not list.
export CUDA_VISIBLE_DEVICES="$UUID"

# build_probe <name>: ../probes/<name>.c into $WORK/<name>
build_probe() {
  gcc -std=gnu11 -O2 -I"$LIBDIR/include" "$HERE/../probes/$1.c" -o "$WORK/$1" -ldl
}

# layered <session> <command...>: the command with the layer enabled and a
# session directory of its own under $WORK. Extra variables (the slot list,
# limits) come from the caller's environment or an `env` in the command.
layered() {
  local session="$WORK/sessions/$1"
  shift
  mkdir -p "$session/config"
  env VK_ADD_LAYER_PATH="$WORK/layers" VK_INSTANCE_LAYERS="$LAYER" \
    VGPU_CONFIG_SESSION_PATH="$session" MANAGER_COMPATIBILITY_MODE=0 "$@"
}

# hide <file>: the GPU UUID replaced, for logs that end up in documents
hide() { sed "s/$UUID/<gpu>/g" "$@"; }
