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
# Oversold on the real driver (Q-27): 4g with CUDA_MEM_RATIO=2 (real 2 GiB)
# against a plain 2g. Vulkan is held to the total only, as CUDA's calls that
# cannot fall back to UVA are: past the physical slice within the total is
# admitted, the card's own limit is the driver's. Results are printed; the
# design doc (section 9.4) holds what they were.
#
# Usage:  run_oversold.sh <path/to/libvgpu-control.so> <out-dir> [blender-binary]
set -o nounset -o pipefail
export USAGE="<libvgpu-control.so> <out-dir> [blender-binary]"
BLENDER="${3:-}"
# shellcheck source=common.sh
source "$(dirname "$0")/common.sh"
build_probe vk_probe
CUDA_HOME=${CUDA_HOME:-/usr/local/cuda}
gcc -std=gnu11 -O2 -I"$CUDA_HOME/include" "$LIBDIR/tools/mem_occupy_tool.c" -o "$WORK/occupy" -L"$CUDA_HOME/lib64/stubs" -lcuda || exit 2
OVER=(MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=4g CUDA_MEM_RATIO=2)
PLAIN=(MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=2g)
fill_line() { grep "^RESULT FILL" "$OUT/$1.log" | hide; }
layer_refusals() { grep -c "vkAllocateMemory: host device .* out of memory" "$OUT/$1.log"; }

echo "== 1. 256 MiB blocks until refused"
layered f1 env "${OVER[@]}" LOGGER_LEVEL=4 "$WORK/vk_probe" fill 256 >"$OUT/10_fill_oversold.log" 2>&1
layered f2 env "${PLAIN[@]}" LOGGER_LEVEL=4 "$WORK/vk_probe" fill 256 >"$OUT/11_fill_2g.log" 2>&1
for c in 10_fill_oversold 11_fill_2g; do echo "$c: $(fill_line $c) layer_refusals=$(layer_refusals $c)"; done

echo "== 2. heap size and budget"
layered b1 env "${OVER[@]}" "$WORK/vk_probe" budget >"$OUT/20_budget_oversold.log" 2>&1
layered b2 env "${PLAIN[@]}" "$WORK/vk_probe" budget >"$OUT/21_budget_2g.log" 2>&1
for c in 20_budget_oversold 21_budget_2g; do echo "$c: $(grep '^BUDGET heap=0 ' $OUT/$c.log | sed -n 1p)"; done

echo "== 3. CUDA first: cuMemAlloc 3 GiB under 4g/RATIO=2 (1 GiB past the slice goes to UVA, vmem), then Vulkan"
mkdir -p "$WORK/sessions/mix/config"
MIX=(VGPU_CONFIG_SESSION_PATH="$WORK/sessions/mix" MANAGER_COMPATIBILITY_MODE=0 VMEMORY_NODE_ENABLED=1 "${OVER[@]}")
env "${MIX[@]}" CUDA_VISIBLE_DEVICES="$UUID" LD_PRELOAD="$SO" "$WORK/occupy" 0 3072 40 >"$OUT/30_cuda_holder.log" 2>&1 &
holder=$!
sleep 12
nvidia-smi --query-compute-apps=pid,used_memory --format=csv,noheader >"$OUT/30_nvml.txt"
env VK_ADD_LAYER_PATH="$WORK/layers" VK_INSTANCE_LAYERS="$LAYER" "${MIX[@]}" LOGGER_LEVEL=4 \
  "$WORK/vk_probe" fill 256 >"$OUT/31_vk_after_cuda_uva.log" 2>&1
echo "31: $(fill_line 31_vk_after_cuda_uva) layer_refusals=$(layer_refusals 31_vk_after_cuda_uva)"
grep -h "host device .* out of memory" "$OUT/31_vk_after_cuda_uva.log" | tail -1 | sed 's/^.*vkAllocateMemory/   vkAllocateMemory/'
echo "   holder NVML: $(cat $OUT/30_nvml.txt | tr '\n' ' ')"
kill $holder 2>/dev/null; wait $holder 2>/dev/null

echo "== 4. the card really full: a process without the layer holds most of it; oversold total far above"
mkfifo "$WORK/hold.in"
"$WORK/vk_probe" hold 9216 <"$WORK/hold.in" >"$OUT/40_holder.log" 2>&1 &
h=$!; exec 7>"$WORK/hold.in"
for _ in $(seq 100); do grep -q "^READY" "$OUT/40_holder.log" && break; sleep 0.1; done
layered p1 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=32g CUDA_MEM_RATIO=4 LOGGER_LEVEL=4 \
  "$WORK/vk_probe" fill 256 >"$OUT/41_fill_card_full.log" 2>&1
echo "41 rc=$?: $(fill_line 41_fill_card_full) layer_refusals=$(layer_refusals 41_fill_card_full)"
exec 7>&-; wait $h

if [[ -n "$BLENDER" ]]; then
  echo "== 5. Blender, Vulkan, default scene, 10 frames (the layer as deployed, as in run_v6_host.sh)"
  mkdir -p "$WORK/implicit" "$WORK/xdg/vulkan/implicit_layer.d"
  sed 's/"description"/"enable_environment": {"VGPU_VULKAN_ENABLE": "1"},\n    "disable_environment": {"VGPU_VULKAN_DISABLE": "1"},\n    "description"/' \
    "$WORK/layers/vgpu_manager_layer.json" >"$WORK/implicit/vgpu_manager_implicit_layer.json"
  cp "$WORK/implicit/vgpu_manager_implicit_layer.json" "$WORK/xdg/vulkan/implicit_layer.d/"
  bl() { # name, limit env...
    local n=$1; shift
    mkdir -p "$WORK/sessions/$n/config"
    env VK_ADD_IMPLICIT_LAYER_PATH="$WORK/implicit" XDG_DATA_HOME="$WORK/xdg" VGPU_CONFIG_SESSION_PATH="$WORK/sessions/$n" \
      MANAGER_COMPATIBILITY_MODE=0 MANAGER_VISIBLE_DEVICES="$UUID" LD_PRELOAD="$SO" LOGGER_LEVEL=4 \
      VGPU_VULKAN_ENABLE=1 VK_LOADER_LAYERS_ENABLE="$LAYER" "$@" \
      timeout 600 "$BLENDER" -b --factory-startup --gpu-backend vulkan -E BLENDER_EEVEE_NEXT -s 1 -e 10 \
      -o "$WORK/frames_$n/#" -a >"$OUT/$n.log" 2>&1
    local rc=$?
    echo "RESULT BLENDER case=$n exit=$rc frames=$(find "$WORK/frames_$n" -type f 2>/dev/null | wc -l) refusals=$(layer_refusals "$n") layer_instances=$(grep -c "vulkan layer: instance .* created" "$OUT/$n.log")"
  }
  for i in 1 2 3; do
    bl "50_blender_1g_$i" CUDA_MEM_LIMIT=1g
    bl "51_blender_2g_ratio2_$i" CUDA_MEM_LIMIT=2g CUDA_MEM_RATIO=2
  done
fi
