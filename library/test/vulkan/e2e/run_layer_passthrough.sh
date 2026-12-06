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
# Load the layer into a real Vulkan loader and driver and check that a pure
# pass-through layer changes nothing. The manifest is written to a temporary
# directory and loaded explicitly; nothing under /etc or /usr is touched.
#
# Usage:  run_layer_passthrough.sh <path/to/libvgpu-control.so> <out-dir>
#
# Needs an NVIDIA GPU with its Vulkan ICD, vulkaninfo, and the Vulkan headers
# for the probes in ../probes (libvulkan-dev).
set -o errexit -o nounset -o pipefail

SO="$(readlink -f "${1:?usage: $0 <libvgpu-control.so> <out-dir>}")"
OUT="${2:?usage: $0 <libvgpu-control.so> <out-dir>}"
HERE="$(cd "$(dirname "$0")" && pwd)"
LIBDIR="$(cd "$HERE/../../.." && pwd)"
LAYER=VK_LAYER_VGPU_MANAGER_vgpu
mkdir -p "$OUT"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/layers" "$WORK/session/config" "$WORK/session-e/config"

cat >"$WORK/layers/vgpu_manager_layer.json" <<EOF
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
EOF

gcc -std=gnu11 -O2 -I"$LIBDIR/include" "$HERE/../probes/vk_probe.c" -o "$WORK/vk_probe" -ldl
gcc -std=gnu11 -O2 -I"$LIBDIR/include" "$HERE/../probes/nvml_probe.c" -o "$WORK/nvml_probe" -ldl

# baseline   nothing set
# available  the layer can be found but is not enabled
# enabled    the loader inserts it; since the layer loads the library state at
#            vkCreateInstance, a throwaway session keeps its config out of
#            /etc/vgpu-manager, with no limit configured
# preloaded  enabled, with the same file also in LD_PRELOAD as in a vGPU
#            container; a throwaway session directory keeps the library's
#            config out of /etc/vgpu-manager
CASES=(baseline available enabled preloaded)
run_case() {
  local c="$1"
  shift
  case "$c" in
    baseline) "$@" ;;
    available) env VK_ADD_LAYER_PATH="$WORK/layers" "$@" ;;
    enabled)
      env VK_ADD_LAYER_PATH="$WORK/layers" VK_INSTANCE_LAYERS="$LAYER" \
        VGPU_CONFIG_SESSION_PATH="$WORK/session-e" MANAGER_COMPATIBILITY_MODE=0 \
        NVIDIA_VISIBLE_DEVICES="$UUID" "$@"
      ;;
    preloaded)
      env VK_ADD_LAYER_PATH="$WORK/layers" VK_INSTANCE_LAYERS="$LAYER" \
        VGPU_CONFIG_SESSION_PATH="$WORK/session" MANAGER_COMPATIBILITY_MODE=0 \
        NVIDIA_VISIBLE_DEVICES="$UUID" LD_PRELOAD="$SO" "$@"
      ;;
  esac
}

# what legitimately differs from run to run
normalise() {
  sed -E -e 's/pid=[0-9]+/pid=N/g' -e 's/getpid=[0-9]+/getpid=N/g' -e 's/nvml_pid=[0-9]+/nvml_pid=N/g' \
    -e 's/start_us=[0-9.]+/start_us=T/g' -e 's/max_[a-z_]*us=[0-9.]+/max_us=T/g' \
    -e 's/gone_ms min=[0-9.]+ avg=[0-9.]+ max=[0-9.]+/gone_ms T/' \
    -e 's/dev(_used)?=[0-9]+/dev=N/g' -e 's/LD_PRELOAD=[^ ]+/LD_PRELOAD=P/'
}

{
  date -u +"date=%Y-%m-%dT%H:%MZ"
  uname -r
  nvidia-smi --query-gpu=name,driver_version --format=csv,noheader
  dpkg -l libvulkan1 vulkan-tools 2>/dev/null | awk '/^ii/{print $2, $3}'
  sha256sum "$SO"
} | tee "$OUT/00_env.log"

