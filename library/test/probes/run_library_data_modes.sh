#!/usr/bin/env bash
# Run with one GPU, a 1024 MiB quota and oversubscription disabled.
set -euo pipefail
if [[ $# != 1 ]]; then
  echo "usage: $0 /path/to/libvgpu-control.so" >&2
  exit 1
fi
unset LD_PRELOAD
lib=$(realpath "$1")
[[ -r "$lib" ]] || exit 1
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -f "$work/probe"; rmdir "$work"' EXIT
cc -O2 -Wall -Wextra -Werror -pthread -I/usr/local/cuda/include \
  "$root/probe_library_first_global.c" -o "$work/probe" -Wl,-l:libcuda.so.1
for module in EAGER LAZY; do
  export CUDA_MODULE_LOADING=$module
  for data in default EAGER LAZY; do
    unset CUDA_MODULE_DATA_LOADING
    if [[ $data != default ]]; then export CUDA_MODULE_DATA_LOADING=$data; fi
    echo "requested module=$module data=$data"
    timeout 60 env LD_PRELOAD="$lib" "$work/probe" inspect
  done
done
