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
# Fails when the log of a build / test run holds a compiler warning that is not
# on the known list. A warning the build lets through (a missing `return 0` is
# one: -Wreturn-type) must not pass the gate by being read past.
#
# Usage: check_build_warnings.sh <log> [<log> ...]
set -o errexit -o nounset -o pipefail

# Known and harmless: patterns of whole `file:line:col: warning: ...` lines.
KNOWN=(
  "_level_names" # include/hook.h, one per translation unit
)

rc=0
for log in "$@"; do
  while IFS= read -r line; do
    known=0
    for k in "${KNOWN[@]}"; do
      [[ "$line" == *"$k"* ]] && known=1
    done
    if ((known == 0)); then
      echo "new warning: $line" >&2
      rc=1
    fi
  done < <(grep -E '(:[0-9]+(:[0-9]+)?: |\([0-9]+\): )warning:' "$log" || true)
done
exit "$rc"
