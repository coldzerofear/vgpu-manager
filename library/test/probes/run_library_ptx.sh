#!/usr/bin/env bash
# Run on an idle GPU. --admission requires a 1024 MiB non-oversold test environment.
set -euo pipefail
if (( $# > 1 )) || [[ $# == 1 && $1 != --admission ]]; then exit 1; fi
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
unset LD_PRELOAD EXPECT_LIMIT CUDA_MODULE_DATA_LOADING PROBE_ADMISSION
export CUDA_MODULE_LOADING=LAZY
cc -std=gnu11 -DPROBE_PTX -O2 -Wall -Wextra -Werror -I/usr/local/cuda/include \
  "$root/probe_library_cold.c" -o "$work/probe" -Wl,-l:libcuda.so.1 -Wl,-l:libnvidia-ml.so.1
for image in single pair init mixed many mixed-many kernel-65536 kernel-1048576 kernel-2097153 kernel-4194304; do
  sizes=(2093056 2093057 2097152 2097153 4190208 4194305)
  if [[ $image == mixed* ]]; then sizes+=(134213632 134217729); fi
  if [[ $image == kernel-* ]]; then sizes=(1048576 1048577 2097152 2097153 134217729); fi
  if [[ $image == single || $image == pair ]]; then sizes=(134217728); fi
  for size in "${sizes[@]}"; do
    for mode in native predict; do
      timeout 30 "$work/probe" ptx "$image" "$size" "$mode" | tee -a "$work/results"
    done
  done
done
for mode in bad-native bad-link; do
  timeout 30 "$work/probe" ptx single 1 "$mode" | tee -a "$work/results"
done
python3 - "$work/results" <<'PY'
from pathlib import Path
import statistics
import sys
rows = [dict(item.split('=', 1) for item in line.split()[1:])
        for line in Path(sys.argv[1]).read_text().splitlines() if line.startswith('ptx ')]
if len(rows) != 102:
    raise SystemExit('Incomplete PTX matrix')
times = []
for native, linked in zip(rows[::2], rows[1::2]):
    for key in ('layout', 'payload', 'load', 'lookup', 'growth'):
        if native[key] != linked[key]:
            raise SystemExit(f'PTX mismatch for {key}: {native} vs {linked}')
    if linked['mode'] == 'predict':
        times.append(int(linked['link_ns']))
if len(times) != 50:
    raise SystemExit('Incomplete timing data')
print(f'linked={len(times)} median_ns={statistics.median(times)} max_ns={max(times)}')
PY
if (( $# == 0 )); then exit 0; fi

# Install the estimator only in this temporary build. Feed the original PTX
# to the driver first and preserve its result even when the link fails.
cp -r "$root/../.." "$work/library"
python3 - "$work/library/src/cuda_hook.c" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
s = p.read_text()
start = s.index('CUresult cuLibraryLoadData(', s.index('static CUresult library_load_finish('))
end = s.index('\n}', start)
part = s[start:end]
key = '  return library_load_finish(growth, library, ret);'
if part.count(key) != 1:
    raise SystemExit('Unexpected library data anchor')
part = part.replace(key, '''  ret = library_load_finish(growth, library, ret);
  if (ret == CUDA_SUCCESS && library && *library && code && !numJitOptions && !numLibraryOptions)
    probe_link_budget(*library, code);
  return ret;''')
p.write_text(s[:start] + '#include "../test/probes/library_ptx_link.h"\n' + part + s[end:])
PY
cmake -S "$work/library" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DVGPU_RUN_HOOK_CHECKS=OFF
cmake --build "$work/build" --target vgpu-control -j6
lib="$work/build/libvgpu-control.so"
count=0
while read -r tag layout payload mode link load lookup budget growth timing; do
  [[ $tag == ptx && $mode == mode=predict ]] || continue
  for side in tight fit; do
    timeout 30 env EXPECT_LIMIT=1 PTX_COST="${growth#growth=}" LD_PRELOAD="$lib" \
      "$work/probe" ptx "${layout#layout=}" "${payload#payload=}" "$side"
    (( ++count ))
  done
done < "$work/results"
[[ $count == 100 ]]
timeout 30 env EXPECT_LIMIT=1 LD_PRELOAD="$lib" "$work/probe" ptx single 1 bad-hook
for op in direct metadata constant module missing size; do
  timeout 30 env EXPECT_LIMIT=1 PTX_GUARD=1 LD_PRELOAD="$lib" "$work/probe" "$op" pair
done
