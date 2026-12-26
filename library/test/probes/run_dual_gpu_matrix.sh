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
config=/etc/vgpu-manager/config/vgpu.config
[[ -r $lib && ! -e $config ]]
out=$(mktemp -d "${VGPU_TEST_LOG_DIR:-/var/tmp}/vgpu-dual.XXXXXX")
echo "Logs: $out"
exec > >(tee "$out/summary.log") 2>&1
unset LD_PRELOAD VGPU_CONFIG_SESSION_PATH VGPU_PROBE_EXEC_CORE_LIMIT

for uuid in "$gpu_a" "$gpu_b"; do
  if ! row=$(nvidia-smi -i "$uuid" --query-gpu=uuid,driver_version,memory.total,memory.free --format=csv,noheader,nounits); then
    echo "INCOMPLETE: cannot query physical GPU $uuid"
    exit 1
  fi
  echo "Physical GPU (UUID, driver, total MiB, free MiB): $row"
  if ! awk -F ', *' -v uuid="$uuid" '$1 == uuid && $4 >= 3277 { found++ }
                                     END { exit !(NR == 1 && found == 1) }' <<< "$row"; then
    echo "INCOMPLETE: need $uuid with at least 3.2 GiB free"
    exit 1
  fi
done

export NVIDIA_VISIBLE_DEVICES="$gpu_a,$gpu_b" MANAGER_VISIBLE_DEVICES="$gpu_a,$gpu_b"
export MANAGER_COMPATIBILITY_MODE=0 VGPU_REMOTE_MODE=0 VMEMORY_NODE_ENABLED=1 CUDA_MEM_RATIO=1
# Keep host slot quotas tied to UUIDs while reversing CUDA ordinals.
export CUDA_MEM_LIMIT=3072m CUDA_MEM_LIMIT_0=3072m CUDA_MEM_LIMIT_1=2560m
export CUDA_MEM_OVERSOLD=0 CUDA_MEM_OVERSOLD_0=0 CUDA_MEM_OVERSOLD_1=0 CUDA_MEM_RATIO_0=1 CUDA_MEM_RATIO_1=1
export CUDA_CORE_LIMIT=100 CUDA_CORE_LIMIT_0=100 CUDA_CORE_LIMIT_1=100
failed=0
run() {
  local label=$1 marker=$2 rc=0
  shift 2
  # The previous process may have cached different limits (e.g. SM 100 vs 10).
  rm -f -- "$config" || exit 1
  timeout -k 5 180 env LC_ALL=C "$@" >"$out/$label.log" 2>&1 || rc=$?
  if (( rc == 0 )) && grep -Eq "$marker" "$out/$label.log"; then
    echo "PASS $label"
    return 0
  else
    if (( rc == 77 )); then
      echo "SKIP $label (required for acceptance)"
    else
      echo "FAIL $label rc=$rc (required marker: $marker)"
    fi
    failed=1
  fi
  return 1
}

