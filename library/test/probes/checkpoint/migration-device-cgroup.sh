#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

cd "${VGPU_MIGRATION_LAB_DIR:-/root/vgpu-dual-lab}"
lab=$PWD
mode=${1:?external or driver-api}
mapping=${2:-subset}
out=$(mktemp -d "$lab/cgroup-$mode-$mapping.XXXXXX")
echo "experiment=$out"
mapfile -t gpu < <(nvidia-smi --query-gpu=uuid --format=csv,noheader)
[[ ${#gpu[@]} -eq 2 ]]

properties=(--property=DevicePolicy=closed '--property=DeviceAllow=/dev/nvidiactl rw'
            '--property=DeviceAllow=/dev/nvidia-uvm rw' '--property=DeviceAllow=/dev/nvidia-uvm-tools rw')
source=vgpu-$(basename "$out" | tr . -)-source
target=${source%-source}-target
trap 'systemctl stop "$source" "$target" >/dev/null 2>&1 || true' EXIT

systemd-run --quiet --unit "$source" "${properties[@]}" '--property=DeviceAllow=/dev/nvidia0 rw' \
    --property="StandardOutput=file:$out/worker.log" --property=StandardError=inherit \
    --setenv="CUDA_VISIBLE_DEVICES=${gpu[0]}" "$lab/probe_device_view" 0
for ((attempt=0; attempt<80; attempt++)); do
    if grep -qs '^verified ' "$out/worker.log"; then break; fi
    sleep .25
done
grep -m1 '^verified ' "$out/worker.log"
pid=$(systemctl show -P MainPID "$source")
systemctl show -P DeviceAllow "$source"
device_map=${gpu[0]}=${gpu[1]}
case "$mapping" in
    subset) ;;
    full) device_map+=,${gpu[1]}=${gpu[0]} ;;
    *) exit 2 ;;
esac

if [[ $mode == external ]]; then
    timeout 20 ./cuda-checkpoint --action lock --pid "$pid" --timeout 5000
    timeout 30 ./cuda-checkpoint --action checkpoint --pid "$pid"
    systemctl set-property --runtime "$source" DeviceAllow= 'DeviceAllow=/dev/nvidiactl rw' \
        'DeviceAllow=/dev/nvidia-uvm rw' 'DeviceAllow=/dev/nvidia-uvm-tools rw' 'DeviceAllow=/dev/nvidia1 rw'
    systemctl show -P DeviceAllow "$source"
    if timeout 30 ./cuda-checkpoint --action restore --pid "$pid" --device-map "$device_map"; then
        timeout 20 ./cuda-checkpoint --action unlock --pid "$pid"
    else
        ./cuda-checkpoint --get-state --pid "$pid"
        exit 3
    fi
elif [[ $mode == driver-api ]]; then
    criu=${VGPU_MIGRATION_CRIU:-$lab/criu-src/criu/criu}
    plugins=${VGPU_MIGRATION_CRIU_PLUGINS:-$lab/criu-src/plugins/cuda}
    mkdir "$out/images"
    opts=(--no-default-config --libdir "$plugins" --shell-job --manage-cgroups=ignore -D "$out/images" -v4
          --plugin-option=cuda_plugin.backend=driver-api)
    CUDA_VISIBLE_DEVICES=${gpu[0]} timeout 60 "$criu" dump "${opts[@]}" -t "$pid" -o "$out/dump.log" || {
        tail -35 "$out/dump.log"
        exit 3
    }
    systemd-run --quiet --unit "$target" "${properties[@]}" '--property=DeviceAllow=/dev/nvidia1 rw' \
        --property=Type=oneshot --property=RemainAfterExit=yes --setenv="CUDA_VISIBLE_DEVICES=${gpu[1]}" \
        /usr/bin/timeout 60 "$criu" restore "${opts[@]}" -d --pidfile "$out/restore.pid" -o "$out/restore.log" \
        --plugin-option="cuda_plugin.device-map=$device_map" || {
        tail -35 "$out/restore.log"
        exit 3
    }
    pid=$(cat "$out/restore.pid")
    grep -Fq "/$target.service" "/proc/$pid/cgroup"
    systemctl show -P DeviceAllow "$target"
else
    exit 2
fi

for ((attempt=0; attempt<30; attempt++)); do
    if grep -q "^data ordinal=0 ctx_uuid=${gpu[1]} " "$out/worker.log"; then break; fi
    sleep .25
done
grep "^data ordinal=0 ctx_uuid=${gpu[1]} " "$out/worker.log"
nvidia-smi --query-compute-apps=gpu_uuid,pid,used_gpu_memory --format=csv,noheader >"$out/restored.csv"
grep -F "${gpu[1]}, $pid," "$out/restored.csv"
