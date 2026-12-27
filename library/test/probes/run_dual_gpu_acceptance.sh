#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Run the strict matrix and CUDA 13.4+ checks in the same private mount namespace.
set -euo pipefail

if [[ $# != 3 || $2 == "$3" ]]; then
  echo "usage: $0 <CUDA-13.4+-build-dir> <gpu-uuid-a> <gpu-uuid-b>" >&2
  exit 2
fi
b=$(realpath "$1")
nvcc=${CUDA_HOME:-/usr/local/cuda}/bin/nvcc
PATH="$(dirname "$nvcc"):$PATH"
export PATH
if ! "$nvcc" --version | awk '/release / {split($0,a,"release "); split(a[2],v,/[.,]/); ok=(v[1]>13 || (v[1]==13 && v[2]>=4))} END {exit !ok}'; then
  echo 'INCOMPLETE: select CUDA Toolkit 13.4 or newer with CUDA_HOME' >&2
  exit 1
fi

unshare --mount --propagation private bash -s -- "$b" "$2" "$3" <<'BASH'
set -euo pipefail
b=$1 gpu_a=$2 gpu_b=$3
work=$(mktemp -d "${VGPU_TEST_LOG_DIR:-/var/tmp}/vgpu-final.XXXXXX")
echo "Final acceptance logs: $work"
mkdir -p "$work/manager/config" "$work/manager/.host_proc" "$work/manager/driver"
lib=$b/libvgpu-control.so
ln -s "$lib" "$work/manager/driver/libvgpu-control.so"
mount --bind "$work/manager" /etc/vgpu-manager
mount --bind /proc /etc/vgpu-manager/.host_proc
mount -t tmpfs -o size=64m tmpfs /tmp
unset LD_PRELOAD VGPU_CONFIG_SESSION_PATH
export LC_ALL=C CUDA_DEVICE_ORDER=PCI_BUS_ID
export MANAGER_COMPATIBILITY_MODE=0 VGPU_REMOTE_MODE=0 CUDA_MEM_RATIO=1 CUDA_MEM_OVERSOLD=0
export CUDA_CORE_LIMIT=100 CUDA_MEM_LIMIT=3072m
export CUDA_MEM_LIMIT_0=3072m CUDA_MEM_RATIO_0=1 CUDA_MEM_OVERSOLD_0=0 CUDA_CORE_LIMIT_0=100
export VMEMORY_NODE_ENABLED=1 VGPU_TEST_LOG_DIR="$work"
exec > >(tee "$work/summary.log") 2>&1
rc=0
localized=0
for uuid in "$gpu_a" "$gpu_b"; do
  nvidia-smi -i "$uuid" --query-gpu=name,uuid,compute_cap,driver_version,memory.total,memory.free --format=csv || exit 1
done | tee "$work/hardware.log"

check() {
  local row=$1 marker=$2 code=0
  shift 2
  rm -f /etc/vgpu-manager/config/vgpu.config
  timeout -k 5 180 env "$@" >"$work/$row.log" 2>&1 || code=$?
  printf '%s\t%d\n' "$row" "$code" >>"$work/exit-codes.tsv"
  if (( code == 0 )) && grep -Eq "$marker" "$work/$row.log"; then
    if [[ $row != *-locality*-tight ]]; then echo "PASS $row"; fi
    return 0
  fi
  if (( code == 77 )) && [[ $row == *-locality*-native ]] &&
      grep -Eq '^locality .*: ret=' "$work/$row.log"; then
    echo "NATIVE-BLOCKED $row rc=$code ($(grep '^locality .*ret=' "$work/$row.log" | tail -1))"
    return 1
  fi
  echo "INCOMPLETE $row rc=$code (see $work/$row.log)"
  rc=1
  return 1
}

check_locality_tight() {
  local name=$1 exe=$2 hits=$3
  shift 3
  local native_error
  if ! check "$name-tight" '^locality placement and readback: PASS$' \
      LD_PRELOAD="$lib" LOGGER_LEVEL=3 "$exe" tight "$@"; then
    return 1
  fi
  if ! native_error=$(grep '^locality invalid domain:' "$work/$name-native.log") ||
      [[ ! $native_error =~ ^locality\ invalid\ domain:\ ret=[1-9][0-9]*\ handle_set=0$ ]] ||
      [[ $(grep '^locality invalid domain:' "$work/$name-tight.log") != "$native_error" ]]; then
    echo "FAIL $name-tight (invalid-domain result differs from native)"
    rc=1
    return 1
  fi
  if ! awk -v expected="$hits" '/metric=oom_/ {
          if ($0 ~ ("metric=oom_total_limit host_device=0 total=" (2 ^ hits) "$") && hits < expected) ++hits
          else ++bad
        } END { exit !(hits == expected && !bad) }' "$work/$name-tight.log"; then
    echo "FAIL $name-tight (expected $hits total-limit OOM sample(s) on host slot 0)"
    rc=1
    return 1
  fi
  echo "PASS $name-tight"
}

for uuid in "$gpu_a" "$gpu_b"; do
  export CUDA_VISIBLE_DEVICES="$uuid" NVIDIA_VISIBLE_DEVICES="$uuid" MANAGER_VISIBLE_DEVICES="$uuid"
  check "$uuid-context-query" '^Explicit context calls executed: [4-8]$' \
    LD_PRELOAD="$lib" "$b/test/test_getproc_routing" --context-abi || true
  for suffix in '' _ptsz; do
    check "$uuid-explicit-sync${suffix:-_standard}" '^Result: PASS$' \
      LD_PRELOAD="$lib" "$b/test/test_graph_mem_admission$suffix" --explicit-sync || true
  done
  if check "$uuid-locality-native" '^locality placement and readback: PASS$' \
      "$b/test/probes/probe_locality_domain" native; then
    if check_locality_tight "$uuid-locality" "$b/test/probes/probe_locality_domain" 1 &&
        grep -Eq '^locality result: domain=[1-9][0-9]* value=73$' "$work/$uuid-locality-tight.log"; then
      localized=1
    fi
  else
    echo "BLOCKED $uuid-locality-tight (native capability prerequisite)"
  fi
  for suffix in '' _ptsz; do
    exe=$b/test/probes/probe_locality_domain$suffix
    for mode in pool-explicit pool-default pool-current graph-launch graph-upload; do
      row=$uuid-locality-$mode${suffix:-_standard}
      hits=1
      if [[ $mode == graph-* ]]; then hits=2; fi
      if check "$row-native" '^locality placement and readback: PASS$' "$exe" native "$mode"; then
        check_locality_tight "$row" "$exe" "$hits" "$mode" || true
      else
        echo "BLOCKED $row-tight (native prerequisite)"
      fi
    done
  done
done
if (( ! localized )); then
  echo 'INCOMPLETE: require positive placement and quota assertions on a GPU with multiple locality domains'
  rc=1
fi
rm -f /etc/vgpu-manager/config/vgpu.config
if ! bash "$b/test/probes/run_dual_gpu_matrix.sh" "$b" "$gpu_a" "$gpu_b"; then rc=1; fi
exit "$rc"
BASH
