#!/usr/bin/env bash
# Run inside a single-device, 1024 MiB, non-oversold test environment.
# Exit 2 means at least one over-budget global was usable. Exit 1 is a test error.
set -euo pipefail
unset LD_PRELOAD
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cp -r "$root/../.." "$work/library"
hook="$work/library/src/cuda_hook.c"
python3 - "$hook" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
s = p.read_text()
start = s.index('CUresult cuLibraryGetGlobal(CUdeviceptr *dptr, size_t *bytes, CUlibrary library, const char *name) {')
end = s.index('\n}', start)
part = s[start:end]
anchor = '  library_call_finish(&c, ret);'
assert part.count(anchor) == 1
part = part.replace(anchor, '''  extern void probe_global_window(void) __attribute__((weak));
  if (ret == CUDA_SUCCESS && probe_global_window) probe_global_window();
''' + anchor)
p.write_text(s[:start] + part + s[end:])
PY
cmake -S "$work/library" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DVGPU_RUN_HOOK_CHECKS=OFF
cmake --build "$work/build" --target vgpu-control -j6
cc -O2 -Wall -Wextra -Werror -rdynamic -pthread -I/usr/local/cuda/include \
  "$root/probe_library_first_global.c" -o "$work/probe" -Wl,-l:libcuda.so.1
status=0
for scenario in learned fresh release trim partial pointer-only size-only multi eager; do
  export CUDA_MODULE_LOADING=LAZY
  if [[ $scenario == eager ]]; then export CUDA_MODULE_LOADING=EAGER; fi
  rc=0
  timeout 55 env LD_PRELOAD="$work/build/libvgpu-control.so" "$work/probe" "$scenario" || rc=$?
  echo "verdict $scenario $rc"
  case $rc in
    0) ;;
    2) if [[ $status == 0 ]]; then status=2; fi ;;
    *) status=1 ;;
  esac
done
exit "$status"
