#!/usr/bin/env bash
#
# Assert what libvgpu-control.so links against.
#
# The library is preloaded into every process of a container, and the same file
# is the lupine checkpoint provider and the Vulkan layer. A new DT_NEEDED is
# loaded into all of them: libvulkan, libcuda or libnvidia-ml there would pull a
# driver into processes that never asked for one, before the library had a
# chance to decide anything. Only the C library's own parts are allowed.
#
# Usage:  check_needed_libs.sh <path/to/libvgpu-control.so>

set -o errexit
set -o nounset
set -o pipefail

SO_PATH="${1:-}"
if [[ -z "${SO_PATH}" ]]; then
  echo "usage: $0 <path/to/libvgpu-control.so>" >&2
  exit 2
fi
if [[ ! -f "${SO_PATH}" ]]; then
  echo "[FAIL] .so not found: ${SO_PATH}" >&2
  exit 1
fi
if ! command -v readelf >/dev/null 2>&1; then
  echo "[SKIP] readelf not in PATH - cannot validate DT_NEEDED"
  exit 0
fi

# glibc 2.34 folded libdl and libpthread into libc; older ones list them apart.
ALLOWED='^(libc\.so\.6|libdl\.so\.2|libpthread\.so\.0|ld-linux-x86-64\.so\.2|ld-linux-aarch64\.so\.1)$'

needed=$(readelf -d "${SO_PATH}" | sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p')
if [[ -z "${needed}" ]]; then
  echo "[FAIL] no DT_NEEDED read from ${SO_PATH}: not a dynamic library?"
  exit 1
fi
unexpected=$(grep -vE "${ALLOWED}" <<< "${needed}" || true)
if [[ -n "${unexpected}" ]]; then
  echo "[FAIL] $(basename "${SO_PATH}") has DT_NEEDED outside the C library:"
  while IFS= read -r lib; do echo "         - ${lib}"; done <<< "${unexpected}"
  exit 1
fi
echo "[PASS] DT_NEEDED: $(paste -sd' ' - <<< "${needed}")"
