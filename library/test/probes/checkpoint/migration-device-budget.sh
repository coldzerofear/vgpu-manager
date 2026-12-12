#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

cd "${VGPU_MIGRATION_LAB_DIR:-/root/vgpu-dual-lab}"
lab=$PWD
library=$(realpath "${1:?path to built vGPU library}")
destination=${2:-fit}
out=$(mktemp -d "$lab/budget-$destination.XXXXXX")
echo "experiment=$out library=$library"
mapfile -t gpu < <(nvidia-smi --query-gpu=uuid --format=csv,noheader)
[[ ${#gpu[@]} -eq 2 ]]
mkdir -p "$out/sandbox/config" "$out/sandbox/.host_proc" "$out/tmp" /etc/vgpu-manager
config=$out/sandbox/config/vgpu.config
cgroup=/sys/fs/cgroup/vgpu-$(basename "$out")
mkdir "$cgroup"
pid=
cleanup() {
    if [[ -n $pid ]]; then
        kill -KILL -- "-$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi
    rmdir "$cgroup" 2>/dev/null || true
}
trap cleanup EXIT
./migration-target-config "$config" create source 0 "${gpu[0]}" 512 1 "${gpu[1]}" 768

setsid unshare --mount --propagation private bash -euc '
    mount --bind "$1/sandbox" /etc/vgpu-manager
    mount --bind /proc /etc/vgpu-manager/.host_proc
    mount --bind "$1/tmp" /tmp
    printf "%s\n" "$$" > "$4/cgroup.procs"
    exec env CUDA_VISIBLE_DEVICES="$2" LD_PRELOAD="$3" ./probe_device_view 0 1
' sh "$out" "${gpu[0]},${gpu[1]}" "$library" "$cgroup" >"$out/worker.log" 2>&1 </dev/null &
pid=$!

wait_for_tick() {
    for ((attempt=0; attempt<80; attempt++)); do
        if [[ -f $out/worker.log ]] && [[ $(grep -c '^verified ' "$out/worker.log" || :) -gt $1 ]]; then return 0; fi
        sleep .25
    done
    tail -25 "$out/worker.log"
    return 1
}
wait_for_tick 0
head -16 "$out/worker.log"
if [[ ${VGPU_MIGRATION_PROBE_KERNEL:-0} == 1 ]]; then
    ./migration-target-config "$out/tmp/.sm_node/sm_node.config" sm-state | tee "$out/sm-before.log"
fi
timeout 20 ./cuda-checkpoint --action lock --pid "$pid" --timeout 5000
timeout 30 ./cuda-checkpoint --action checkpoint --pid "$pid"

case "$destination" in
    fit) quota=640 ;;
    under) quota=128 ;;
    *) exit 2 ;;
esac
# Change the stopped process's mapped config in place. This isolates index and
# budget behavior. CRIU's target mount and inode handling is a separate test.
./migration-target-config "$config" create destination 2 "${gpu[1]}" "$quota" 3 "${gpu[0]}" 896
timeout 30 ./cuda-checkpoint --action restore --pid "$pid" --device-map "${gpu[0]}=${gpu[1]},${gpu[1]}=${gpu[0]}"
timeout 20 ./cuda-checkpoint --action unlock --pid "$pid"
count=$(grep -c '^verified ' "$out/worker.log")
wait_for_tick "$count"
tail -12 "$out/worker.log"
if [[ ${VGPU_MIGRATION_PROBE_KERNEL:-0} == 1 ]]; then
    ./migration-target-config "$out/tmp/.sm_node/sm_node.config" sm-state | tee "$out/sm-restored.log"
fi
nvidia-smi --query-compute-apps=gpu_uuid,pid,used_gpu_memory --format=csv,noheader

for request in 128 256; do
    status=0
    nsenter --target "$pid" --mount bash -euc '
        printf "%s\n" "$$" > "$1/cgroup.procs"
        exec env CUDA_VISIBLE_DEVICES="$2" LD_PRELOAD="$3" "$4" budget 0 "$5"
    ' sh "$cgroup" "${gpu[1]},${gpu[0]}" "$library" "$lab/probe_device_view" "$((request * 1024 * 1024))" || status=$?
    [[ $status -eq 0 || $status -eq 2 ]] || exit "$status"
done
