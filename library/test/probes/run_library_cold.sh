#!/usr/bin/env bash
# Verdict 2: over budget. Verdict 3: a fitting resident lookup was refused.
set -euo pipefail
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
lib=${1-}
unset LD_PRELOAD EXPECT_LIMIT CUDA_MODULE_DATA_LOADING PROBE_ADMISSION PROBE_PTX_HEADER PROBE_PTX_FILE
cc -std=gnu11 -O2 -Wall -Wextra -Werror -I/usr/local/cuda/include \
  "$root/probe_library_cold.c" -o "$work/probe" -Wl,-l:libcuda.so.1 -Wl,-l:libnvidia-ml.so.1
if [[ -n $lib ]]; then
  [[ -f $lib ]] || exit 1
  export EXPECT_LIMIT=1
fi
# Only the generated one-section NOBITS fixtures are covered by this estimate.
for payload in 1 2097151 2097152 2097153 134217728 134217729; do
  for image in single pair; do
    file="$work/$payload-$image.cubin"
    info=$(timeout 30 env -u EXPECT_LIMIT CUDA_MODULE_LOADING=LAZY "$work/probe" link "$image" "$payload" "$file")
    grain=$(sed -n 's/^granularity min=\([0-9]*\) .*/\1/p' <<<"$info")
    [[ $grain =~ ^[1-9][0-9]*$ ]] || exit 1
    hex=$(LC_ALL=C readelf -SW "$file" | awk '
      { for (i=1; i<=NF; i++) if ($i==".nv.global" && $(i+1)=="NOBITS") {
          print $(i+4)
          ++n
      }}
      END { if (n!=1) exit 1 }')
    [[ $hex =~ ^[[:xdigit:]]+$ ]] || exit 1
    section=$((16#$hex))
    estimate=$(((section + grain - 1) / grain * grain))
    echo "predict payload=$payload image=$image section=$section grain=$grain estimate=$estimate"
    timeout 30 env CUDA_MODULE_LOADING=LAZY LD_PRELOAD="$lib" "$work/probe" cubin "$image" "$payload" "$file" "$estimate" || exit 1
  done
done
status=0
for op in direct metadata constant module missing missing-room size state-cold state-missing state-noise; do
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
for source in header file; do
  if [[ $source == file ]]; then export PROBE_PTX_FILE="$work/input.ptx"; fi
  for op in direct size; do
    for image in single pair; do
      rc=0
      timeout 30 env PROBE_PTX_HEADER=1 CUDA_MODULE_LOADING=LAZY LD_PRELOAD="$lib" "$work/probe" "$op" "$image" || rc=$?
      echo "verdict $source-$op $image $rc"
      case $rc in
        0) ;;
        3) if [[ $status == 0 ]]; then status=3; fi ;;
        2) if [[ $status != 1 ]]; then status=2; fi ;;
        *) status=1 ;;
      esac
    done
  done
done
exit "$status"
