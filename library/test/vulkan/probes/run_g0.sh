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
# Builds the G0 probes and runs the whole matrix on a bare host with one NVIDIA
# GPU. Every probe's complete output lands in <out-dir>/*.log.
#
# Usage: ./run_g0.sh <out-dir> [path/to/libvgpu-control.so]
#
# Needs: NVIDIA driver and Vulkan ICD, libvulkan.so.1, Vulkan headers
# (libvulkan-dev), a CUDA toolkit for <cuda.h> (CUDA_HOME, default
# /usr/local/cuda; only G0-4 and G0-5 use it), and an otherwise idle GPU.
#
# With a library path, G0-7 additionally times get_used_gpu_memory_by_device
# itself, through the preloaded nvmlDeviceGetMemoryInfo hook. That part needs
# root: the cgroup modes read ownership from /etc/vgpu-manager/.host_proc, which
# is bind mounted to /proc for the run.
set -o errexit -o nounset -o pipefail

OUT="${1:?usage: $0 <out-dir> [libvgpu-control.so]}"
VGPU_SO="${2:-}"
HERE="$(cd "$(dirname "$0")" && pwd)"
LIBDIR="$(cd "$HERE/../../.." && pwd)"
CUDA_HOME="${CUDA_HOME:-/usr/local/cuda}"
ITERS="${ITERS:-30}"
BIN="$OUT/bin"
mkdir -p "$BIN"
export PROBE_ENV_LABEL="${PROBE_ENV_LABEL:-host}"

CFLAGS=(-std=gnu11 -O2 -Wall -Wextra -I"$LIBDIR/include")
gcc "${CFLAGS[@]}" "$HERE/vk_probe.c" -o "$BIN/vk_probe" -ldl
gcc "${CFLAGS[@]}" "$HERE/nvml_probe.c" -o "$BIN/nvml_probe" -ldl
gcc "${CFLAGS[@]}" "$HERE/vk_import_probe.c" -o "$BIN/vk_import_probe" -ldl
gcc "${CFLAGS[@]}" -I"$CUDA_HOME/include" "$HERE/vk_cuda_probe.c" -o "$BIN/vk_cuda_probe" -ldl

step() {
  local name="$1"
  shift
  echo "=== $name: $*"
  local rc=0
  "$@" >"$OUT/$name.log" 2>&1 || rc=$?
  echo "exit=$rc" >>"$OUT/$name.log"
  grep -E "^(RESULT|VERDICT|BASELINE|exit=|FATAL)" "$OUT/$name.log" || true
  [[ $rc -eq 0 ]] || echo "!!! $name failed, see $OUT/$name.log"
}

{
  date -u +"date=%Y-%m-%dT%H:%MZ"
  uname -r
  grep PRETTY_NAME /etc/os-release
  nvidia-smi --query-gpu=name,driver_version,memory.total,uuid --format=csv
  head -1 /proc/driver/nvidia/version
  dpkg -l libvulkan1 libvulkan-dev 2>/dev/null | awk '/^ii/{print $2, $3}'
  systemd-detect-virt || true
  [[ -f /.dockerenv ]] && echo "in-container=yes" || echo "in-container=no"
  gcc --version | head -1
  grep -m1 "define CUDA_VERSION " "$CUDA_HOME/include/cuda.h"
  nvidia-smi
} >"$OUT/00_env.log" 2>&1
cat "$OUT/00_env.log"

# prerequisite: first probe output
step 01_icd "$BIN/vk_probe" icd
grep -q "RESULT ICD manifest_found=1" "$OUT/01_icd.log" || { echo "no usable NVIDIA ICD" >&2; exit 1; }
step 02_info "$BIN/vk_probe" info

# G0-1 G0-2 G0-3 G0-6
for size in 64 256 1024; do
  step "10_commit_${size}" "$BIN/vk_probe" commit "$size" "$ITERS"
done
step 11_commit_computeq_256 "$BIN/vk_probe" commit 256 5 compute
step 12_external_gfx "$HERE/external_observe.sh" "$BIN" 256 gfx
step 13_external_compute "$HERE/external_observe.sh" "$BIN" 256 compute
step 14_burst_64 "$BIN/vk_probe" burst 64 100
step 15_burst_1 "$BIN/vk_probe" burst 1 500
step 16_fill_256 "$BIN/vk_probe" fill 256
step 17_types_64 "$BIN/vk_probe" types 64

# G0-8
step 20_uuid "$BIN/vk_probe" uuid

# G0-4
for mode in vkfirst cudafirst cudaonly; do
  step "30_g04_$mode" "$BIN/vk_cuda_probe" g04 "$mode"
done

