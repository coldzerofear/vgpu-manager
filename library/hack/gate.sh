#!/usr/bin/env bash
# Copyright (c) 2026, vgpu-manager authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# The pre-commit gate of this series (docs/vulkan_sm_limit_design.md 10):
# the shell lint CI runs, static checks, the export checks with and without the Vulkan layer, the
# no-GPU, Vulkan and sanitizer tests, and no compiler warning outside the
# known list. About 15-20 minutes; run it in the background.
# Usage: hack/gate.sh <library dir> <logfile>   (ends with GATE OK / GATE FAILED)
L="$1"; LOG="$2"; : >"$LOG"
cd "$L" || exit 2
B="$L/build_test/"
step() { local name="$1"; shift; echo "=== $name" | tee -a "$LOG"; if "$@" >>"$LOG" 2>&1; then echo "    ok" | tee -a "$LOG"; else echo "    FAILED rc=$?" | tee -a "$LOG"; FAIL=1; fi; }
FAIL=0
# The CI step over every tracked shell script, run from the repository root
# exactly as CI runs it; a missing shellcheck fails the gate rather than
# skipping the step.
shellcheck_all() {
  command -v shellcheck >/dev/null || { echo "shellcheck not installed"; return 1; }
  (cd "$L/.." && git ls-files -z '*.sh' | xargs -0 -r shellcheck --severity=warning)
}
step shellcheck shellcheck_all
step check make check WITH_CUDA_TOOLS=OFF BUILD_DIR="$B"
grep -q "Checking .*\.c" "$LOG" || { echo "    cppcheck did not run" | tee -a "$LOG"; FAIL=1; }
step check-exports-on make check-exports WITH_CUDA_TOOLS=OFF BUILD_DIR="$L/build_test/exp_on/"
if grep -q "BUILD_VULKAN_LAYER" CMakeLists.txt Makefile; then
  step check-exports-off make check-exports WITH_CUDA_TOOLS=OFF BUILD_VULKAN_LAYER=OFF BUILD_DIR="$L/build_test/exp_off/"
fi
step test-nogpu make test-nogpu WITH_CUDA_TOOLS=OFF TEST_TIMEOUT=900 BUILD_DIR="$B"
if grep -q "^test-vulkan:" Makefile; then step test-vulkan make test-vulkan WITH_CUDA_TOOLS=OFF BUILD_DIR="$B"; fi
step test-sanitize make test-sanitize WITH_CUDA_TOOLS=OFF TEST_TIMEOUT=900
if [ -x hack/check_build_warnings.sh ]; then
  echo "=== new-warnings" | tee -a "$LOG"
  if hack/check_build_warnings.sh "$LOG" >>"$LOG" 2>&1; then echo "    ok" | tee -a "$LOG"; else echo "    FAILED (new compiler warning)" | tee -a "$LOG"; FAIL=1; fi
fi
grep -E "^=== |PASS|FAIL|SKIP" "$LOG" | grep -cE " PASS$" | sed 's/^/PASS lines: /'
grep -E "FAIL|ERROR: AddressSanitizer|runtime error" "$LOG" | grep -v "^    ok" | head -20
echo "GATE $([ $FAIL = 0 ] && echo OK || echo FAILED)"
