# Sourced by the measurement scripts.
#
# libvgpu-control.so dlopens its own file at /etc/vgpu-manager/driver/ and
# resolves every hook it hands out through cuGetProcAddress / dlsym from that
# copy (src/loader.c, resolve_local_hook). With a different build behind that
# path, LD_PRELOAD alone puts the OTHER build's CUDA hooks into any program
# that reaches the driver through the runtime. vgpu_use_lib points the path at
# the build under test; run it before every run that loads another build.
VGPU_DRIVER_LINK=/etc/vgpu-manager/driver/libvgpu-control.so
vgpu_use_lib() {
  if [[ -L "$VGPU_DRIVER_LINK" || ! -e "$VGPU_DRIVER_LINK" ]]; then
    { mkdir -p "$(dirname "$VGPU_DRIVER_LINK")" && ln -sfn "$(readlink -f "$1")" "$VGPU_DRIVER_LINK"; } 2>/dev/null ||
      echo "driver_link: cannot point $VGPU_DRIVER_LINK at $1 (not root?)" >&2
  else
    echo "driver_link: $VGPU_DRIVER_LINK is a regular file, not replaced" >&2
  fi
}
