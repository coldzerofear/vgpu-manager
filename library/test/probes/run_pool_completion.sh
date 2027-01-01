#!/usr/bin/env bash
# Run in a single-GPU environment, optionally with a 1024 MiB limit.
set -euo pipefail
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
lib=${1-}
unset LD_PRELOAD EXPECT_LIMIT
cc -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -I/usr/local/cuda/include \
  "$root/probe_pool_completion.c" -o "$work/probe" -Wl,-l:libcuda.so.1 -Wl,-l:libnvidia-ml.so.1
if [[ -n $lib ]]; then
  [[ -f $lib ]] || exit 1
  export EXPECT_LIMIT=1
fi
for mode in idle query-again event-sync tail prefix-sync retained; do
  timeout 30 env LD_PRELOAD="$lib" "$work/probe" "$mode"
done
