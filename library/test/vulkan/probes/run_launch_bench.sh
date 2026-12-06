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
# CUDA launch overhead, this library against main's (docs/vulkan_sm_limit_design.md 9.3).
# Usage: ./run_launch_bench.sh <out-dir> <this libvgpu-control.so> <main libvgpu-control.so>
# TRIALS (default 5): each trial runs both libraries, alternating, for 1 and 4
# threads; every run is 5 rounds of 200000 launches.
set -o errexit -o nounset -o pipefail
OUT="$1"; SO="$(readlink -f "$2")"; SO_MAIN="$(readlink -f "$3")"
HERE="$(cd "$(dirname "$0")" && pwd)"
CUDA_HOME="${CUDA_HOME:-/usr/local/cuda}"
TRIALS="${TRIALS:-5}"
source "$HERE/driver_link.sh"
mkdir -p "$OUT"
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
"$CUDA_HOME/bin/nvcc" -O2 "$HERE/cuda_launch_bench.cu" -o "$W/bench" -Xcompiler -pthread
UUID0="$(nvidia-smi --query-gpu=uuid --format=csv,noheader -i 0)"
for t in $(seq 1 "$TRIALS"); do
  for th in 1 4; do
    for lib in main b; do
      so="$SO"; [[ $lib == main ]] && so="$SO_MAIN"
      vgpu_use_lib "$so"
      rm -rf "$W/s"; mkdir -p "$W/s/config"
      env VGPU_CONFIG_SESSION_PATH="$W/s" MANAGER_COMPATIBILITY_MODE=0 MANAGER_VISIBLE_DEVICES="$UUID0" \
        CUDA_VISIBLE_DEVICES=0 LD_PRELOAD="$so" "$W/bench" 200000 5 "$th" >"$OUT/${lib}_t${th}_$t.txt" 2>&1 || true
    done
  done
done
echo done >"$OUT/rc.txt"