for order in forward reverse; do
  first=$gpu_a second=$gpu_b first_quota=3072 second_quota=2560 slot=0
  if [[ $order == reverse ]]; then
    first=$gpu_b second=$gpu_a first_quota=2560 second_quota=3072 slot=1
  fi
  export CUDA_VISIBLE_DEVICES="$first,$second"
  echo "$order: ordinal 0 $first ($first_quota MiB), ordinal 1 $second ($second_quota MiB)"
  if ! run "$order-mapping-lock" 'peer allocation .*ret=0 same_lock_denied=1' LD_PRELOAD="$lib" \
    "$probes/probe_dual_device_quota" "$first" "$first_quota" "$second" "$second_quota" "$slot"; then
    echo "BLOCKED $order (mapping/lock prerequisite)"
    continue
  fi
  if [[ -r /etc/vgpu-manager/.host_proc/1/cgroup ]] && grep -q '^0::' /proc/self/cgroup; then
    run "$order-contention" '^dual process contention: PASS$' \
      LD_PRELOAD="$lib" MANAGER_COMPATIBILITY_MODE=2 \
      "$probes/probe_dual_device_quota" "$first" "$first_quota" "$second" "$second_quota" contention || true
  else
    echo "BLOCKED $order-contention (requires cgroup v2 and mounted host procfs)"
    failed=1
  fi
  run "$order-pool-vmm" '^dual pool and VMM: PASS$' LD_PRELOAD="$lib" "$probes/probe_explicit_pool_device" || true
  for abi in '' _ptsz; do
    # Both graph markers are emitted only after their dual assertions pass.
    if run "$order-graph-launch-upload$abi" '^dual graph launch and upload: PASS$' LD_PRELOAD="$lib" \
      "$b/test/test_graph_mem_admission$abi" --dual &&
      grep -Fxq 'dual graph peer reservation: PASS' "$out/$order-graph-launch-upload$abi.log"; then
      echo "PASS $order-graph-peer-reservation$abi"
    else
      echo "INCOMPLETE $order-graph-peer-reservation$abi"
      failed=1
    fi
    run "$order-ledger$abi" '^dual async ledger: PASS$' CUDA_MEM_RATIO_0=2 CUDA_MEM_RATIO_1=2 LD_PRELOAD="$lib" \
      "$b/test/test_alloc_pool_async$abi" --dual || true
  done
  for loading in EAGER LAZY; do
    for source in memory file; do
      args=(split); [[ $source != file ]] || args+=(file)
      native_ok=0
      for mode in native preload; do
        env_args=(CUDA_MODULE_LOADING="$loading")
        [[ $mode != preload ]] || env_args+=(LD_PRELOAD="$lib")
        if run "$order-library-$loading-$source-$mode" '^split unload: restored=1$' "${env_args[@]}" \
          "$probes/probe_library_residency" "${args[@]}"; then
          [[ $mode != native ]] || native_ok=1
        fi
      done
      label="$order-library-$loading-$source"
      if (( native_ok )) &&
         grep -Eq '^split (load|get-function) growth over 64 MiB: target=1 observed=1$' "$out/$label-native.log"; then
        args[0]=split-tight
        run "$label-tight" '^split tight (load|get-function): .*target=1 ret=2 handle=0$' \
          CUDA_MODULE_LOADING="$loading" LD_PRELOAD="$lib" "$probes/probe_library_residency" "${args[@]}" || true
      else
        echo "BLOCKED $label-tight (native peer growth was not demonstrated)"
        failed=1
      fi
    done
  done
  if run "$order-conditional-native" 'conditional devices: root=0 body=1' "$probes/probe_graph_stack_owner" cond-dual; then
    run "$order-conditional-tight" 'tight admission ok=1' LD_PRELOAD="$lib" "$probes/probe_graph_stack_owner" cond-dual tight || true
  else
    echo "BLOCKED $order-conditional-tight (native conditional execution prerequisite)"
  fi
  for abi in direct proc proc-v1; do
    run "$order-green-$abi-native" 'green devices: current=0 target=1' "$probes/probe_green_ctx_quota" native "$abi" dual || true
    run "$order-green-$abi-fixed" 'green devices: current=0 target=1' LD_PRELOAD="$lib" \
      "$probes/probe_green_ctx_quota" fixed "$abi" dual || true
  done
  sm_ok=1
  run "$order-sm-control" 'GraphExecUpdate with device 1 current -> 0' LD_PRELOAD="$lib" "$probes/probe_launch_device" || sm_ok=0
  core_a=100 core_b=100
  if [[ $slot == 0 ]]; then core_a=10; else core_b=10; fi
  run "$order-sm-limited" 'GraphExecUpdate with device 1 current -> 0' LD_PRELOAD="$lib" \
    CUDA_CORE_LIMIT_0="$core_a" CUDA_CORE_LIMIT_1="$core_b" VGPU_PROBE_EXEC_CORE_LIMIT=10 \
    "$probes/probe_launch_device" || sm_ok=0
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
    }' "$out/$order-sm-control.log" "$out/$order-sm-limited.log" >"$out/$order-sm-rate.log" && (( sm_ok )); then
    echo "PASS $order-sm-rate"
  else
    echo "INCOMPLETE $order-sm-rate (limited graph rate must be below 100/100 control)"
    failed=1
  fi
done
exit "$failed"
