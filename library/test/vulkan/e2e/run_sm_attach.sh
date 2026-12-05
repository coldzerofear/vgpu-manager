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
# Vulkan SM limiting, the precondition (docs/vulkan_sm_limit_design.md 2.1): a
# pure Vulkan process -- the library loaded only as the layer, no cuInit --
# with a core limit attaches to the container's sm_node, starts the SM watcher
# and runs the controller. Without a limit, or with the layer disabled, none
# of it happens.
#   1. core limit 30: watcher thread, sm_node file, controller ran
#   2. no core limit: no watcher, no sm_node
#   3. core limit 30, VGPU_VULKAN_DISABLE=1: no watcher, no sm_node
#   4. core limit 30 without libcuda (root only: every libcuda of the host is
#      bind mounted over with an empty file in a private mount namespace)
#
# Usage:  run_sm_attach.sh <path/to/libvgpu-control.so> <out-dir>
set -o errexit -o nounset -o pipefail
export USAGE="<libvgpu-control.so> <out-dir>"
# shellcheck source=common.sh
source "$(dirname "$0")/common.sh"
gcc -std=gnu11 -O2 -I"$HERE/../probes" -I"$LIBDIR/include" "$HERE/../probes/vk_sm_probe.c" \
  -o "$WORK/vk_sm_probe" -ldl
status=0
fail() { echo "FAIL: $*"; status=1; }

# run_case <name> [prefix command...] -- [VAR=value ...]: the probe for 6 s,
# its thread names taken at 4 s. Prints "<threads> <sm_node present>".
run_case() {
  local name="$1"
  shift
  local prefix=()
  while [[ "$1" != "--" ]]; do prefix+=("$1"); shift; done
  shift
  local session="$WORK/sessions/$name"
  layered "$name" env MANAGER_VISIBLE_DEVICES="$UUID" LOGGER_LEVEL=5 RUN_SECONDS=6 ITERS=200000 "$@" \
    "${prefix[@]}" "$WORK/vk_sm_probe" >"$OUT/$name.log" 2>&1 &
  local pid=$!
  sleep 4
  # the probe itself, under any wrapper the prefix put in front of it
  local probe
  probe=$(pgrep -n -x vk_sm_probe || true)
  local threads=""
  [[ -n "$probe" ]] && threads=$(cat /proc/"$probe"/task/*/comm 2>/dev/null | sort | tr '\n' ' ')
  wait "$pid" || true
  echo "$threads" >"$OUT/$name.threads"
  local node=no
  [[ -s "$session/.sm_node/sm_node.config" ]] && node=yes
  echo "threads: $threads"
  echo "sm_node: $node"
  grep -m1 -E "share: [0-9-]+" "$OUT/$name.log" || true
}
watcher() { grep -q "watch_bt_" "$OUT/$1.threads"; }
node() { [[ -s "$WORK/sessions/$1/.sm_node/sm_node.config" ]]; }
# the watcher logs this line right after the controller ran (DETAIL, the first cycle)
ran() { grep -qE "share: -?[0-9]+" "$OUT/$1.log"; }

echo "== 1. pure Vulkan, core limit 30"
run_case limit30 -- CUDA_CORE_LIMIT=30
watcher limit30 || fail "no SM watcher in a pure Vulkan process with a core limit"
node limit30 || fail "no sm_node in a pure Vulkan process with a core limit"
ran limit30 || fail "the controller never ran"

echo "== 2. pure Vulkan, no core limit"
run_case nolimit --
watcher nolimit && fail "SM watcher without a core limit"
node nolimit && fail "sm_node without a core limit"

echo "== 3. core limit 30, layer disabled"
run_case disabled -- CUDA_CORE_LIMIT=30 VGPU_VULKAN_DISABLE=1
watcher disabled && fail "SM watcher with the layer disabled"
node disabled && fail "sm_node with the layer disabled"

echo "== 4. core limit 30, no libcuda"
if [[ $(id -u) == 0 ]] && command -v unshare >/dev/null; then
  EMPTY="$WORK/empty"
  : >"$EMPTY"
  mapfile -t CUDA_LIBS < <(ldconfig -p | awk '/libcuda\.so/ {print $NF}' | xargs -r readlink -f | sort -u)
  # shellcheck disable=SC2016 # expanded by the inner shell
  NOCUDA=(unshare -m bash -c 'mount --make-rprivate /
    for f in "${@:2:$1}"; do mount --bind "'"$EMPTY"'" "$f" || exit 99; done
    shift "$(( $1 + 1 ))"; exec "$@"' nocuda "${#CUDA_LIBS[@]}" "${CUDA_LIBS[@]}")
  run_case nocuda "${NOCUDA[@]}" -- CUDA_CORE_LIMIT=30
  grep -m2 "libcuda" "$OUT/nocuda.log" || true
  watcher nocuda || fail "no SM watcher without libcuda"
  node nocuda || fail "no sm_node without libcuda"
  ran nocuda || fail "the controller never ran without libcuda"
else
  echo "SKIP: needs root and unshare"
fi

echo "exit status $status"
exit "$status"
