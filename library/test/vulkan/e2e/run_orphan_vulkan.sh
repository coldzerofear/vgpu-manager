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
# O3 on a real driver (docs/library_orphan_export_accounting_design.md 6):
#   1. V0's Vulkan orphan: allocate exportable, export an fd, free, keep only
#      the fd -- under a 1 GiB limit it is refused at the round where keeping
#      the memory would be; with the layer but no limit, never (control)
#   2. closing the fds gives the room back
#   3. Vulkan exports, CUDA (preloaded library) imports: no false OOM
#
# Usage:  run_orphan_vulkan.sh <path/to/libvgpu-control.so> <out-dir>
set -o errexit -o nounset -o pipefail
export USAGE="<libvgpu-control.so> <out-dir>"
# shellcheck source=common.sh
source "$(dirname "$0")/common.sh"
build_probe vk_import_probe
build_probe vk_probe
CUDA_HOME="${CUDA_HOME:-/usr/local/cuda}"
gcc -std=gnu11 -O2 -I"$LIBDIR/include" -I"$CUDA_HOME/include" "$HERE/../probes/vk_cuda_probe.c" \
  -o "$WORK/vk_cuda_probe" -ldl
status=0
fail() { echo "FAIL: $*"; status=1; }
field() { sed -E "s/.* $2=(-?[0-9]+).*/\1/" <<<"$1"; }

echo "== 1. orphans under a 1 GiB limit, 256 MiB rounds"
layered o1 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=1g "$WORK/vk_import_probe" orphan 256 8 \
  >"$OUT/10_orphan_limited.log" 2>&1 || true
r=$(grep "^RESULT ORPHAN size" "$OUT/10_orphan_limited.log" || true); echo "$r"
layered o2 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=1g "$WORK/vk_probe" fill 256 \
  >"$OUT/11_control_fill.log" 2>&1 || true
c=$(grep "^RESULT FILL" "$OUT/11_control_fill.log" || true); echo "control: $c"
round=$(field "$r" refused_at_round)
want=$(( $(field "$c" allocated_blocks) + 1 ))
(( round == want )) || fail "orphans refused at round $round, keeping the memory is refused at $want"
layered o3 env MANAGER_VISIBLE_DEVICES="$UUID" "$WORK/vk_import_probe" orphan 256 8 \
  >"$OUT/12_orphan_unlimited.log" 2>&1 || true
u=$(grep "^RESULT ORPHAN size" "$OUT/12_orphan_unlimited.log" || true); echo "no limit: $u"
[[ $(field "$u" refused_at_round) == 0 ]] || fail "refused without a limit"

echo "== 2. the room is back after the fds close"
a=$(grep "^RESULT ORPHAN after_close" "$OUT/10_orphan_limited.log" || true); echo "$a"
[[ $(field "$a" alloc) == 0 ]] || fail "no room after closing the fds"

echo "== 3. Vulkan exports, CUDA imports, 1 GiB limit, 512 MiB"
layered o4 env MANAGER_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=1g LD_PRELOAD="$SO" \
  "$WORK/vk_cuda_probe" v2c same 512 >"$OUT/30_v2c.log" 2>&1 || true
v=$(grep "^RESULT G0-5 cuda_import_of_vulkan" "$OUT/30_v2c.log" || true); echo "$v"
[[ $(field "$v" CUresult) == 0 ]] || fail "CUDA import of Vulkan memory refused"

if [[ -e /etc/vgpu-manager/config ]]; then echo "NOTE: /etc/vgpu-manager/config exists"; fi
echo "exit status $status"
exit "$status"
