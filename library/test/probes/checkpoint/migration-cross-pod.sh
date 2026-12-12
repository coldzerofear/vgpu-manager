#!/usr/bin/env bash
set -euo pipefail
cd "${VGPU_MIGRATION_LAB_DIR:-/root/vgpu-migration-lab}"
ns=vgpu-migration-lab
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
        mount --bind /lab/tool/vgpu-baseline.so "$target"
        cmp /lab/tool/vgpu-baseline.so "$target"
        sha256sum "$target"
    '
}
cleanup() {
    for pair in "source:source.pid" "destination:restore.pid"; do
        role=${pair%:*}
        file=${pair#*:}
        if [[ -s "$run/$file" ]]; then
            if ! kubectl -n "$ns" get pod "$role" >/dev/null 2>&1; then continue; fi
            k "$role" -- sh -c '
                if [ "$(readlink "/proc/$1/exe")" = /lab/tool/probe_checkpoint ]; then
                    kill -TERM "$1"
                fi
            ' sh "$(cat "$run/$file")" || :
        fi
    done
}
trap cleanup EXIT
destination_free() {
    k destination -- /lab/tool/probe_checkpoint budget 0 | tee /dev/stderr |
        awk -F 'free=| total=' '/^budget /{print $2}'
}
select_library source
k source -- sh -c '
    cd "$1"
    setsid /lab/tool/probe_checkpoint >probe.log 2>&1 </dev/null &
    echo $! >source.pid
' sh "$job"
for ((attempt=0; attempt<50; attempt++)); do
    if grep -q '^verified ' "$run/probe.log"; then break; fi
    sleep .1
done
grep -m1 '^verified ' "$run/probe.log"
pid=$(cat "$run/source.pid")
opts=(--no-default-config --libdir /lab/tool/plugin --shell-job -v4
      --plugin-option=cuda_plugin.backend=driver-api
      -D "$job/images")
k source -- env LD_LIBRARY_PATH=/lab/tool/lib /lab/tool/criu dump "${opts[@]}" -t "$pid" -o "$job/dump.log" || {
    tail -40 "$run/dump.log"
    exit 1
}
count=$(grep -c '^verified ' "$run/probe.log")
kubectl -n "$ns" delete pod/source --wait=true --timeout=40s
kubectl -n "$ns" wait --for=condition=Ready pod/destination --timeout=90s
select_library destination
before=$(destination_free)
test -n "$before"
request=$((before - 32 * 1024 * 1024))
test "$request" -gt 0
k destination -- /lab/tool/probe_checkpoint budget "$request"
k destination -- env LD_LIBRARY_PATH=/lab/tool/lib /lab/tool/criu restore "${opts[@]}" --plugin-option=cuda_plugin.device-map=auto -d --pidfile "$job/restore.pid" -o "$job/restore.log" || {
    tail -40 "$run/restore.log"
    exit 1
}
for ((attempt=0; attempt<50; attempt++)); do
    if [[ $(grep -c '^verified ' "$run/probe.log") -gt $count ]]; then break; fi
    sleep .1
done
test "$(grep -c '^verified ' "$run/probe.log")" -gt "$count"
tail -6 "$run/probe.log"
after=$(destination_free)
nvidia-smi --query-compute-apps=pid,used_gpu_memory --format=csv,noheader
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
