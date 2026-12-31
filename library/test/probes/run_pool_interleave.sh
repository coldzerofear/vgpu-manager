#!/usr/bin/env bash
# Run from a scratch directory with a source tree and a 1024 MiB quota launcher.
# Usage: bash run_pool_interleave.sh /path/to/library /path/to/quota.sh
set -euo pipefail
src=$(realpath "$1")
launcher=$(realpath "$2")
work=$(mktemp -d "$PWD/pool-interleave.XXXXXX")
cp -r "$src" "$work/library"
file="$work/library/src/cuda_hook.c"
anchor='if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemPoolTrimTo, pool, 0) != CUDA_SUCCESS ||'
[[ $(grep -Fc "$anchor" "$file") == 1 ]]
sed -i '/if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemPoolTrimTo, pool, 0)/i\  extern void pool_probe_pause(void) __attribute__((weak)); if (pool_probe_pause) pool_probe_pause();' "$file"
cmake -S "$work/library" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DVGPU_RUN_HOOK_CHECKS=OFF
cmake --build "$work/build" --target vgpu-control -j6
for abi in std ptsz; do
  flags=()
  if [[ $abi == ptsz ]]; then flags+=(-DCUDA_API_PER_THREAD_DEFAULT_STREAM); fi
  bin=$(basename "$work")/probe-$abi
  cc -O2 -rdynamic -pthread "${flags[@]}" -I/usr/local/cuda/include "$src/test/probes/probe_pool_interleave.c" -o "$bin" -Wl,-l:libcuda.so.1
  for mode in peer switch destroy; do
    unset SWITCH_POOL DESTROY_POOL
    if [[ $mode != peer ]]; then export SWITCH_POOL=1; fi
    if [[ $mode == destroy ]]; then export DESTROY_POOL=1; fi
    unshare -m --propagation private bash "$launcher" "$bin" "$work/build/libvgpu-control.so"
  done
done
