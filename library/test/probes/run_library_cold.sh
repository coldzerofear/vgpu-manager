#!/usr/bin/env bash
# Verdict 2: over budget. Verdict 3: a fitting resident lookup was refused.
set -euo pipefail
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
lib=${1-}
unset LD_PRELOAD EXPECT_LIMIT CUDA_MODULE_DATA_LOADING
cc -std=gnu11 -O2 -Wall -Wextra -Werror -I/usr/local/cuda/include \
  "$root/probe_library_cold.c" -o "$work/probe" -Wl,-l:libcuda.so.1 -Wl,-l:libnvidia-ml.so.1
if [[ -n $lib ]]; then
  [[ -f $lib ]] || exit 1
  export EXPECT_LIMIT=1
fi
status=0
for op in direct metadata constant module missing missing-room size; do
  for image in single pair; do
    rc=0
    timeout 30 env CUDA_MODULE_LOADING=LAZY LD_PRELOAD="$lib" "$work/probe" "$op" "$image" || rc=$?
    echo "verdict $op $image $rc"
    case $rc in
      0) ;;
      3) if [[ $status == 0 ]]; then status=3; fi ;;
      2) if [[ $status != 1 ]]; then status=2; fi ;;
      *) status=1 ;;
    esac
  done
done
exit "$status"
