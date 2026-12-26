#!/usr/bin/env bash
# Usage: run_session_probes.sh <probe-build-dir> <libvgpu-control.so> [local]
# Default: provider/remote cases. 'local' needs a disposable /etc/vgpu-manager
# and /tmp in a GPU container, with host procfs mounted at .host_proc.
set -euo pipefail

if [[ $# -lt 2 || $# -gt 3 || ( $# == 3 && "$3" != local ) ]]; then
  echo "usage: $0 <probe-build-dir> <libvgpu-control.so> [local]" >&2
  exit 2
fi
client="$1/probe_session_client"
lib=$(realpath "$2")
config_tool=${VGPU_SESSION_CONFIG:-$(dirname "$lib")/vgpu-session-config}
[[ -x "$client" && -r "$lib" ]] || { echo 'Missing probe client or preload library' >&2; exit 1; }
if [[ ${3:-} == local ]]; then
  if [[ -e /etc/vgpu-manager/config/vgpu.config || ! -r /etc/vgpu-manager/.host_proc/1/cgroup ]]; then
    echo 'Local case requires fresh configuration and readable host procfs' >&2
    exit 1
  fi
elif [[ ! -x "$config_tool" ]]; then
  echo 'Missing vgpu-session-config' >&2
  exit 1
fi
gpus=$(nvidia-smi --query-gpu=uuid --format=csv,noheader)
gpu=${gpus%%$'\n'*}
[[ -n "$gpu" ]] || { echo 'No GPU found' >&2; exit 1; }
work=$(mktemp -d "${TMPDIR:-/tmp}/vgpu-session-probe.XXXXXX")
base="$work/sessions"
echo "Session probe logs: $work"
clean=(env -u LD_PRELOAD -u VGPU_CONFIG_SESSION_PATH -u VGPU_CONFIG_SESSION_BASE
  -u VGPU_REMOTE_MODE -u VGPU_CHECKPOINT_LIBRARY -u LUPINE_CHECKPOINT_LIBRARY
  CUDA_VISIBLE_DEVICES="$gpu" NVIDIA_VISIBLE_DEVICES="$gpu")
preload=(LD_PRELOAD="$lib" LOGGER_LEVEL="${LOGGER_LEVEL:-4}" VMEMORY_NODE_ENABLED=0 CUDA_MEM_RATIO=1)
workers=()
stop_workers() {
  if (( ${#workers[@]} )); then
    kill "${workers[@]}" 2>/dev/null || true
    wait "${workers[@]}" 2>/dev/null || true
  fi
}
trap stop_workers EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

make_session() {
  "$config_tool" --session "$1" --base "$base" --device "$gpu,mem=$2"
}

run_pair() {
  local mode=$1 quota=$2 first=$3 extra=$4 session_a=${5:-} session_b=${6:-}
  local dir="$work/$mode" role session pid pid_a pid_b expected_a expected_b attempt status=0
  local -a args
  mkdir "$dir"
  echo "=== $mode"
  for role in A B; do
    session=$session_a
    [[ $role != B ]] || session=$session_b
    case "$mode" in
      provider-*) args=("${preload[@]}" VGPU_CONFIG_SESSION_BASE="$base"
        "$client" "$mode" "$role" "$session" "$dir" "$quota" "$first" "$extra") ;;
      local-*) args=("${preload[@]}" MANAGER_COMPATIBILITY_MODE=2 CUDA_MEM_LIMIT="${quota}m"
        "$client" "$mode" "$role" "$dir" "$quota" "$first" "$extra") ;;
      native-*) args=("$client" "$mode" "$role" "$dir" "$first" "$extra") ;;
    esac
    timeout -k 5 60 "${clean[@]}" "${args[@]}" >"$dir/$role.log" 2>&1 &
    workers+=("$!")
  done
  for ((attempt=0; attempt<300; attempt++)); do
    [[ ! -f "$dir/A.ready" || ! -f "$dir/B.ready" ]] || break
    kill -0 "${workers[@]}" 2>/dev/null || break
    sleep 0.05
  done
  if [[ ! -f "$dir/A.ready" || ! -f "$dir/B.ready" ]]; then
    echo 'Workers did not become ready' >&2
    tail -20 "$dir/"{A,B}.log >&2
    return 1
  fi
  pid_a=$(cat "$dir/A.pid")
  pid_b=$(cat "$dir/B.pid")
  if [[ $mode == provider-* ]]; then
    if [[ $session_a == "$session_b" ]]; then
      expected_a=$(printf '%s\n' "$pid_a" "$pid_b" | sort -n)
      expected_b=$expected_a
    else
      expected_a=$pid_a
      expected_b=$pid_b
    fi
    [[ $(cat "$base/$session_a/pids.config") == "$expected_a" &&
       $(cat "$base/$session_b/pids.config") == "$expected_b" ]] || {
      echo 'Unexpected PID membership before cuInit' >&2; return 1;
    }
  elif [[ $mode == local-shared ]]; then
    if ! grep -q '^0::' /proc/self/cgroup ||
       ! cmp -s "/proc/$pid_a/cgroup" /proc/self/cgroup ||
       ! cmp -s "/proc/$pid_b/cgroup" /proc/self/cgroup; then
      echo 'Expected both workers in the same cgroup v2 container' >&2
      return 1
    fi
    echo 'Both workers share the runner cgroup before cuInit'
  fi
  touch "$dir/go"
  for pid in "${workers[@]}"; do
    wait "$pid" || status=1
  done
  workers=()
  grep -hE 'alloc |mem_info|^FAIL' "$dir/"{A,B}.log || true
  if (( status )); then
    tail -20 "$dir/"{A,B}.log >&2
    return 1
  fi
  if [[ $mode == provider-* ]]; then
    [[ -f "$base/$session_a/pids.config" && ! -s "$base/$session_a/pids.config" &&
       -f "$base/$session_b/pids.config" && ! -s "$base/$session_b/pids.config" ]] || {
      echo 'Provider stop did not empty the PID lists' >&2; return 1;
    }
  fi
  echo "$mode: PASS"
}

expect_fatal() {
  local name=$1 message=$2 status=0
  shift 2
  local log="$work/$name.log"
  timeout -k 5 60 "${clean[@]}" "${preload[@]}" VGPU_REMOTE_MODE=1 "$@" >"$log" 2>&1 || status=$?
  if [[ $status != 1 ]] || ! grep -F 'FATAL(' "$log" | grep -F -- "$message"; then
    echo "$name: expected FATAL exit 1, got $status" >&2
    tail -20 "$log" >&2
    return 1
  fi
  echo "$name: PASS"
}

run_pair native-shared 0 320 512
if [[ ${3:-} == local ]]; then
  run_pair local-shared 1024 320 512
  exit 0
fi
run_pair native-isolated 0 320 320
make_session shared 1024
run_pair provider-shared 1024 320 512 shared shared
make_session isolated-a 512
make_session isolated-b 512
run_pair provider-isolated 512 320 320 isolated-a isolated-b

expect_fatal remote-no-session 'remote mode: no session directory' "$client" init
mkdir "$base/no-quota"
expect_fatal remote-no-quota "remote mode: no readable session quota at $base/no-quota/config/vgpu.config" \
  VGPU_CONFIG_SESSION_PATH="$base/no-quota" "$client" init
make_session pid-control 512
session="$base/pid-control"
expect_fatal session-missing-pids "unable to read the registered container process list at $session/pids.config" \
  VGPU_CONFIG_SESSION_PATH="$session" "$client" query 512
: > "$session/pids.config"
expect_fatal session-empty-pids "registered container process list at $session/pids.config is empty" \
  VGPU_CONFIG_SESSION_PATH="$session" "$client" query 512
# exec preserves the PID written to the list.
timeout -k 5 60 sh -c 'printf "%s\n" "$$" > "$1" || exit; shift; exec "$@"' sh "$session/pids.config" \
  "${clean[@]}" "${preload[@]}" VGPU_REMOTE_MODE=1 VGPU_CONFIG_SESSION_PATH="$session" "$client" query 512 \
  >"$work/session-query-pids.log" 2>&1 || { tail -20 "$work/session-query-pids.log" >&2; exit 1; }
grep '^RESULT ' "$work/session-query-pids.log"
echo 'session-query-pids: PASS'
