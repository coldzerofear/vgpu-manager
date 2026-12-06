# shellcheck shell=bash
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
# Sourced by the measurement scripts.
#
# libvgpu-control.so dlopens its own file at /etc/vgpu-manager/driver/ and
# resolves every hook it hands out through cuGetProcAddress / dlsym from that
# copy (src/loader.c, resolve_local_hook). With a different build behind that
# path, LD_PRELOAD alone puts the OTHER build's CUDA hooks into any program
# that reaches the driver through the runtime (Q-36).
#
# vgpu_use_lib <so>  points the path at the build under test; run it before
#   every run that loads another build. Fails (returns 1) when it cannot: a
#   run with the wrong copy behind the path is a wrong result, not a warning.
# The link's old target is put back when the script exits (vgpu_restore_lib;
# scripts call it from their EXIT trap).
VGPU_DRIVER_LINK=/etc/vgpu-manager/driver/libvgpu-control.so
VGPU_DRIVER_LINK_OLD=""
if [[ -L "$VGPU_DRIVER_LINK" ]]; then VGPU_DRIVER_LINK_OLD="$(readlink "$VGPU_DRIVER_LINK")"; fi
vgpu_use_lib() {
  if [[ -e "$VGPU_DRIVER_LINK" && ! -L "$VGPU_DRIVER_LINK" ]]; then
    echo "driver_link: $VGPU_DRIVER_LINK is a regular file; refusing to replace it" >&2
    return 1
  fi
  mkdir -p "$(dirname "$VGPU_DRIVER_LINK")" &&
    ln -sfn "$(readlink -f "$1")" "$VGPU_DRIVER_LINK" || {
    echo "driver_link: cannot point $VGPU_DRIVER_LINK at $1 (not root?)" >&2
    return 1
  }
}
vgpu_restore_lib() {
  if [[ -n "$VGPU_DRIVER_LINK_OLD" ]]; then ln -sfn "$VGPU_DRIVER_LINK_OLD" "$VGPU_DRIVER_LINK" 2>/dev/null || true; fi
}
