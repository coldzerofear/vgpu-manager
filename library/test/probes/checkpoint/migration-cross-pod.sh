#!/usr/bin/env bash
set -euo pipefail
cd "${VGPU_MIGRATION_LAB_DIR:-/root/vgpu-migration-lab}"
ns=vgpu-migration-lab
state_case=${VGPU_MIGRATION_TARGET_STATE:-normal}
target_config_dir=target-config
case $state_case in normal|slot|client|ledger) ;; *) exit 2 ;; esac
workers=${VGPU_MIGRATION_WORKERS:-1}
if [[ $workers != 1 ]]; then
    [[ $workers == 2 && ${VGPU_MIGRATION_NVML_FIRST:-0} == 0 ]]
    [[ $state_case == normal || ( $state_case == client && ${VGPU_MIGRATION_PID_PUBLISH:-late} == early &&
        ${VGPU_MIGRATION_RESTORE_REJECT:-0} == 0 ) ]]
fi
run=$(mktemp -d "$PWD/pod-share/cross.XXXXXX")
job=/lab/${run##*/}
chmod 700 "$run"
mkdir "$run/images"
echo "experiment=${run##*/}"

k() { kubectl -n "$ns" exec "$@"; }
select_library() {
    if [[ ${VGPU_MIGRATION_USE_BUILT_LIBRARY:-0} != 1 ]]; then return; fi
    k "$1" -- sh -eu -c '
        target=/etc/vgpu-manager/driver/libvgpu-control.so
        grep -Fx "$target" /etc/ld.so.preload
        awk -v target="$target" '\''$5 == target && $0 !~ / shared:/ {found=1} END {exit !found}'\'' /proc/self/mountinfo
        mount --bind "/lab/tool/$1" "$target"
        cmp "/lab/tool/$1" "$target"
        sha256sum "$target"
    ' sh "${VGPU_MIGRATION_LIBRARY:-vgpu-baseline.so}"
}
cleanup() {
    for pair in "source:source.pid" "destination:restore.pid"; do
        role=${pair%:*}
        file=${pair#*:}
        if [[ -s "$run/$file" ]]; then
            if ! kubectl -n "$ns" get pod "$role" >/dev/null 2>&1; then continue; fi
            k "$role" -- sh -c '
                for pid; do
                    if [ "$(readlink "/proc/$pid/exe")" = /lab/tool/probe_checkpoint ]; then
                        kill -TERM "$pid"
                    fi
                done
            ' sh "${worker_pids[@]:-$(cat "$run/$file")}" || :
        fi
    done
}
trap cleanup EXIT
destination_free() {
    k destination -- /lab/tool/probe_checkpoint budget 0 | tee /dev/stderr |
        awk -F 'free=| total=' '/^budget /{print $2}'
}
test_config() {
    local mutation=$state_case
    if [[ $state_case == slot && ${VGPU_MIGRATION_POD_IDENTITY:-0} == 1 ]]; then
        mutation=slot-no-marker
    fi
    k destination -- sh -eu -c '
        target=/etc/vgpu-manager/config
        mkdir -m700 "$1/$3"
        cp "$target/vgpu.config" "$1/$3/vgpu.config"
        case $2 in slot|slot-no-marker) /lab/tool/migration-target-config "$1/$3/vgpu.config" "$2" ;; esac
        mount --bind "$1/$3" "$target"
        test "$(stat -c "%d:%i" "$1/$3/vgpu.config")" = "$(stat -c "%d:%i" "$target/vgpu.config")"
    ' sh "$job" "$mutation" "$target_config_dir"
}
prepare_client_config() {
    test_config
    pids_file=$run/$target_config_dir/pids.config
    printf '%s\n' "$source_host_pid" >"$pids_file"
}
container_host_pid() {
    local role=$1 id
    id=$(kubectl -n "$ns" get pod "$role" -o jsonpath='{.status.containerStatuses[0].containerID}')
    crictl inspect "${id#*://}" | jq -er '.info.pid'
}
lookup_host_pid() {
    local anchor=$1 local_pid=$2 ns_inode path host_pid
    ns_inode=$(readlink "/proc/$anchor/ns/pid")
    test -n "$ns_inode"
    for path in /proc/[0-9]*/status; do
        if ! awk -v pid="$local_pid" '$1 == "NSpid:" && $NF == pid {found=1} END {exit !found}' "$path" 2>/dev/null; then
            continue
        fi
        host_pid=${path#/proc/}
        host_pid=${host_pid%/status}
        if [[ $(readlink "/proc/$host_pid/ns/pid" 2>/dev/null) == "$ns_inode" ]]; then
            printf '%s\n' "$host_pid"
            return
        fi
    done
    return 1
}
select_library source
k source -- sh -c '
    cd "$1"
    if [ "$2" = 1 ]; then export VGPU_MIGRATION_NVML_FIRST=1; fi
    if [ "$3" = 1 ]; then export LD_PRELOAD=/lab/tool/checkpoint-hook.so; fi
    if [ "$4" = 2 ]; then
        setsid sh -c '\''
            /lab/tool/probe_checkpoint & first=$!
            /lab/tool/probe_checkpoint & second=$!
            printf "%s\n" "$first" "$second" >workers.pid
            wait "$first"
            wait "$second"
        '\'' >>probe.log 2>&1 </dev/null &
    else
        setsid /lab/tool/probe_checkpoint >probe.log 2>&1 </dev/null &
    fi
    echo $! >source.pid
' sh "$job" "${VGPU_MIGRATION_NVML_FIRST:-0}" "${VGPU_MIGRATION_TRACE_CHECKPOINT:-0}" "$workers"
for ((attempt=0; attempt<50; attempt++)); do
    if [[ -f $run/probe.log ]]; then
        verified_workers=$(awk '/^verified / {seen[$2]=1} END {print length(seen)}' "$run/probe.log")
        if [[ $verified_workers -eq $workers ]]; then break; fi
    fi
    sleep .1
done
test "$attempt" -lt 50
if [[ $workers == 2 ]]; then
    mapfile -t worker_pids <"$run/workers.pid"
    test "${#worker_pids[@]}" -eq 2
    for worker_pid in "${worker_pids[@]}"; do
        grep -m1 "^verified pid=$worker_pid " "$run/probe.log"
    done
else
    grep -m1 '^verified ' "$run/probe.log"
fi
pid=$(cat "$run/source.pid")
if [[ $state_case == client ]]; then
    source_host_pid=$(lookup_host_pid "$(container_host_pid source)" "$pid")
fi
opts=(--no-default-config --libdir /lab/tool/plugin --shell-job -v4
      --plugin-option=cuda_plugin.backend=driver-api
      -D "$job/images")
k source -- env LD_LIBRARY_PATH=/lab/tool/lib /lab/tool/criu dump "${opts[@]}" -t "$pid" -o "$job/dump.log" || {
    tail -40 "$run/dump.log"
    exit 1
}
count=$(grep -c '^verified ' "$run/probe.log")
nvml_count=$(grep -c '^nvml ' "$run/probe.log" || :)
tick_count=$(grep -c '^cpu tick=' "$run/probe.log" || :)
kubectl -n "$ns" delete pod/source --wait=true --timeout=40s
if ! kubectl -n "$ns" get pod destination >/dev/null 2>&1; then
    bash migration-pods.sh destination
fi
kubectl -n "$ns" wait --for=condition=Ready pod/destination --timeout=90s
select_library destination
before=$(destination_free)
test -n "$before"
request=$((before - 32 * 1024 * 1024))
test "$request" -gt 0
k destination -- /lab/tool/probe_checkpoint budget "$request"
if [[ $state_case == slot ]]; then
    test_config
fi
if [[ $state_case == slot ]]; then
    k destination -- /lab/tool/probe_checkpoint budget 0 | tee "$run/fresh-slot.log"
fi
if [[ $state_case == client ]]; then
    prepare_client_config
    install -m755 migration-post-restore.sh "$run/post-restore.sh"
fi
if [[ $state_case == ledger ]]; then
    k destination -- sh -eu -c '
        target=/tmp/.vmem_node/vmem_node.config
        cp "$target" "$1/target.ledger"
        mount --bind "$1/target.ledger" "$target"
        test "$(stat -c "%d:%i" "$1/target.ledger")" = "$(stat -c "%d:%i" "$target")"
    ' sh "$job"
fi
restore_job() {
    if [[ ${VGPU_MIGRATION_RESTORE_TRANSPORT:-cli} == rpc ]]; then
        cat >"$run/restore-rpc.conf" <<'CONFIG'
libdir /lab/tool/plugin
plugin-option cuda_plugin.backend=driver-api
plugin-option cuda_plugin.device-map=auto
CONFIG
        k destination -- env LD_LIBRARY_PATH=/lab/tool/lib /lab/tool/migration-rpc-restore "$job" || {
            tail -40 "$run/restore.log"
            return 1
        }
        return
    fi
    local args=(restore "${opts[@]}" "$@" --plugin-option=cuda_plugin.device-map=auto
                -d --pidfile "$job/restore.pid" -o "$job/restore.log")
    k destination -- env LD_LIBRARY_PATH=/lab/tool/lib VGPU_MIGRATION_JOB="$job" /lab/tool/criu "${args[@]}" || {
        tail -40 "$run/restore.log"
        return 1
    }
}
start_client_restore() {
    restore_job --action-script "$job/post-restore.sh" &
    restore_job_pid=$!
    for ((attempt=0; attempt<80; attempt++)); do
        if [[ -s "$run/post-restore.pid" ]]; then break; fi
        kill -0 "$restore_job_pid"
        sleep .1
    done
    restored_pid=$(cat "$run/post-restore.pid")
    destination_host_pid=$(lookup_host_pid "$(container_host_pid destination)" "$restored_pid")
    printf 'PID source=%s target=%s local=%s\n' "$source_host_pid" "$destination_host_pid" "$restored_pid"
    test "$source_host_pid" != "$destination_host_pid"
    test "$(grep -c '^verified ' "$run/probe.log")" -eq "$count"
}
publish_client_members() {
    local members=("$destination_host_pid") worker_pid
    if [[ $workers == 2 ]]; then
        for worker_pid in "${worker_pids[@]}"; do
            members+=("$(lookup_host_pid "$target_init" "$worker_pid")")
        done
    fi
    local ordered_members
    ordered_members=$(printf '%s\n' "${members[@]}" | sort -nu)
    test "$(wc -l <<<"$ordered_members")" -eq "${#members[@]}"
    ( flock -x 9; printf '%s\n' "$ordered_members" >"$pids_file"; ) 9<>"$pids_file"
    echo "published ${#members[@]} target TGIDs"
}
if [[ $state_case == client ]]; then
    start_client_restore
    if [[ ${VGPU_MIGRATION_RESTORE_REJECT:-0} == 1 ]]; then
        touch "$run/publish-rejected"
        if wait "$restore_job_pid"; then
            echo "restore unexpectedly succeeded after publication rejection"
            exit 1
        fi
        grep -q 'Aborting restore due to post-restore script' "$run/restore.log"
        if [[ ${VGPU_MIGRATION_RESTORE_TRANSPORT:-cli} == rpc ]]; then
            grep -q 'RPC client reported script error' "$run/restore.log"
        else
            grep -q 'post-restore.sh exited, status=42' "$run/restore.log"
        fi
        test "$(grep -c '^verified ' "$run/probe.log")" -eq "$count"
        test "$(grep -c '^cpu tick=' "$run/probe.log" || :)" -eq "$tick_count"
        test ! -e "$run/restore.pid"
        test ! -e "/proc/$destination_host_pid/exe"
        test -z "$(nvidia-smi --query-compute-apps=pid --format=csv,noheader | grep -Fx "$destination_host_pid" || :)"
        echo "publication rejection stopped restore before application resumed"
        if [[ ${VGPU_MIGRATION_RETRY_AFTER_REJECT:-0} != 1 ]]; then exit 0; fi
        rejected_host_pid=$destination_host_pid
        cp -- "$run/restore.log" "$run/rejected-restore.log"
        if [[ -e /proc/$rejected_host_pid/status ]]; then
            grep '^State:' "/proc/$rejected_host_pid/status"
        fi
        # The old PID namespace can retain a zombie with the image's PID.
        kubectl -n "$ns" delete pod/destination --wait=true --timeout=40s
        bash migration-pods.sh destination
        kubectl -n "$ns" wait --for=condition=Ready pod/destination --timeout=90s
        select_library destination
        destination_free
        target_config_dir=retry-config
        prepare_client_config
        rm -f -- "$run/post-restore.pid" "$run/publish-rejected"
        start_client_restore
        test "$destination_host_pid" != "$rejected_host_pid"
        echo "same checkpoint opened in a fresh destination Pod"
    fi
    for name in /tmp/.vmem_node/vmem_node.config /tmp/.sm_node/sm_node.config; do
        mapped=$(awk -v name="$name" '$NF == name {print $5; exit}' "/proc/$destination_host_pid/maps")
        if [[ -n $mapped ]]; then
            path_inode=$(stat -Lc '%i' "/proc/$destination_host_pid/root$name")
            printf 'mapping %s inode=%s target=%s\n' "$name" "$mapped" "$path_inode"
            test "$mapped" = "$path_inode"
        fi
    done
    # Isolate the PID reader test. CRIU's GPU enumeration helper runs inside
    # this lab Pod and must use the original cgroup-mode configuration.
    pod-share/tool/migration-target-config "$run/$target_config_dir/vgpu.config" client
    if [[ ${VGPU_MIGRATION_PID_PUBLISH:-late} == early || ${VGPU_MIGRATION_RETRY_AFTER_REJECT:-0} == 1 ]]; then
        target_init=$(container_host_pid destination)
        publish_client_members
    fi
    touch "$run/publish-ready"
    wait "$restore_job_pid"
else
    restore_job
fi
for ((attempt=0; attempt<50; attempt++)); do
    if [[ $(grep -c '^verified ' "$run/probe.log") -gt $count ]]; then break; fi
    sleep .1
done
test "$(grep -c '^verified ' "$run/probe.log")" -gt "$count"
if [[ $workers == 2 ]]; then
    for worker_pid in "${worker_pids[@]}"; do
        for ((attempt=0; attempt<50; attempt++)); do
            if awk -v count="$count" -v pid="pid=$worker_pid" '
                /^verified / {if (++verified > count && $2 == pid) found=1} END {exit !found}
            ' "$run/probe.log"; then break; fi
            sleep .1
        done
        test "$attempt" -lt 50
    done
fi
tail -6 "$run/probe.log"
if [[ $workers == 2 ]]; then
    target_init=$(container_host_pid destination)
    worker_used_mib=0
    for worker_pid in "${worker_pids[@]}"; do
        worker_host_pid=$(lookup_host_pid "$target_init" "$worker_pid")
        used_mib=$(nvidia-smi --query-compute-apps=pid,used_gpu_memory --format=csv,noheader,nounits |
            awk -F ', *' -v pid="$worker_host_pid" '$1 == pid {print $2}')
        test "$used_mib" -gt 0
        echo "worker PID $worker_pid uses $used_mib MiB"
        worker_used_mib=$((worker_used_mib + used_mib))
    done
fi
if [[ ${VGPU_MIGRATION_TRACE_CHECKPOINT:-0} == 1 ]]; then
    loaded_probe=$(cat "$run/restore.pid")
    k destination -- sh -eu -c 'grep -q /lab/tool/checkpoint-hook.so "/proc/$1/maps"' sh "$loaded_probe"
    if grep -q '^checkpoint_hook ' "$run/probe.log"; then
        echo "target process called the checkpoint interposer"
        exit 1
    fi
    echo "checkpoint interposer mapped in target process; zero checkpoint calls"
fi
if [[ ${VGPU_MIGRATION_POD_IDENTITY:-0} == 1 ]]; then
    test "$(grep -c 'migration probe detected the target Pod identity' "$run/probe.log")" -eq 1
fi
if [[ ${VGPU_MIGRATION_NVML_FIRST:-0} == 1 ]]; then
    first_nvml=$(grep '^nvml ' "$run/probe.log" | sed -n "$((nvml_count + 1))p")
    expected_nvml_total=$((${VGPU_MIGRATION_DEST_MIB:-512} * 1024 * 1024))
    nvml_host_pid=$(lookup_host_pid "$(container_host_pid destination)" "$(cat "$run/restore.pid")")
    used_mib=$(nvidia-smi --query-compute-apps=pid,used_gpu_memory --format=csv,noheader,nounits |
        awk -F ', *' -v pid="$nvml_host_pid" '$1 == pid {print $2}')
    test "$used_mib" -gt 0
    expected_used=$((used_mib * 1024 * 1024))
    echo "expected_nvml_total=$expected_nvml_total first_restored_$first_nvml"
    k destination -- /lab/tool/probe_checkpoint nvml | tee "$run/fresh-nvml.log"
    if [[ ${VGPU_MIGRATION_EXPECT_STALE_NVML:-0} == 1 ]]; then
        [[ -n $first_nvml && $first_nvml != *" total=$expected_nvml_total" ]]
    else
        [[ $first_nvml == *" total=$expected_nvml_total" ]]
        [[ $first_nvml == *" used=$expected_used "* ]]
    fi
    grep -q " used=$expected_used .* total=$expected_nvml_total$" "$run/fresh-nvml.log"
fi
if [[ $state_case != normal ]]; then
    expected_total=$((${VGPU_MIGRATION_DEST_MIB:-512} * 1024 * 1024))
    first_restored=$(grep '^verified ' "$run/probe.log" | sed -n "$((count + 1))p")
    echo "expected_total=$expected_total recovered=$first_restored"
    if [[ $state_case == slot && ${VGPU_MIGRATION_EXPECT_REBIND:-0} != 1 ]]; then
        awk -v expected="$expected_total" '$0 ~ ("total=" expected "$") {found=1} END {exit !found}' "$run/fresh-slot.log"
        [[ $first_restored != *" total=$expected_total" ]]
        exit
    fi
    if [[ $state_case == ledger ]]; then
        restored_pid=$(cat "$run/restore.pid")
        k destination -- sh -eu -c 'grep -F /tmp/.vmem_node/vmem_node.config "/proc/$1/maps"' sh "$restored_pid"
        vmem_bytes=$((32 * 1024 * 1024))
        pod-share/tool/migration-target-config "$run/target.ledger" ledger "$restored_pid" "$vmem_bytes"
        before_seed=$(awk -F 'free=| total=' '{print $2}' <<<"$first_restored")
        for ((attempt=0; attempt<50; attempt++)); do
            restored=$(grep '^verified ' "$run/probe.log" | tail -1)
            if [[ $restored == *"free=$((before_seed - vmem_bytes)) total=$expected_total" ]]; then
                echo "target_ledger_bytes=$vmem_bytes verified=$restored"
                exit 0
            fi
            sleep .1
        done
        tail -10 "$run/probe.log"
        exit 1
    fi
    if [[ $state_case == client && ${VGPU_MIGRATION_PID_PUBLISH:-late} == late &&
          ${VGPU_MIGRATION_RETRY_AFTER_REJECT:-0} != 1 ]]; then
        [[ $first_restored == *"free=$expected_total total=$expected_total" ]]
        ( flock -x 9; printf '%s\n' "$destination_host_pid" >"$pids_file"; ) 9<>"$pids_file"
        sleep 2
    fi
    if [[ $state_case == client ]]; then
        if [[ $workers == 2 ]]; then
            expected_free=$((expected_total - worker_used_mib * 1024 * 1024))
            for worker_pid in "${worker_pids[@]}"; do
                worker_first=$(awk -v count="$count" -v pid="pid=$worker_pid" '
                    /^verified / && ++verified > count && $2 == pid {print; exit}
                ' "$run/probe.log")
                echo "first_restored_$worker_first"
                [[ $worker_first == *"free=$expected_free total=$expected_total" ]]
            done
            exit
        fi
        restored=$(grep '^verified ' "$run/probe.log" | tail -1)
        echo "published=$restored"
        [[ $restored == *" total=$expected_total" && $restored != *"free=$expected_total "* ]]
        exit
    fi
fi
after=$(destination_free)
nvidia-smi --query-compute-apps=pid,used_gpu_memory --format=csv,noheader
if [[ $workers == 2 ]]; then
    test "$((before - after))" -eq "$((worker_used_mib * 1024 * 1024))"
fi
test "$after" -lt "$request"
if k destination -- /lab/tool/probe_checkpoint budget "$request" >"$run/refusal.log" 2>&1; then
    echo "destination accepted an allocation that should be refused"
    exit 1
fi
cat "$run/refusal.log"
grep -q 'cuMemAlloc.*CUDA_ERROR_OUT_OF_MEMORY' "$run/refusal.log"
echo "before=$before after=$after request=$request"
expected_total=$((${VGPU_MIGRATION_DEST_MIB:-512} * 1024 * 1024))
last_verified=$(grep '^verified ' "$run/probe.log" | tail -1)
echo "expected_total=$expected_total recovered=$last_verified"
[[ $last_verified == *" total=$expected_total" ]]
