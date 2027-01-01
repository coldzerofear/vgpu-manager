#!/usr/bin/env bash
# Two disposable builds: identical fault injection, with and without retry credit.
set -euo pipefail
root=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
unset LD_PRELOAD CUDA_MODULE_DATA_LOADING
cp -r "$root/../.." "$work/library"
hook="$work/library/src/cuda_hook.c"
cp "$hook" "$work/original.c"
cc -std=gnu11 -O2 -Wall -Wextra -Werror -rdynamic -I/usr/local/cuda/include \
  "$root/probe_library_cold.c" -o "$work/probe" -Wl,-l:libcuda.so.1 -Wl,-l:libnvidia-ml.so.1
cmake -S "$work/library" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DVGPU_RUN_HOOK_CHECKS=OFF
for candidate in 0 1; do
  python3 - "$work/original.c" "$hook" "$candidate" <<'PY'
from pathlib import Path
import sys
s = Path(sys.argv[1]).read_text()
def replace(key, value):
    global s
    if s.count(key) != 1:
        raise SystemExit('Unexpected retry anchor: ' + key)
    s = s.replace(key, value)

dispatch = '  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetGlobal, dptr, bytes, library, name);'
replace(dispatch, '''  extern CUdeviceptr *probe_noise(size_t *) __attribute__((weak));
  size_t noise_bytes = 0;
  CUdeviceptr *noise = probe_noise ? probe_noise(&noise_bytes) : NULL;
  CUresult ret;
  if (noise) {
    /* Simulate NOT_FOUND without loading this library. The unrelated
     * allocation is real and is explicitly freed by the fixture. */
    ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemAlloc_v2, noise, noise_bytes);
    if (ret == CUDA_SUCCESS) ret = CUDA_ERROR_NOT_FOUND;
  } else {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetGlobal, dptr, bytes, library, name);
  }''')
if sys.argv[3] == '1':
    # A single library and two live contexts, no concurrent calls or handle reuse.
    begin = 'static library_call_action_t library_call_begin('
    replace(begin, '''static CUlibrary retry_library;
static CUcontext retry_context;

''' + begin)
    replace('  int mark_resident;', '  int mark_resident;\n  int global_lookup;')
    replace('  c->mark_resident = 0;', '  c->mark_resident = 0;\n  c->global_lookup = 0;')
    check = '  if (known &&\n      prepare_memory_allocation(device, cost, 0, &host_index, &c->lock) == MEMORY_PATH_OOM) {'
    replace(check, '''  c->global_lookup = !strcmp(what, "library global");
  int retry = c->global_lookup && retry_library == library && retry_context == ctx;
  if (retry) {
    retry_library = NULL;
    retry_context = NULL;
  }
  if (known && !retry &&
      prepare_memory_allocation(device, cost, 0, &host_index, &c->lock) == MEMORY_PATH_OOM) {''')
    record = '      library_cost_record(c->library, c->device, after - c->before);'
    replace(record, record + '''
      if (c->global_lookup && ret == CUDA_ERROR_NOT_FOUND) {
        retry_library = c->library;
        retry_context = c->ctx;
      }''')
Path(sys.argv[2]).write_text(s)
PY
  cmake --build "$work/build" --target vgpu-control -j6
  for op in missing-room unrelated; do
    for image in single pair; do
      rc=0
      timeout 30 env CUDA_MODULE_LOADING=LAZY EXPECT_LIMIT=1 LD_PRELOAD="$work/build/libvgpu-control.so" \
        "$work/probe" "$op" "$image" || rc=$?
      echo "retry candidate=$candidate op=$op image=$image verdict=$rc"
      expected=0
      if [[ $op == missing-room && $candidate == 0 ]]; then expected=3; fi
      if [[ $op == unrelated && $candidate == 1 ]]; then expected=2; fi
      [[ $rc == "$expected" ]] || exit 1
    done
  done
done
