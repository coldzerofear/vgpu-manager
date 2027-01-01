#!/usr/bin/env bash
# LAZY libraries in a 1024 MiB, non-oversold test environment.
set -euo pipefail
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
unset LD_PRELOAD CUDA_MODULE_DATA_LOADING EXPECT_LIMIT PROBE_ADMISSION
export CUDA_MODULE_LOADING=LAZY
cp -r "$root/../.." "$work/library"
python3 - "$work/library/src/cuda_hook.c" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
s = p.read_text()
start = s.index('CUresult cuLibraryLoadFromFile(CUlibrary *library, const char *fileName,', s.index('static CUresult library_load_finish('))
end = s.index('\n}', start)
key = '  return library_load_finish(growth, library, ret);'
part = s[start:end]
if part.count(key) != 1:
    raise SystemExit('Unexpected library load anchor')
part = part.replace(key, '''  ret = library_load_finish(growth, library, ret);
  extern size_t probe_cubin_budget(const char *) __attribute__((weak));
  if (ret == CUDA_SUCCESS && library && *library && fileName && probe_cubin_budget) {
    CUdevice device;
    size_t cost = probe_cubin_budget(fileName);
    if (cost && CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device) == CUDA_SUCCESS)
      library_cost_record(*library, device, cost);
  }
  return ret;''')
p.write_text(s[:start] + part + s[end:])
PY
cmake -S "$work/library" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DVGPU_RUN_HOOK_CHECKS=OFF
cmake --build "$work/build" --target vgpu-control -j6
cc -std=gnu11 -O2 -Wall -Wextra -Werror -rdynamic -I/usr/local/cuda/include \
  "$root/probe_library_cold.c" -o "$work/probe" -Wl,-l:libcuda.so.1 -Wl,-l:libnvidia-ml.so.1
bindings=()
for image in init mixed many mixed-many kernel-65536 kernel-1048576 kernel-2097153 kernel-4194304; do
  sizes=(2093056 2093057 2097152 2097153 4190208 4194305)
  if [[ $image == mixed* ]]; then sizes+=(134213632 134217729); fi
  if [[ $image == kernel-* ]]; then
    sizes=(1048576 1048577 2097152 2097153 134217729)
  fi
  for payload in "${sizes[@]}"; do
    file="$work/$image-$payload.cubin"
    info=$(timeout 30 "$work/probe" link "$image" "$payload" "$file")
    grain=$(sed -n 's/^granularity min=\([0-9]*\) .*/\1/p' <<<"$info")
    [[ $grain == 2097152 ]] || { echo "Unsupported test granularity $grain" >&2; exit 1; }
    estimate=$(python3 - "$image" "$file" "$grain" <<'PY'
import subprocess, sys
layout, path, grain = sys.argv[1], sys.argv[2], int(sys.argv[3])
sections = {}
# GNU readelf warns about CUDA-specific section info. Preserve other diagnostics.
result = subprocess.run(['readelf', '-SW', path], text=True, capture_output=True)
for line in result.stderr.splitlines():
    if result.returncode or 'Unexpected value' not in line or 'in info field' not in line:
        print(line, file=sys.stderr)
result.check_returncode()
for line in result.stdout.splitlines():
    fields = line.partition(']')[2].split()
    if not fields or not fields[0].startswith('.nv.global'):
        continue
    name, kind, _, _, size = fields[:5]
    if name in sections or (name, kind) not in (('.nv.global', 'NOBITS'), ('.nv.global.init', 'PROGBITS')):
        raise SystemExit('Unexpected global section: ' + line)
    sections[name] = int(size, 16)
a = sections.get('.nv.global', 0)
b = sections.get('.nv.global.init', 0)
if layout.startswith('kernel-') and b != int(layout.split('-')[1]):
    raise SystemExit('Unexpected kernel seed size')
if layout.startswith('mixed') and b != 4096:
    raise SystemExit('Unexpected initialized size')
if (a > 0) != (layout != 'init') or (b > 0) != (layout != 'many'):
    raise SystemExit('Unexpected layout')
# Empirical hypothesis only for the generated inputs, not an ELF loader.
def rounded(n):
    return (n + grain - 1) // grain * grain
print(rounded(a + b) if a + b <= grain else rounded(a) + rounded(b))
PY
)
    if [[ $payload == 1048576 && ( $image == kernel-65536 || $image == kernel-4194304 ) ]]; then
      bindings+=("$file" "$estimate")
    fi
    echo "layout image=$image payload=$payload estimate=$estimate"
    timeout 30 "$work/probe" cubin "$image" "$payload" "$file" "$estimate"
    for side in baseline tight fit; do
      timeout 30 env EXPECT_LIMIT=1 PROBE_ADMISSION="$side" LD_PRELOAD="$work/build/libvgpu-control.so" \
        "$work/probe" cubin "$image" "$payload" "$file" "$estimate"
    done
  done
done
[[ ${#bindings[@]} == 4 ]] || exit 1
timeout 30 env EXPECT_LIMIT=1 LD_PRELOAD="$work/build/libvgpu-control.so" \
  "$work/probe" binding "${bindings[@]}"
