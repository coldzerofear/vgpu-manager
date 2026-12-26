#!/usr/bin/env bash
# Copyright 2026 The vgpu-manager Authors.
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

if [[ $# != 3 ]]; then
  echo "usage: $0 <CUDA-build-dir> <server-libvgpu-control.so> <gpu-uuid>" >&2
  exit 2
fi
b=$(realpath "$1")
lib=$(realpath "$2")
uuid=$3
src=$(cd -- "$(dirname -- "$0")" && pwd)
w=$(mktemp -d "${VGPU_TEST_LOG_DIR:-/var/tmp}/vgpu-rpc.XXXXXX")
echo "logs=$w"
mkdir -p "$w/manager"/{config,driver,remote-sessions} "$w/shim"
cp "$lib" "$w/manager/driver/libvgpu-control.so"
chmod 755 "$w"
writer=$b/vgpu-session-config
for pair in small:512 large:768; do
  "$writer" --session "${pair%:*}" --base "$w/manager/remote-sessions" --device "$uuid,mem=${pair#*:}"
done
client=ghcr.io/coldzerofear/lupine-client-static:v2.2.2-cuda-12.9.1
server=ghcr.io/coldzerofear/lupine-server-static:v2.2.2-cuda-12.9.1
podman run --rm --network none -v "$w/shim:/target" "$client" >"$w/shim.log"
cc -Wall -I/usr/local/cuda/include "$src/rpc_quota_client.c" -L"$w/shim" -lcuda -o "$w/client"
pod=vgpu-rpc-accept-$$
cleanup() {
  if [[ -n ${cid:-} ]]; then
    podman logs "$cid" >"$w/server.log" 2>&1 || true
  fi
  podman pod rm -f "$pod" >/dev/null 2>&1 || true
}
trap cleanup EXIT
podman pod create --name "$pod" > /dev/null
cid=$(podman run -d --pod "$pod" --pid=host --device nvidia.com/gpu=all \
  -e LD_LIBRARY_PATH=/usr/lib/x86_64-linux-gnu -e NVIDIA_VISIBLE_DEVICES="$uuid" -e VGPU_REMOTE_MODE=1 -e VMEMORY_NODE_ENABLED=0 \
  -e LD_PRELOAD=/etc/vgpu-manager/driver/libvgpu-control.so \
  -e LUPINE_CHECKPOINT_LIBRARY=/etc/vgpu-manager/driver/libvgpu-control.so \
  -v "$w/manager:/etc/vgpu-manager" "$server")
run() {
  local sid=$1 limit=$2; shift 2
  podman run --rm --pod "$pod" -e NVIDIA_VISIBLE_DEVICES=void -e LUPINE_SERVER=127.0.0.1:14833 \
    -e LUPINE_SESSION="$sid" -e LUPINE_WORKLOAD_ID="$sid" -e LD_LIBRARY_PATH=/work/shim \
    -v "$w:/work" docker.io/library/ubuntu:24.04 bash -ec \
    'test ! -e /dev/nvidiactl
     test ! -e /usr/lib/x86_64-linux-gnu/libcuda.so.1
     [[ $(ldd /work/client | grep libcuda) == *"/work/shim/libcuda.so.1"* ]]
     exec timeout -k 2 20 /work/client "$@"' bash "$limit" "$@"
}
# Probe socket readiness with no GPU access from the client container.
podman run --rm --pod "$pod" docker.io/library/ubuntu:24.04 bash -c 'for i in {1..40}; do (echo >/dev/tcp/127.0.0.1/14833) 2>/dev/null && exit 0; sleep .25; done; exit 1' || { podman logs "$cid" > "$w/server.log" 2>&1; tail -20 "$w/server.log"; exit 1; }
rc=0
run small 512 hold >"$w/small.log" 2>&1 & worker=$!
for _ in {1..120}; do [[ ! -e $w/ready ]] || break; kill -0 "$worker" 2>/dev/null || break; sleep .1; done
pids=$w/manager/remote-sessions/small/pids.config
if [[ -e $w/ready && -s $pids ]] && read -r pid <"$pids" && kill -0 "$pid"; then echo 'live session PID: PASS'; else echo 'live session PID: FAIL'; rc=1; fi
touch "$w/go"
wait "$worker" || { echo "small client rc=$?"; rc=1; }
for _ in {1..40}; do [[ -s $pids ]] || break; sleep .25; done
if [[ -s $pids ]]; then echo 'session cleanup: FAIL'; rc=1; else echo 'session cleanup: PASS'; fi
run large 768 >"$w/large.log" 2>&1 || { echo "large client rc=$?"; rc=1; }
run missing 0 >"$w/missing.log" 2>&1 || { echo "missing client rc=$?"; rc=1; }
podman logs "$cid" >"$w/server.log" 2>&1
if grep -Fq 'no readable session quota at /etc/vgpu-manager/remote-sessions/missing/' "$w/server.log"; then
  echo 'missing session rejected by server: PASS'
else
  echo 'missing session rejected by server: FAIL'
  rc=1
fi
cat "$w/small.log" "$w/large.log" "$w/missing.log"
exit "$rc"
