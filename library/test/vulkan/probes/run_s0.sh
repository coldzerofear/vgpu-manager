#!/usr/bin/env bash
#
# Copyright (c) 2026, vgpu-manager authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# Builds orphan_probe and runs S0-1 .. S0-6 of
# docs/library_orphan_export_accounting_design.md on a bare host with one idle
# NVIDIA GPU. Needs root: S0-3 creates two throwaway users (vgpus0a, vgpus0b)
# and removes them again.
#
# Usage: ./run_s0.sh <out-dir>      (CUDA_HOME for <cuda.h>, default /usr/local/cuda)
set -o errexit -o nounset -o pipefail

OUT="${1:?usage: $0 <out-dir>}"
HERE="$(cd "$(dirname "$0")" && pwd)"
LIBDIR="$(cd "$HERE/../../.." && pwd)"
CUDA_HOME="${CUDA_HOME:-/usr/local/cuda}"
export PROBE_ENV_LABEL="${PROBE_ENV_LABEL:-host}"
mkdir -p "$OUT"
BIN="$(mktemp -d)"
chmod 755 "$BIN"
gcc -std=gnu11 -O2 -Wall -Wextra -I"$LIBDIR/include" -I"$CUDA_HOME/include" \
  "$HERE/orphan_probe.c" -o "$BIN/orphan_probe" -ldl
chmod 755 "$BIN/orphan_probe"
P="$BIN/orphan_probe"

step() {
  local name="$1"
  shift
  echo "=== $name: $*"
  local rc=0
  "$@" >"$OUT/$name.log" 2>&1 || rc=$?
  echo "exit=$rc" >>"$OUT/$name.log"
  grep -E "^(RESULT|VERDICT|PARSED|READER|exit=|FATAL)" "$OUT/$name.log" || true
}

{
  date -u +"date=%Y-%m-%dT%H:%MZ"
  uname -r
  grep PRETTY_NAME /etc/os-release
  nvidia-smi --query-gpu=name,driver_version,memory.total --format=csv
  head -1 /proc/driver/nvidia/version
  echo "yama.ptrace_scope=$(cat /proc/sys/kernel/yama/ptrace_scope 2>/dev/null || echo none)"
  ls -l /dev/nvidia0 /dev/nvidiactl
  nvidia-smi
} >"$OUT/00_env.log" 2>&1
cat "$OUT/00_env.log"

step 10_s1 "$P" s1
step 20_s2 "$P" s2

# S0-3 / S0-5: an owner kept alive on a fifo, read from other processes
FIFO_DIR="$(mktemp -d)"
chmod 755 "$FIFO_DIR"
OWNER=""
stop_owner() {
  exec 8>&- 2>/dev/null || true
  [[ -n "$OWNER" ]] && wait "$OWNER" 2>/dev/null || true
  OWNER=""
}
USERS=(vgpus0a vgpus0b)
cleanup() {
  stop_owner
  for u in "${USERS[@]}"; do userdel "$u" 2>/dev/null || true; done
  rm -rf "$BIN" "$FIFO_DIR"
}
trap cleanup EXIT
for u in "${USERS[@]}"; do id "$u" >/dev/null 2>&1 || useradd -M -s /usr/sbin/nologin "$u"; done

# $1 = user ("" = root), $2.. = orphan_probe owner arguments
start_owner() {
  local user="$1"
  shift
  rm -f "$FIFO_DIR/in"
  mkfifo "$FIFO_DIR/in"
  exec 8<>"$FIFO_DIR/in"
  if [[ -n "$user" ]]; then
    setpriv --reuid="$user" --regid="$user" --init-groups "$P" "$@" <"$FIFO_DIR/in" 8>&- \
      >"$OUT/owner.log" 2>&1 &
  else
    "$P" "$@" <"$FIFO_DIR/in" 8>&- >"$OUT/owner.log" 2>&1 &
  fi
  OWNER=$!
  for _ in $(seq 1 300); do
    grep -q "^READY" "$OUT/owner.log" && break
    kill -0 "$OWNER" 2>/dev/null || break
    sleep 0.1
  done
  grep -q "^READY" "$OUT/owner.log" || { cat "$OUT/owner.log"; return 1; }
  PID="$(sed -n 's/^READY pid=\([0-9]*\) .*/\1/p' "$OUT/owner.log")"
  EPFD="$(sed -n 's/^READY .*epfd=\([0-9]*\) .*/\1/p' "$OUT/owner.log")"
  cat "$OUT/owner.log" >>"$OUT/owners.log"
}
as() {
  local user="$1"
  shift
  setpriv --reuid="$user" --regid="$user" --init-groups "$@"
}

: >"$OUT/owners.log"
start_owner vgpus0a owner
step 30_s3_same_uid as vgpus0a "$P" read "$PID" "$EPFD"
step 31_s3_other_uid as vgpus0b "$P" read "$PID" "$EPFD"
step 32_s3_root "$P" read "$PID" "$EPFD"
sleep 1
step 33_s3_same_uid_again as vgpus0a "$P" read "$PID" "$EPFD"
stop_owner
start_owner vgpus0a owner nondumpable
step 34_s3_nondumpable_same_uid as vgpus0a "$P" read "$PID" "$EPFD"
step 35_s3_nondumpable_root "$P" read "$PID" "$EPFD"
stop_owner
start_owner "" owner
step 36_s3_root_owner_root_reader "$P" read "$PID" "$EPFD"
stop_owner

for n in 1 16 256; do
  start_owner vgpus0a hold "$n"
  step "50_s5_same_uid_n$n" as vgpus0a "$P" time "$PID" "$EPFD" 2000
  step "51_s5_root_n$n" "$P" time "$PID" "$EPFD" 2000
  stop_owner
done

step 40_s4 "$P" s4
for src in vk cuda; do
  for dst in vk cuda; do
    for order in free_first import_first; do
      step "41_s4x_${src}_${dst}_${order}" "$P" s4x "$src" "$dst" "$order"
    done
  done
  step "42_s4x_${src}_same" "$P" s4x "$src" "$src" same
  step "43_s4x_${src}_exporter_exit" "$P" s4x "$src" "$src" exit
done
step 60_s6 "$P" s6
echo "done: $OUT"
