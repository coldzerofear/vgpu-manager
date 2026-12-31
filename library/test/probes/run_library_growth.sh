#!/usr/bin/env bash
# Run in an isolated GPU test environment with one device and a memory quota.
# The caller provides the same configuration as the other quota tests.
set -euo pipefail
if [[ $# != 1 ]]; then
  echo "usage: $0 /path/to/libvgpu-control.so" >&2
  exit 1
fi
lib=$(realpath "$1")
[[ -r "$lib" ]] || { echo "unreadable library: $lib" >&2; exit 1; }
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -f "$work/probe" "$work/output"; rmdir "$work"' EXIT
unset LD_PRELOAD
cuda_home=${CUDA_HOME:-/usr/local/cuda}
"${CC:-cc}" -O2 -I"$cuda_home/include" -I"$root/.." -DTEST_DEVICE_ID=0 \
  "$root/probe_library_residency.c" -o "$work/probe" -pthread -ldl \
  -Wl,-l:libcuda.so.1,-l:libnvidia-ml.so.1
failures=0
for mode in EAGER LAZY; do
  export CUDA_MODULE_LOADING=$mode
  pressure=quota
  if [[ $mode == LAZY ]]; then pressure=lazy-quota; fi
  for source in data file; do
    args=()
    if [[ $source == file ]]; then args+=(file); fi
    for scenario in native limited; do
      cmd=("$work/probe")
      if [[ $scenario == limited ]]; then
        cmd=(env LD_PRELOAD="$lib" "$work/probe" "$pressure")
      fi
      printf 'RUN %s %s %s\n' "$mode" "$source" "$scenario"
      rc=0
      timeout 120 "${cmd[@]}" "${args[@]}" >"$work/output" 2>&1 || rc=$?
      cat "$work/output"
      if (( rc != 0 )) || grep -Eq '(^|[[:space:]])SKIP([[:space:]:()]|$)' "$work/output"; then
        printf 'FAIL %s %s %s rc=%s\n' "$mode" "$source" "$scenario" "$rc" >&2
        failures=$((failures + 1))
      else
        printf 'PASS %s %s %s\n' "$mode" "$source" "$scenario"
      fi
    done
  done
done
exit "$failures"
