#!/usr/bin/env bash
set -euo pipefail
cd "${VGPU_MIGRATION_LAB_DIR:-/root/vgpu-migration-lab}"
root=$PWD
tool=$root/cuda-checkpoint
pid=
cleanup() {
    if [[ -n $pid && $(readlink "/proc/$pid/exe" || :) == "$root/probe_checkpoint" ]]; then
        kill -KILL "$pid" 2>/dev/null || :
    fi
}
trap cleanup EXIT

action=$1
output=$(mktemp -d "$root/process-$action.XXXXXX")
echo "experiment=$output"
if [[ $action == self ]]; then
    timeout 30 env LD_PRELOAD="$root/checkpoint-hook.so" ./probe_checkpoint self
    exit
fi

setsid env LD_PRELOAD="$root/checkpoint-hook.so" "$root/probe_checkpoint" >"$output/probe.log" 2>&1 </dev/null &
pid=$!
for ((attempt=0; attempt<50; attempt++)); do
    if grep -q '^verified ' "$output/probe.log"; then break; fi
    kill -0 "$pid"
    sleep .1
done
grep -m1 '^verified ' "$output/probe.log"

if [[ $action == external ]]; then
    "$tool" --action lock --pid "$pid" --timeout 5000
    "$tool" --action checkpoint --pid "$pid"
    "$tool" --get-state --pid "$pid"
    nvidia-smi --query-compute-apps=pid,used_gpu_memory --format=csv,noheader
    "$tool" --action restore --pid "$pid"
    "$tool" --action unlock --pid "$pid"
    "$tool" --get-state --pid "$pid"
else
    criu=$root/criu-clean/criu/criu
    plugins=$root/criu-clean/plugins/cuda
    mkdir "$output/images"
    export PATH="$root:$PATH"
    backend=$action
    dump_options=()
    if [[ $action == driver-api-source-resume ]]; then
        backend=driver-api
        dump_options+=(--leave-running)
    fi
    opts=(--no-default-config --libdir "$plugins" --shell-job -D "$output/images" -v4
          --plugin-option="cuda_plugin.backend=$backend")
    "$criu" dump "${opts[@]}" "${dump_options[@]}" -t "$pid" -o "$output/dump.log" || {
        tail -30 "$output/dump.log"
        exit 1
    }
    restore_map=()
    if [[ $action == driver-api ]]; then
        restore_map+=(--plugin-option=cuda_plugin.device-map=auto)
    fi
    if [[ $action == driver-api-source-resume ]]; then
        "$tool" --get-state --pid "$pid" | grep -x running
        grep -Ei 'backend|success' "$output/dump.log" | tail -12 || :
    else
        "$criu" restore "${opts[@]}" "${restore_map[@]}" -d -o "$output/restore.log" || {
            tail -30 "$output/restore.log"
            exit 1
        }
        grep -Ei 'backend|success' "$output/dump.log" "$output/restore.log" | tail -18 || :
    fi
fi
count=$(grep -c '^verified ' "$output/probe.log")
for ((attempt=0; attempt<50; attempt++)); do
    if [[ $(grep -c '^verified ' "$output/probe.log") -gt $count ]]; then break; fi
    sleep .1
done
test "$(grep -c '^verified ' "$output/probe.log")" -gt "$count"
tail -8 "$output/probe.log"
if grep -q '^checkpoint_hook ' "$output/probe.log"; then
    echo "unexpected checkpoint symbol interception in target process"
    exit 1
fi