# G0-5
step 40_vk_vk_same "$BIN/vk_import_probe" same 256
step 41_vk_vk_cross "$BIN/vk_import_probe" cross 256
step 42_vk_orphan "$BIN/vk_import_probe" orphan 256 4
step 46_cuda_orphan "$BIN/vk_cuda_probe" cu-orphan 256 4
for where in same cross; do
  step "43_cuda_vk_opaque_$where" "$BIN/vk_cuda_probe" c2v "$where" 256
  step "44_cuda_vk_dmabuf_$where" "$BIN/vk_cuda_probe" c2v-dmabuf "$where" 256
  step "45_vk_cuda_$where" "$BIN/vk_cuda_probe" v2c "$where" 256
done

# G0-7
HOLDERS=()
FIFO_DIR="$(mktemp -d)"
SESSION="$(mktemp -d)"
MOUNTED=""
stop_holders() {
  # closing the write end is what ends a holder
  exec 8>&- 2>/dev/null || true
  for p in "${HOLDERS[@]:-}"; do [[ -n "$p" ]] && wait "$p" 2>/dev/null || true; done
  HOLDERS=()
}
cleanup() {
  stop_holders
  [[ -n "$MOUNTED" ]] && umount "$MOUNTED" || true
  rm -rf "$FIFO_DIR" "$SESSION"
}
trap cleanup EXIT

start_holders() {
  local n="$1" i
  rm -f "$FIFO_DIR/in"
  mkfifo "$FIFO_DIR/in"
  exec 8<>"$FIFO_DIR/in"
  for i in $(seq 1 "$n"); do
    # read-only end for the child, and without our write end, or EOF never comes
    "$BIN/vk_probe" hold 16 <"$FIFO_DIR/in" 8>&- >"$OUT/holder_$i.log" 2>&1 &
    HOLDERS+=($!)
  done
  for i in $(seq 1 "$n"); do
    for _ in $(seq 1 300); do
      grep -q "^READY" "$OUT/holder_$i.log" && break
      sleep 0.1
    done
    grep -q "^READY" "$OUT/holder_$i.log" || { cat "$OUT/holder_$i.log"; return 1; }
  done
}

if [[ -n "$VGPU_SO" ]]; then
  mkdir -p /etc/vgpu-manager/.host_proc
  mount --bind /proc /etc/vgpu-manager/.host_proc
  MOUNTED=/etc/vgpu-manager/.host_proc
  UUID="$(nvidia-smi --query-gpu=uuid --format=csv,noheader | head -1)"
fi

LIMIT_BYTES=$((9 * 1024 * 1024 * 1024))

# $1 = compatibility mode (0 host, 2 cgroup v2, 102 cgroup v2 + open kernel),
# the rest is the nvml_probe command. Fails unless the configured limit is what
# nvmlDeviceGetMemoryInfo reports: without that the hook never reached
# get_used_gpu_memory_by_device and the run measured the bare driver.
hooked() {
  local mode="$1" out
  shift
  rm -rf "$SESSION"
  mkdir -p "$SESSION/config"
  out="$(env VGPU_CONFIG_SESSION_PATH="$SESSION" MANAGER_COMPATIBILITY_MODE="$mode" \
    NVIDIA_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=9g LD_PRELOAD="$VGPU_SO" \
    "$BIN/nvml_probe" "$@" 2>&1)" || { echo "$out"; return 1; }
  echo "$out"
  grep -q "^MEMINFO.* total=$LIMIT_BYTES " <<<"$out" || { echo "FATAL memory limit not applied"; return 1; }
  grep "^MEMINFO" <<<"$out" | sed "s/^/RESULT G0-7 mode=$mode /"
}

for n in 0 1 8 32; do
  [[ $n -gt 0 ]] && start_holders "$n"
  step "50_time_raw_holders$n" "$BIN/nvml_probe" time 2000
  if [[ -n "$VGPU_SO" ]]; then
    for mode in 0 2 102; do
      step "51_time_hooked_mode${mode}_holders$n" hooked "$mode" time 2000
      step "52_watch_hooked_mode${mode}_holders$n" hooked "$mode" watch
    done
  fi
  stop_holders
done

# The orphaned-fd case under the library's CUDA limit as it is today, next to
# the control that keeps its handles.
if [[ -n "$VGPU_SO" ]]; then
  for variant in orphan keep; do
    rm -rf "$SESSION"
    mkdir -p "$SESSION/config"
    args=(cu-orphan 256 8)
    [[ $variant == keep ]] && args+=(keep)
    step "60_cuda_limit1g_$variant" env VGPU_CONFIG_SESSION_PATH="$SESSION" \
      MANAGER_COMPATIBILITY_MODE=0 NVIDIA_VISIBLE_DEVICES="$UUID" CUDA_MEM_LIMIT=1g \
      LD_PRELOAD="$VGPU_SO" "$BIN/vk_cuda_probe" "${args[@]}"
  done
fi

step 99_after "$BIN/nvml_probe" watch
echo "done: $OUT"
