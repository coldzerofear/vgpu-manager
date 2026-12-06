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
# Physical device -> vGPU slot mapping of the layer on a real driver, and the
# G0-8 check made from inside the layer. One NVIDIA GPU is enough: the slot
# list is varied with placeholder UUIDs around the real one. Every case runs
# with a throwaway session, so nothing is written to /etc/vgpu-manager.
#
# Usage:  run_physdev_map.sh <path/to/libvgpu-control.so> <out-dir>
set -o errexit -o nounset -o pipefail
export USAGE="<libvgpu-control.so> <out-dir>"
# shellcheck source=common.sh
source "$(dirname "$0")/common.sh"
build_probe vk_probe

FAKE=GPU-00000000-0000-0000-0000-000000000000
ELSE=GPU-11111111-2222-3333-4444-555555555555
# $1 = log name, $2 = MANAGER_VISIBLE_DEVICES, rest = extra env and command;
# every case has a session of its own
mapped() {
  local log="$1" devices="$2"
  shift 2
  layered "$log" env LOGGER_LEVEL=4 MANAGER_VISIBLE_DEVICES="$devices" "$@" >"$OUT/$log.log" 2>&1 ||
    { echo "FAIL: $log"; tail -20 "$OUT/$log.log"; exit 1; }
}
mapping() { grep -hE "vulkan physical device|vulkan: no UUID|also enabling" "$OUT/$1.log" | sed -E 's/^\[vGPU [A-Z]+\([^)]*\)\]: //' | sort | uniq -c; }

status=0
expect() { # log, pattern
  if ! grep -qE "$2" "$OUT/$1.log"; then
    echo "FAIL: $1 lacks: $2"
    status=1
  fi
}

check() { # name, devices, expected pattern
  mapped "$1" "$2" "$WORK/vk_probe" icd
  echo "== $1 devices=$(sed "s/$UUID/<gpu>/g; s/$FAKE/<fake>/g; s/$ELSE/<other>/g" <<<"$2")"
  mapping "$1" | sed "s/$UUID/<gpu>/g"
  expect "$1" "$3"
}
check 10_slot0 "$UUID" "$UUID => host device 0"
check 11_slot2_after_placeholders "$FAKE,$FAKE,$UUID" "$UUID => host device 2"
check 12_second_of_two "$ELSE,$UUID" "$UUID => host device 1"
check 13_first_of_two "$UUID,$ELSE" "$UUID => host device 0"
check 14_not_in_config "$ELSE" "$UUID is not this container's"

mapped 15_cuda_visible_devices_empty "$UUID" env CUDA_VISIBLE_DEVICES= "$WORK/vk_probe" icd
echo "== 15 CUDA_VISIBLE_DEVICES=\"\" (CUDA's own filter, not the container's quota)"
mapping 15_cuda_visible_devices_empty | sed "s/$UUID/<gpu>/g"
expect 15_cuda_visible_devices_empty "$UUID => host device 0"

# G0-8 from inside the layer: every instance flavour must end up identified.
# The probe opens libvulkan RTLD_LOCAL by default (as volk does): the layer must
# still find the loader -- through RTLD_NOLOAD -- and add both extensions.
for scope in local global; do
  if [[ $scope == global ]]; then
    mapped "20_g08_$scope" "$UUID" env PROBE_VK_GLOBAL=1 "$WORK/vk_probe" uuid
  else
    mapped "20_g08_$scope" "$UUID" "$WORK/vk_probe" uuid
  fi
  echo "== G0-8 through the layer, loader in $scope scope"
  mapping "20_g08_$scope" | sed "s/$UUID/<gpu>/g"
  grep -h "^RESULT G0-8" "$OUT/20_g08_$scope.log" | sed "s/$UUID/<gpu>/g"
  [[ $(grep -c "=> host device 0" "$OUT/20_g08_$scope.log") -ge 5 ]] || { echo "FAIL: not all five instances mapped"; status=1; }
  expect "20_g08_$scope" "also enabling.*VK_KHR_external_memory_capabilities"
  if grep -q "vulkan: no UUID" "$OUT/20_g08_$scope.log"; then
    echo "FAIL: an instance left the device unresolved"
    status=1
  fi
done
if [[ -e /etc/vgpu-manager/config ]]; then echo "NOTE: /etc/vgpu-manager/config exists"; fi
echo "exit status $status"
exit "$status"
