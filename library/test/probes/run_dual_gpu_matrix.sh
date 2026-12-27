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
if command -v nvcc >/dev/null; then
  nvcc --version
elif [[ -x ${CUDA_HOME:-/usr/local/cuda}/bin/nvcc ]]; then
  "${CUDA_HOME:-/usr/local/cuda}/bin/nvcc" --version
else
  echo 'INCOMPLETE: CUDA toolkit version could not be verified (set CUDA_HOME)'
  exit 1
fi
lib_link=/etc/vgpu-manager/driver/libvgpu-control.so
if mountpoint -q /etc/vgpu-manager && [[ ! -e $lib_link && ! -L $lib_link ]]; then
  mkdir -p "$(dirname "$lib_link")"
  ln -s "$lib" "$lib_link"
  trap 'rm -f -- "$lib_link"' EXIT
elif [[ $(readlink -f "$lib_link") != "$lib" ]]; then
  echo 'INCOMPLETE: mount a fresh private /etc/vgpu-manager for the library under test'
  exit 1
fi
mkdir -p "$out/vulkan"
python3 - "$lib" "$out/vulkan/layer.json" <<'PY'
import json
import sys

with open(sys.argv[2], 'w') as manifest:
    json.dump({'file_format_version': '1.2.0', 'layer': {
        'name': 'VK_LAYER_VGPU_MANAGER_vgpu', 'type': 'INSTANCE',
        'library_path': sys.argv[1], 'api_version': '1.4.370',
        'implementation_version': '1', 'description': 'vgpu-manager test layer',
    }}, manifest)
PY

physical_mib=()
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
  IFS=, read -r _ _ total _ <<< "$row"
  physical_mib+=("$((total))")
done

export NVIDIA_VISIBLE_DEVICES="$gpu_a,$gpu_b" MANAGER_VISIBLE_DEVICES="$gpu_a,$gpu_b"
export MANAGER_COMPATIBILITY_MODE=0 VGPU_REMOTE_MODE=0 VMEMORY_NODE_ENABLED=1 CUDA_MEM_RATIO=1
# Keep host slot quotas tied to UUIDs while reversing CUDA ordinals.
export CUDA_MEM_LIMIT=3072m CUDA_MEM_LIMIT_0=3072m CUDA_MEM_LIMIT_1=2560m
export CUDA_MEM_OVERSOLD=0 CUDA_MEM_OVERSOLD_0=0 CUDA_MEM_OVERSOLD_1=0 CUDA_MEM_RATIO_0=1 CUDA_MEM_RATIO_1=1
export CUDA_CORE_LIMIT=100 CUDA_CORE_LIMIT_0=100 CUDA_CORE_LIMIT_1=100
failed=0
run() {
  local label=$1 marker=$2 rc=0 rejection
  shift 2
  # The previous process may have cached different limits (e.g. SM 100 vs 10).
  rm -f -- "$config" || exit 1
  timeout -k 5 180 env LC_ALL=C "$@" >"$out/$label.log" 2>&1 || rc=$?
  printf '%s\t%d\n' "$label" "$rc" >>"$out/exit-codes.tsv"
  if (( rc == 0 )) && grep -Eq "$marker" "$out/$label.log"; then
    echo "PASS $label"
    return 0
  else
    if [[ $label == *-conditional-native ]] &&
      rejection=$(grep -Em1 '^(handle create|add conditional|body kernel|instantiate|launch) ret=[1-9][0-9]*' "$out/$label.log"); then
      echo "NATIVE-BLOCKED $label rc=$rc ($rejection)"
    elif (( rc == 77 )); then
      echo "SKIP $label (required for acceptance)"
    else
      echo "FAIL $label rc=$rc (required marker: $marker)"
    fi
    failed=1
  fi
  return 1
}

check_oom_metrics() {
  local log=$1 reason=$2 first_slot=$3
  awk -v reason="$reason" -v first="$first_slot" '
    /^oom begin: ordinal=[01]$/ { active=1; slot=($0 ~ /0$/ ? first : 1-first); next }
    /^oom end: ordinal=[01]$/ { active=0; next }
    /metric=oom_(total_limit|driver_return) / {
      if (active && $0 ~ ("metric=" reason " host_device=" slot " total=1$")) {
        seen[slot]++
      } else bad++
    }
    END { exit !(seen[0] == 1 && seen[1] == 1 && !bad) }
  ' "$log"
}

