"""Patch a disposable baseline checkout for the single-threaded slot experiment."""

from pathlib import Path
import sys


def patch_loader(path, mode):
    body = path.read_text()
    cuda = "int get_host_device_index_by_cuda_device(CUdevice device) {"
    nvml = "int get_host_device_index_by_nvml_device(nvmlDevice_t device) {"
    if body.count(cuda) != 1 or body.count(nvml) != 1:
        raise SystemExit("unexpected loader revision")
    refresh = "\n  migration_probe_refresh_device_indices();"
    helper = """/*
 * Single-process migration experiment. The target configuration is ready
 * before restore. Production rebind must drain readers and publish the
 * new maps and shared resources together.
 */
void init_nvml_to_host_device_index(void);

static void migration_probe_refresh_device_indices(void) {
  static unsigned char binding;
  unsigned char current = g_vgpu_config ? g_vgpu_config->_hdr_reserved[0] : 0;
  if (current == binding) return;

  binding = current;
  pthread_mutex_lock(&device_index_mutex);
  for (int i = 0; i < MAX_DEVICE_COUNT; i++) {
    cuda_to_host_device_index[i] = -1;
    cuda_to_nvml_device_index[i] = -1;
    nvml_to_host_device_index[i] = -1;
  }
  pthread_mutex_unlock(&device_index_mutex);
  init_nvml_to_host_device_index();
}

"""
    if mode == "--pod-identity":
        helper = helper.replace(
            "  static unsigned char binding;\n"
            "  unsigned char current = g_vgpu_config ? g_vgpu_config->_hdr_reserved[0] : 0;\n"
            "  if (current == binding) return;\n\n"
            "  binding = current;",
            """  static char bound_pod[UUID_BUFFER_SIZE];
  static int bound;
  if (g_vgpu_config == NULL || g_vgpu_config->pod_uid[0] == '\\0') return;
  if (!bound) {
    memcpy(bound_pod, g_vgpu_config->pod_uid, sizeof(bound_pod));
    bound = 1;
    return;
  }
  if (memcmp(bound_pod, g_vgpu_config->pod_uid, sizeof(bound_pod)) == 0) return;
  memcpy(bound_pod, g_vgpu_config->pod_uid, sizeof(bound_pod));
  LOGGER(WARNING, "migration probe detected the target Pod identity");""",
        )
    nvml_first = mode in ("--nvml-first", "--pod-identity")
    anchor = nvml if nvml_first else cuda
    body = body.replace(anchor, helper + anchor)
    if nvml_first:
        body = body.replace(nvml, nvml + refresh)
    body = body.replace(cuda, cuda + refresh)
    path.write_text(body)


if __name__ == "__main__":
    if len(sys.argv) not in (2, 3) or (len(sys.argv) == 3 and sys.argv[2] not in ("--nvml-first", "--pod-identity")):
        raise SystemExit("usage: migration-rebind-prototype.py DISPOSABLE_LOADER_C [--nvml-first|--pod-identity]")
    patch_loader(Path(sys.argv[1]), sys.argv[2] if len(sys.argv) == 3 else "")
