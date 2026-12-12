#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

cd "${VGPU_MIGRATION_LAB_DIR:-/root/vgpu-dual-lab}"
lab=$PWD
mode=${1:?external, driver-api, or cuda-checkpoint}
layout=${2:?one, both, idle, split, shared, both-workers, masked, or reversed}
mapping=${3:-swap}
out=$(mktemp -d "$lab/$mode-$layout-$mapping.XXXXXX")
echo "experiment=$out"
mapfile -t gpu < <(nvidia-smi --query-gpu=uuid --format=csv,noheader)
[[ ${#gpu[@]} -eq 2 ]]

export CUDA_DEVICE_ORDER=PCI_BUS_ID
case "$layout" in
    one) source_view=${gpu[0]}; target_view=${gpu[1]} ;;
    both|idle|split|shared|both-workers|masked|reversed)
        source_view=${gpu[0]},${gpu[1]}; target_view=${gpu[1]},${gpu[0]} ;;
    *) exit 2 ;;
esac
case "$mapping" in
    same) target_view=$source_view; device_map=${gpu[0]}=${gpu[0]} ;;
    nomap) target_view=$source_view; device_map= ;;
    swap) device_map=${gpu[0]}=${gpu[1]} ;;
    full-swap) device_map=${gpu[0]}=${gpu[1]},${gpu[1]}=${gpu[0]} ;;
    omitted) device_map= ;;
    incomplete) [[ $layout != one ]]; device_map=${gpu[0]}=${gpu[1]} ;;
    *) exit 2 ;;
esac
if [[ $layout != one ]]; then
    case "$mapping" in
        same) device_map+=,${gpu[1]}=${gpu[1]} ;;
        swap) device_map+=,${gpu[1]}=${gpu[0]} ;;
    esac
fi

logs=("$out/worker-0.log")
case "$layout" in
    split|shared|both-workers|masked|reversed)
        views=("$source_view" "$source_view")
        first=0
        case "$layout" in
            split) second=(1) ;;
            shared) second=(0 1) ;;
            both-workers) first='0 1'; second=(0 1) ;;
            masked) views=("${gpu[@]}"); second=(0) ;;
            reversed) views[1]=$target_view; second=(0) ;;
        esac
        setsid bash -c '
        out=$1; view0=$2; view1=$3
        read -r -a first <<< "$4"
        shift 4
        CUDA_VISIBLE_DEVICES="$view0" ./probe_device_view "${first[@]}" > "$out/worker-0.log" 2>&1 &
        CUDA_VISIBLE_DEVICES="$view1" ./probe_device_view "$@" > "$out/worker-1.log" 2>&1 &
        wait
        ' bash "$out" "${views[@]}" "$first" "${second[@]}" >"$out/supervisor.log" 2>&1 </dev/null &
        logs+=("$out/worker-1.log")
        ;;
    *)
        ordinals=(0)
        [[ $layout != both ]] || ordinals+=(1)
        setsid env CUDA_VISIBLE_DEVICES="$source_view" "$lab/probe_device_view" "${ordinals[@]}" \
            >"$out/worker-0.log" 2>&1 </dev/null &
        ;;
esac
root_pid=$!
trap 'kill -KILL -- "-$root_pid" 2>/dev/null || true' EXIT

wait_for_tick() {
    local log=$1 minimum=$2
    for ((attempt=0; attempt<80; attempt++)); do
        if [[ -f $log ]] && [[ $(grep -c '^verified ' "$log" || :) -gt $minimum ]]; then return 0; fi
        sleep .25
    done
    tail -12 "$log"
    return 1
}
for log in "${logs[@]}"; do wait_for_tick "$log" 0; done
snapshot() {
    nvidia-smi --query-compute-apps=gpu_uuid,pid,used_gpu_memory --format=csv,noheader >"$out/$1.csv"
    cat "$out/$1.csv"
}
snapshot before

if [[ $mode == external ]]; then
    [[ ${#logs[@]} -eq 1 ]]
    timeout 20 ./cuda-checkpoint --action lock --pid "$root_pid" --timeout 5000
    timeout 30 ./cuda-checkpoint --action checkpoint --pid "$root_pid"
    snapshot checkpointed
    restore=(./cuda-checkpoint --action restore --pid "$root_pid")
    [[ -z $device_map ]] || restore+=(--device-map "$device_map")
    if [[ ${VGPU_MIGRATION_EXTERNAL_RESTORE_VIEW:-} == target ]]; then
        restore=(env CUDA_VISIBLE_DEVICES="$target_view" "${restore[@]}")
    fi
    if timeout 30 "${restore[@]}" >"$out/restore.log" 2>&1; then
        timeout 20 ./cuda-checkpoint --action unlock --pid "$root_pid"
    else
        cat "$out/restore.log"
        ./cuda-checkpoint --get-state --pid "$root_pid"
        exit 3
    fi
else
    criu=${VGPU_MIGRATION_CRIU:-$lab/criu-src/criu/criu}
    plugins=${VGPU_MIGRATION_CRIU_PLUGINS:-$lab/criu-src/plugins/cuda}
    mkdir "$out/images"
    export PATH="$lab:$PATH"
    opts=(--no-default-config --libdir "$plugins" --shell-job -D "$out/images" -v4
          --plugin-option="cuda_plugin.backend=$mode")
    CUDA_VISIBLE_DEVICES="$source_view" timeout 60 "$criu" dump "${opts[@]}" -t "$root_pid" -o "$out/dump.log" || {
        tail -30 "$out/dump.log"
        exit 3
    }
    snapshot checkpointed
    restore=()
    [[ -z $device_map ]] || restore+=(--plugin-option="cuda_plugin.device-map=$device_map")
    CUDA_VISIBLE_DEVICES="$target_view" timeout 60 "$criu" restore "${opts[@]}" "${restore[@]}" -d -o "$out/restore.log" || {
        tail -35 "$out/restore.log"
        exit 3
    }
fi

for log in "${logs[@]}"; do
    count=$(grep -c '^verified ' "$log")
    wait_for_tick "$log" "$count"
    head -4 "$log"
    tail -5 "$log"
done
snapshot restored
