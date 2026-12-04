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
# A Vulkan process that never loads NVML or CUDA, observed from a second
# process (G0-1 without the observer inside the observed process).
#
# Usage: ./external_observe.sh <bin-dir> [size-MiB] [gfx|compute]
set -o errexit -o nounset -o pipefail

BIN="$1"
SIZE="${2:-256}"
QUEUE="${3:-gfx}"
tmp="$(mktemp -d)"
trap 'exec 9>&- 2>/dev/null || true; rm -rf "$tmp"' EXIT
mkfifo "$tmp/in"
"$BIN/vk_probe" vkonly "$SIZE" "$QUEUE" <"$tmp/in" >"$tmp/out" 2>&1 &
child=$!
exec 9>"$tmp/in"

observe() {
  local stage="$1"
  for _ in $(seq 1 300); do
    grep -q "STAGE $stage" "$tmp/out" && break
    kill -0 "$child" 2>/dev/null || { cat "$tmp/out"; echo "vk_probe exited" >&2; exit 1; }
    sleep 0.1
  done
  grep -q "STAGE $stage" "$tmp/out" || { cat "$tmp/out"; echo "timeout at $stage" >&2; exit 1; }
  echo "=== observer view at stage=$stage (vulkan pid=$child)"
  "$BIN/nvml_probe" watch | grep -E "^LIST"
}

echo "=== external observation, size=${SIZE}MiB queue=${QUEUE}"
observe instance
echo >&9
observe device
echo >&9
observe allocated
exec 9>&-
wait "$child"
echo "=== vulkan process output"
cat "$tmp/out"
echo "=== observer view after exit"
"$BIN/nvml_probe" watch | grep -E "^LIST"
