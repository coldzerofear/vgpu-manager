#!/usr/bin/env bash
# Run inside a private mount namespace with a fresh manager config and /tmp.
set -euo pipefail

if [[ $# != 3 || $2 == "$3" ]]; then
  echo "usage: $0 <build-dir> <gpu-uuid-a> <gpu-uuid-b>" >&2
  exit 2
fi
b=$(realpath "$1")
gpu_a=$2 gpu_b=$3
lib=$b/libvgpu-control.so
probes=$b/test/probes
[[ -r $lib && ! -e /etc/vgpu-manager/config/vgpu.config ]]
out=$(mktemp -d "${VGPU_TEST_LOG_DIR:-/var/tmp}/vgpu-dual.XXXXXX")
echo "Logs: $out"

export NVIDIA_VISIBLE_DEVICES="$gpu_a,$gpu_b" MANAGER_VISIBLE_DEVICES="$gpu_a,$gpu_b"
export MANAGER_COMPATIBILITY_MODE=0 VGPU_REMOTE_MODE=0 VMEMORY_NODE_ENABLED=1 CUDA_MEM_RATIO=1
# Keep host slot quotas tied to UUIDs while reversing CUDA ordinals.
export CUDA_MEM_LIMIT=3072m CUDA_MEM_LIMIT_0=3072m CUDA_MEM_LIMIT_1=2560m
export CUDA_CORE_LIMIT=100 CUDA_CORE_LIMIT_0=100 CUDA_CORE_LIMIT_1=100
unset LD_PRELOAD VGPU_CONFIG_SESSION_PATH VGPU_PROBE_EXEC_CORE_LIMIT

failed=0
run() {
  local label=$1 marker=$2 rc=0
  shift 2
  timeout 180 env "$@" >"$out/$label.log" 2>&1 || rc=$?
  if (( rc == 0 )) && grep -Eq "$marker" "$out/$label.log"; then
    echo "PASS $label"
  else
    if (( rc == 77 )); then
      echo "SKIP $label (required for acceptance)"
    else
      echo "FAIL $label rc=$rc (required marker: $marker)"
    fi
    failed=1
  fi
}

for order in forward reverse; do
  first=$gpu_a second=$gpu_b first_quota=3072 second_quota=2560 slot=0
  if [[ $order == reverse ]]; then
    first=$gpu_b second=$gpu_a first_quota=2560 second_quota=3072 slot=1
  fi
  export CUDA_VISIBLE_DEVICES="$first,$second"
  run "$order-mapping-lock" 'peer allocation .*ret=0 same_lock_denied=1' LD_PRELOAD="$lib" \
    "$probes/probe_dual_device_quota" "$first" "$first_quota" "$second" "$second_quota" "$slot"
  if ! grep -q 'same_lock_denied=1' "$out/$order-mapping-lock.log"; then
    echo "Cannot confirm two distinct CUDA devices, quotas and lock slots for $order" >&2
    exit 1
  fi
  run "$order-pool-vmm" 'VMM device allocation: expected 2, got 2' LD_PRELOAD="$lib" "$probes/probe_explicit_pool_device"
  for abi in '' _ptsz; do
    run "$order-graph$abi" 'cuGraphUpload \(other device.s headroom taken\).*-> 2' LD_PRELOAD="$lib" \
      "$b/test/test_graph_mem_admission$abi"
    if ! grep -Eq 'cuGraphLaunch \(other device.s headroom taken\).*-> 2' "$out/$order-graph$abi.log" ||
       ! grep -Eq 'cuGraphLaunch \(both freed\).*-> 0' "$out/$order-graph$abi.log" ||
       ! grep -Eq 'cuGraphUpload \(both freed\).*-> 0' "$out/$order-graph$abi.log" ||
       ! grep -Eq 'cuGraphLaunch \(S1: a little on this device, much on the other\).*-> 0' "$out/$order-graph$abi.log" ||
       ! grep -Eq 'cuGraphLaunch \(S2: as much on the other, its headroom taken\).*-> 2' "$out/$order-graph$abi.log"; then
      echo "INCOMPLETE $order-graph$abi (two-device launch/upload assertions)"
      failed=1
    fi
    run "$order-ledger$abi" 'after cross-device async free: slot=' LD_PRELOAD="$lib" \
      "$b/test/test_alloc_pool_async$abi"
  done
  for loading in EAGER LAZY; do
    for source in memory file; do
      args=(split); [[ $source != file ]] || args+=(file)
      for mode in native preload; do
        env_args=(CUDA_MODULE_LOADING="$loading")
        [[ $mode != preload ]] || env_args+=(LD_PRELOAD="$lib")
        run "$order-library-$loading-$source-$mode" 'context 1 kernel output=73' "${env_args[@]}" \
          "$probes/probe_library_residency" "${args[@]}"
      done
    done
  done
  run "$order-conditional-native" 'conditional devices: root=0 body=1' "$probes/probe_graph_stack_owner" cond-dual
  run "$order-conditional-tight" 'tight admission ok=1' LD_PRELOAD="$lib" "$probes/probe_graph_stack_owner" cond-dual tight
  for abi in direct proc proc-v1; do
    run "$order-green-$abi-native" 'green devices: current=0 target=1' "$probes/probe_green_ctx_quota" native "$abi" dual
    run "$order-green-$abi-fixed" 'green devices: current=0 target=1' LD_PRELOAD="$lib" \
      "$probes/probe_green_ctx_quota" fixed "$abi" dual
  done
  run "$order-sm-control" 'GraphExecUpdate with device 1 current -> 0' LD_PRELOAD="$lib" "$probes/probe_launch_device"
  core_a=100 core_b=100
  if [[ $slot == 0 ]]; then core_a=10; else core_b=10; fi
  run "$order-sm-limited" 'GraphExecUpdate with device 1 current -> 0' LD_PRELOAD="$lib" \
    CUDA_CORE_LIMIT_0="$core_a" CUDA_CORE_LIMIT_1="$core_b" VGPU_PROBE_EXEC_CORE_LIMIT=10 \
    "$probes/probe_launch_device"
  if LC_ALL=C awk '
    /^graph on a stream of device 0: current 0 / && $10 ~ /^[0-9]+\.[0-9]+,$/ {
      rate[FILENAME] = $10 + 0
      samples[FILENAME]++
    }
    END {
      control = rate[ARGV[1]]
      limited = rate[ARGV[2]]
      printf "SM rates: control=%.1f limited=%.1f launches/s (samples: %d/%d)\n",
             control, limited, samples[ARGV[1]], samples[ARGV[2]]
      exit !(samples[ARGV[1]] == 1 && samples[ARGV[2]] == 1 &&
             control > 0 && limited > 0 && limited < control)
    }' "$out/$order-sm-control.log" "$out/$order-sm-limited.log" >"$out/$order-sm-rate.log"; then
    echo "PASS $order-sm-rate"
  else
    echo "INCOMPLETE $order-sm-rate (limited graph rate must be below 100/100 control)"
    failed=1
  fi
done
exit "$failed"