# the layer is inserted, and its create hooks run
UUID="$(nvidia-smi --query-gpu=uuid --format=csv,noheader | head -1)"
run_case enabled env VK_LOADER_DEBUG=layer LOGGER_LEVEL=4 "$WORK/vk_probe" icd >"$OUT/10_insert.log" 2>&1
echo "== loader and layer evidence"
grep -E "Insert instance layer|$LAYER|vulkan layer:|^RESULT" "$OUT/10_insert.log" | head -20
grep -q "Insert instance layer \"$LAYER\"" "$OUT/10_insert.log" || { echo "FAIL: layer not inserted"; exit 1; }
grep -q "vulkan layer: instance .* created" "$OUT/10_insert.log" || { echo "FAIL: vkCreateInstance did not go through the layer"; exit 1; }
grep -q "vulkan layer: device .* created" "$OUT/10_insert.log" || { echo "FAIL: vkCreateDevice did not go through the layer"; exit 1; }

for c in "${CASES[@]}"; do
  run_case "$c" vulkaninfo --summary >"$OUT/20_summary_$c.log" 2>"$OUT/20_summary_$c.err"
  run_case "$c" vulkaninfo >"$OUT/21_full_$c.log" 2>"$OUT/21_full_$c.err"
  {
    run_case "$c" "$WORK/vk_probe" icd
    run_case "$c" "$WORK/vk_probe" info
    run_case "$c" "$WORK/vk_probe" types 64
    run_case "$c" "$WORK/vk_probe" commit 64 3
    run_case "$c" "$WORK/vk_probe" burst 64 16
  } >"$OUT/30_probe_$c.log" 2>&1 || { echo "FAIL: probe in case $c"; tail -5 "$OUT/30_probe_$c.log"; exit 1; }
  grep -E "^(RESULT|VERDICT|MEM )" "$OUT/30_probe_$c.log" | normalise >"$OUT/31_results_$c.txt"
done

status=0
echo "== comparisons"
for f in 20_summary 21_full 31_results; do
  ext=log
  [[ $f == 31_results ]] && ext=txt
  for c in available enabled preloaded; do
    # against "available": the same layer search path, so the only difference
    # is whether the layer is in the call chain
    ref=available
    [[ $c == available ]] && ref=baseline
    n=$(diff "$OUT/${f}_$ref.$ext" "$OUT/${f}_$c.$ext" | grep -c '^[<>]' || true)
    echo "$f: $ref vs $c: $n differing line(s), $(wc -l <"$OUT/${f}_$c.$ext") total"
    diff "$OUT/${f}_$ref.$ext" "$OUT/${f}_$c.$ext" >"$OUT/diff_${f}_$c.txt" || true
    head -20 "$OUT/diff_${f}_$c.txt"
  done
done
echo "results lines compared: $(wc -l <"$OUT/31_results_enabled.txt")"
for c in enabled preloaded; do
  cmp -s "$OUT/31_results_available.txt" "$OUT/31_results_$c.txt" || { echo "probe results differ: $c"; status=1; }
done

# preload and the loader's dlopen of the same path must be one mapping
mkfifo "$WORK/in"
exec 8<>"$WORK/in"
run_case preloaded "$WORK/vk_probe" hold 16 <"$WORK/in" 8>&- >"$OUT/40_hold.log" 2>&1 &
holder=$!
for _ in $(seq 1 200); do
  grep -q "^READY" "$OUT/40_hold.log" && break
  sleep 0.1
done
pid=$(sed -n 's/^READY getpid=\([0-9]*\) .*/\1/p' "$OUT/40_hold.log")
grep libvgpu-control "/proc/$pid/maps" >"$OUT/41_maps.log"
exec 8>&-
wait "$holder"
echo "== preload + layer: mappings of the library"
cat "$OUT/41_maps.log"
text=$(grep -c ' r-xp ' "$OUT/41_maps.log")
inodes=$(awk '{print $5}' "$OUT/41_maps.log" | sort -u | wc -l)
echo "executable mappings=$text distinct inodes=$inodes"
[[ $text -eq 1 && $inodes -eq 1 ]] || status=1
echo "exit status $status"
exit "$status"
