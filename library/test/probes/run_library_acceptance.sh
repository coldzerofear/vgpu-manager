#!/usr/bin/env bash
# Run serially in an isolated single-GPU, 1024 MiB, non-oversold environment.
set -euo pipefail
unset LD_PRELOAD CUDA_MODULE_LOADING CUDA_MODULE_DATA_LOADING EXPECT_LIMIT
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cmake -S "$root/../.." -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DVGPU_RUN_HOOK_CHECKS=OFF
cmake --build "$work/build" --target vgpu-control -j6
lib="$work/build/libvgpu-control.so"
[[ -s $lib ]]
total=0

# Check the producer exit status as well as distinct, successful results.
run_group() {
  local name=$1 expected=$2 pattern=$3
  shift 3
  echo "BEGIN $name"
  "$@" | tee "$work/results"
  local count
  count=$(awk -v pattern="$pattern" '
    $0 ~ pattern && !seen[$0]++ { n++ }
    END { print n+0 }
  ' "$work/results")
  if (( count != expected )); then
    echo "$name: expected $expected distinct passes, got $count" >&2
    exit 1
  fi
  total=$((total + count))
  echo "PASS group=$name cases=$count"
}

run_group growth 8 '^PASS (EAGER|LAZY) (data|file) (native|limited)$' bash "$root/run_library_growth.sh" "$lib"
run_group cold 28 '^verdict [^ ]+ (single|pair) 0$' bash "$root/run_library_cold.sh" "$lib"
run_group first 13 '^verdict [^ ]+ 0$' bash "$root/run_library_first_global.sh"
run_group pool-overlap 29 '^verdict [^ ]+ 0$' bash "$root/run_library_first_global.sh" --pool-overlap
run_group load-overlap 8 '^verdict [^ ]+ 0$' bash "$root/run_library_first_global.sh" --load-overlap
for side in native limited; do
  args=()
  if [[ $side == limited ]]; then args=("$lib"); fi
  run_group "completion-$side" 6 '^PASS mode=[^ ]+ recovered=67108864$' \
    bash "$root/run_pool_completion.sh" "${args[@]}"
done

for api in ordinary ptsz; do
  flags=()
  if [[ $api == ptsz ]]; then flags=(-DCUDA_API_PER_THREAD_DEFAULT_STREAM); fi
  cc -O2 -Wall -Wextra -Werror -Wno-unused-function "${flags[@]}" -I/usr/local/cuda/include \
    -I"$root/.." -DTEST_DEVICE_ID=0 "$root/probe_async_pool_quota.c" -o "$work/quota" \
    -pthread -ldl -Wl,-l:libcuda.so.1,-l:libnvidia-ml.so.1
  for pool in default explicit current; do
    for side in native limited; do
      preload=
      if [[ $side == limited ]]; then preload=$lib; fi
      for mode in idle live same wait independent capture race undo; do
        # The undo experiment deliberately enqueues an over-budget native allocation.
        if [[ $mode == undo && $side == limited ]]; then continue; fi
        run_group "$api-$pool-$side-$mode" 1 '^Result: PASS$' \
          timeout 40 env LD_PRELOAD="$preload" "$work/quota" "$pool" "$mode"
      done
    done
  done
done
[[ $total == 188 ]]
echo "PASS library acceptance cases=$total"