check_vulkan() {
  local log=$1 vk_uuid=$2 cuda_uuid=${3:-} cuda_ordinal=${4:-}
  grep -Fq " vk_uuid=$vk_uuid" "$log" &&
    awk '/^SUMMARY submits=[1-9]/ { split($5, t, "="); if (t[2] + 0 > 0) ok=1 }
         END { exit !ok }' "$log" &&
    if [[ -n $cuda_uuid ]]; then
      grep -Fxq "ENV cuda_ordinal=$cuda_ordinal cuda_uuid=$cuda_uuid" "$log" &&
        grep -Eq '^RESULT MIXED kernels=[1-9][0-9]*$' "$log" &&
        grep -Eq '^SEC .*cuda_kernels=[1-9][0-9]*' "$log"
    else
      grep -Fxq 'RESULT MIXED kernels=0' "$log"
    fi
}

check_vulkan_throttle() {
  local disabled=$1 limited=$2 slot=$3
  awk -v slot="$slot" '
    /^SUMMARY / {
      for (i = 2; i <= NF; ++i)
        if ($i ~ /^submits_per_s=[0-9]+([.][0-9]+)?$/) {
          samples[FILENAME]++
          rate[FILENAME] = substr($i, 15) + 0
        }
    }
    /metric=(kernel_rate_limit_hit|gap_throttle) / {
      if (FILENAME == ARGV[2] && $0 ~ ("metric=kernel_rate_limit_hit host_device=" slot " total=[1-9][0-9]*$"))
        hits++
      else bad++
    }
    END {
      printf "Vulkan submits/s: disabled=%.1f limited=%.1f, throttle samples=%d unexpected=%d\n",
             rate[ARGV[1]], rate[ARGV[2]], hits, bad
      exit !(samples[ARGV[1]] == 1 && samples[ARGV[2]] == 1 &&
             rate[ARGV[2]] > 0 && rate[ARGV[2]] < rate[ARGV[1]] && hits && !bad)
    }
  ' "$disabled" "$limited"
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
  for oom in total_limit driver_return; do
    limit_a=$((physical_mib[0] + 1024)) limit_b=$((physical_mib[1] + 1024))
    req_first=$((physical_mib[slot] + 1)) req_second=$((physical_mib[1-slot] + 1))
    quota_first=$((physical_mib[slot] + 1024)) quota_second=$((physical_mib[1-slot] + 1024))
    label="$order-oom-$oom"
    native_totals=()
    if [[ $oom == total_limit ]]; then
      limit_a=3072 limit_b=2560
      quota_first=$first_quota quota_second=$second_quota
      req_first=$((first_quota + 1)) req_second=$((second_quota + 1))
    else
      if ! run "$label-native" '^dual OOM controls: PASS$' \
        "$probes/probe_dual_device_quota" "$first" native "$second" native metrics "$req_first" "$req_second"; then
        echo "BLOCKED $label (native OOM control prerequisite)"
        continue
      fi
      mapfile -t native_totals < <(sed -nE 's/^device=[01] uuid_match=1 quota=([1-9][0-9]*) .*/\1/p' "$out/$label-native.log")
      if (( ${#native_totals[@]} != 2 )); then
        echo "FAIL $label (missing native CUDA totals)"
        failed=1
        continue
      fi
    fi
    if run "$label-api" '^dual OOM controls: PASS$' LD_PRELOAD="$lib" LOGGER_LEVEL=3 \
      CUDA_MEM_LIMIT_0="${limit_a}m" CUDA_MEM_LIMIT_1="${limit_b}m" \
      "$probes/probe_dual_device_quota" "$first" "$quota_first" "$second" "$quota_second" \
      metrics "$req_first" "$req_second" "${native_totals[@]}" &&
      check_oom_metrics "$out/$label-api.log" "oom_$oom" "$slot"; then
      echo "PASS $label (one event per host slot; slots 0/1 = $gpu_a/$gpu_b)"
    else
      echo "FAIL $label (expected exactly one matching event per host slot and no other OOM event)"
      failed=1
    fi
  done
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
  run "$order-sm-control" 'GraphExecUpdate with device 1 current -> 0' LD_PRELOAD="$lib" LOGGER_LEVEL=3 "$probes/probe_launch_device" || sm_ok=0
  core_a=100 core_b=100
  if [[ $slot == 0 ]]; then core_a=10; else core_b=10; fi
  run "$order-sm-limited" 'GraphExecUpdate with device 1 current -> 0' LD_PRELOAD="$lib" LOGGER_LEVEL=4 \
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
  if (( sm_ok )) &&
    grep -Fq "cuda device 0 => host device $slot" "$out/$order-sm-limited.log" &&
    grep -Fq "cuda device 1 => host device $((1-slot))" "$out/$order-sm-limited.log" &&
    ! grep -Eq 'metric=(gap_throttle|kernel_rate_limit_hit) ' "$out/$order-sm-control.log" &&
    grep -Fq "metric=gap_throttle host_device=$slot " "$out/$order-sm-limited.log" &&
    ! grep -Eq "metric=(gap_throttle|kernel_rate_limit_hit) host_device=$((1-slot)) " "$out/$order-sm-limited.log"; then
    echo "PASS $order-sm-uuid ($first, host slot $slot)"
  else
    echo "FAIL $order-sm-uuid (expected throttle metrics only on $first)"
    failed=1
  fi
  for target in 0 1; do
    vk_uuid=$first cuda_uuid=$second vk_slot=$slot
    if (( target == 1 )); then vk_uuid=$second cuda_uuid=$first vk_slot=$((1-slot)); fi
    for workload in vulkan mixed; do
      args=(RUN_SECONDS=10 DEPTH=1 VK_PROBE_UUID="$vk_uuid")
      checks=("$vk_uuid")
      if [[ $workload == mixed ]]; then
        args+=(MIXED_CUDA_MS=5 MIXED_CUDA_DEV="$((1-target))")
        checks+=("$cuda_uuid" "$((1-target))")
      else
        args+=(MIXED_CUDA_MS=0)
      fi
      label="$order-$workload-vk$target"
      if ! run "$label-native" '^SUMMARY submits=[1-9]' VGPU_VULKAN_DISABLE=1 \
        VK_INSTANCE_LAYERS= "${args[@]}" "$probes/vk_mixed_probe" ||
        ! check_vulkan "$out/$label-native.log" "${checks[@]}"; then
        echo "BLOCKED $label (native Vulkan/CUDA workload prerequisite)"
        failed=1
        continue
      fi
      # Limit Vulkan's physical GPU only. CUDA runs on the other UUID in mixed mode.
      core_a=100 core_b=100
      if (( vk_slot == 0 )); then core_a=30; else core_b=30; fi
      args+=(LD_PRELOAD="$lib" LOGGER_LEVEL=4 VGPU_VULKAN_DISABLE=0 VGPU_VULKAN_MEMORY_LIMIT=1
        VK_ADD_LAYER_PATH="$out/vulkan" VK_INSTANCE_LAYERS=VK_LAYER_VGPU_MANAGER_vgpu
        CUDA_CORE_LIMIT_0="$core_a" CUDA_CORE_LIMIT_1="$core_b")
      if run "$label-core-off" '^SUMMARY submits=[1-9]' "${args[@]}" VGPU_VULKAN_CORE_LIMIT=0 "$probes/vk_mixed_probe" &&
        check_vulkan "$out/$label-core-off.log" "${checks[@]}" &&
        grep -Fq "vulkan physical device $vk_uuid => host device $vk_slot" "$out/$label-core-off.log" &&
        run "$label-core-on" '^SUMMARY submits=[1-9]' "${args[@]}" VGPU_VULKAN_CORE_LIMIT=1 "$probes/vk_mixed_probe" &&
        check_vulkan "$out/$label-core-on.log" "${checks[@]}" &&
        grep -Fq "vulkan physical device $vk_uuid => host device $vk_slot" "$out/$label-core-on.log" &&
        check_vulkan_throttle "$out/$label-core-off.log" "$out/$label-core-on.log" "$vk_slot" >"$out/$label-throttle.log"; then
        echo "PASS $label (throttle only on Vulkan UUID $vk_uuid, host slot $vk_slot)"
      else
        echo "FAIL $label (completion, host-slot mapping, throttle metric and reduced rate required)"
        failed=1
      fi
    done
  done
done
exit "$failed"
