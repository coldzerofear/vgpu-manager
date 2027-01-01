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
start = s.index('CUresult cuLibraryLoadFromFile(', s.index('static CUresult library_load_finish('))
end = s.index('\n}', start)
part = s[start:end]
begin = '  library_load_begin(growth, library);'
finish = '  return library_load_finish(growth, library, ret);'
if part.count(begin) != 1 or part.count(finish) != 1:
    raise SystemExit('Unexpected snapshot load anchor')
part = part.replace(begin, '''  CUdevice device = 0;
  size_t cost = 0;
  int fd = -1;
  char path[64];
  if (library && fileName && !numJitOptions && !numLibraryOptions) {
    fd = layout_snapshot(fileName, &device, &cost);
    if (fd >= 0) {
      snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
      fileName = path;
    }
  }
  library_load_begin(growth, library);''')
part = part.replace(finish, '''  if (fd >= 0) close(fd);
  ret = library_load_finish(growth, library, ret);
  if (fd >= 0 && ret == CUDA_SUCCESS && library && *library)
    library_cost_record(*library, device, cost);
  return ret;''')
p.write_text(s[:start] + '#include "../test/probes/library_layout_snapshot.h"\n' + part + s[end:])
PY
cmake -S "$work/library" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DVGPU_RUN_HOOK_CHECKS=OFF
cmake --build "$work/build" --target vgpu-control -j6
cp "$work/build/libvgpu-control.so" "$work/snapshot.so"
cp "$root/../../src/cuda_hook.c" "$work/library/src/cuda_hook.c"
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
data = s[:start]
key = '  ret = library_load_finish(growth, library, ret);'
if data.count(key) != 1:
    raise SystemExit('Unexpected library data anchor')
data = data.replace(key, '''  ret = library_load_finish(growth, library, ret);
  extern size_t probe_data_budget(const void *) __attribute__((weak));
  if (ret == CUDA_SUCCESS && library && *library && code && probe_data_budget) {
    CUdevice device;
    size_t cost = probe_data_budget(code);
    if (cost && CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device) == CUDA_SUCCESS)
      library_cost_record(*library, device, cost);
  }
''')
p.write_text(data + part + s[end:])
PY
cmake -S "$work/library" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DVGPU_RUN_HOOK_CHECKS=OFF
cmake --build "$work/build" --target vgpu-control -j6
cc -std=gnu11 -D_GNU_SOURCE -DPROBE_LIFETIME -pthread -O2 -Wall -Wextra -Werror -rdynamic -I/usr/local/cuda/include \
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
    estimate=$(python3 "$root/check_library_identity.py" estimate "$image" "$file" "$grain")
    if [[ $image == kernel-65536 && $payload == 2097153 ]]; then
      rewrite=("$file" "$estimate")
    fi
    if [[ $payload == 1048576 && ( $image == kernel-65536 || $image == kernel-4194304 ) ]]; then
      bindings+=("$file" "$estimate")
    fi
    echo "layout image=$image payload=$payload estimate=$estimate"
    timeout 30 "$work/probe" cubin "$image" "$payload" "$file" "$estimate"
    for side in baseline tight fit copy sealed sealed-fit; do
      lib="$work/build/libvgpu-control.so"
      if [[ $side == sealed* ]]; then lib="$work/snapshot.so"; fi
      timeout 30 env EXPECT_LIMIT=1 PROBE_ADMISSION="$side" LD_PRELOAD="$lib" \
        "$work/probe" cubin "$image" "$payload" "$file" "$estimate"
    done
  done
done
[[ ${#bindings[@]} == 4 ]] || exit 1
timeout 30 env EXPECT_LIMIT=1 LD_PRELOAD="$work/build/libvgpu-control.so" \
  "$work/probe" binding "${bindings[@]}"
python3 "$root/check_library_identity.py" "$work/probe" "$work/build/libvgpu-control.so" "${bindings[@]}"
for i in 0 2; do
  timeout 30 env EXPECT_LIMIT=1 LD_PRELOAD="$work/build/libvgpu-control.so" \
    "$work/probe" lifetime "${bindings[i]}" "${bindings[i+1]}" "${bindings[2-i]}"
done
timeout 60 "$work/probe" options "${bindings[@]}"
timeout 60 env EXPECT_LIMIT=1 LD_PRELOAD="$work/build/libvgpu-control.so" \
  "$work/probe" options "${bindings[@]}"
timeout 60 env EXPECT_LIMIT=1 LD_PRELOAD="$work/build/libvgpu-control.so" \
  "$work/probe" writer "${bindings[@]}"
timeout 60 env EXPECT_LIMIT=1 LD_PRELOAD="$work/build/libvgpu-control.so" \
  "$work/probe" rewrite "${bindings[0]}" "${bindings[1]}" "${rewrite[@]}"
