/*
 * Copyright (c) 2026, vgpu-manager authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* G0-5, Vulkan to Vulkan: who NVML charges for opaque-fd shared memory.
 *
 *   vk_import_probe same   <size-MiB>           export + import in one process
 *   vk_import_probe cross  <size-MiB>           export in A, import in B
 *   vk_import_probe orphan <size-MiB> <count>   export, free, keep only the fd
 */
#include "probe_vk_ext.h"
#include "probe_xproc.h"

enum { OP_INIT = 1, OP_ALLOC_EXPORT, OP_GET_FD, OP_IMPORT, OP_FREE_EXPORT, OP_FREE_IMPORT,
       OP_DESTROY, OP_FD_CLOSE };

#define MAX_HELD 64

static void worker(int sock) {
  static probe_vk_t v;
  VkDeviceMemory exported = VK_NULL_HANDLE, imported[MAX_HELD];
  int nimported = 0;
  probe_msg_t m;
  int fd;
  while (probe_recv(sock, &m, &fd) == 0) {
    int out_fd = -1;
    m.result = 0;
    switch (m.op) {
      case OP_INIT:
        probe_vk_up_external(&v);
        break;
      case OP_ALLOC_EXPORT:
        m.result = probe_vk_alloc_export(&v, m.value, &exported);
        break;
      case OP_GET_FD:
        out_fd = probe_vk_export_fd(&v, exported);
        break;
      case OP_IMPORT:
        if (fd < 0 || nimported >= MAX_HELD) DIE("import without fd");
        m.result = probe_vk_import(&v, fd, m.value, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                                   &imported[nimported]);
        if (m.result == VK_SUCCESS) nimported++;
        fd = -1;
        break;
      case OP_FREE_EXPORT:
        v.vkFreeMemory(v.device, exported, NULL);
        exported = VK_NULL_HANDLE;
        break;
      case OP_FREE_IMPORT:
        while (nimported > 0) v.vkFreeMemory(v.device, imported[--nimported], NULL);
        break;
      case OP_DESTROY:
        probe_vk_close(&v);
        break;
      default:
        DIE("unknown op %d", m.op);
    }
    if (fd >= 0) DIE("unexpected fd with op %d", m.op);
    probe_send(sock, &m, out_fd);
    if (out_fd >= 0) close(out_fd);
  }
}

static void run_cross(uint64_t size) {
  probe_worker_t a, b;
  probe_spawn(&a, "exporter", worker);
  probe_spawn(&b, "importer", worker);
  probe_nvml_t n;
  probe_nvml_open(&n, NULL);
  probe_call(&a, OP_INIT, 0, -1, NULL);
  probe_call(&b, OP_INIT, 0, -1, NULL);
  probe_obs_t base = probe_observe(&n, "both_devices_ready(baseline)", &a, &b, NULL);
  probe_observe(&n, "control_nothing_done", &a, &b, &base);
  probe_call(&a, OP_ALLOC_EXPORT, size, -1, NULL);
  probe_observe(&n, "A_allocated_exportable", &a, &b, &base);
  int fd = -1;
  probe_call(&a, OP_GET_FD, 0, -1, &fd);
  probe_observe(&n, "A_exported_fd", &a, &b, &base);
  probe_call(&b, OP_IMPORT, size, fd, NULL);
  close(fd);
  probe_observe(&n, "B_imported", &a, &b, &base);
  probe_call(&a, OP_FREE_EXPORT, 0, -1, NULL);
  probe_observe(&n, "A_freed_B_still_imports", &a, &b, &base);
  probe_call(&a, OP_DESTROY, 0, -1, NULL);
  probe_observe(&n, "A_destroyed_device", &a, &b, &base);
  probe_finish(&a);
  probe_observe(&n, "A_process_exited", &a, &b, &base);
  probe_call(&b, OP_FREE_IMPORT, 0, -1, NULL);
  probe_observe(&n, "B_freed_import", &a, &b, &base);
  probe_call(&b, OP_DESTROY, 0, -1, NULL);
  probe_finish(&b);
}

static void run_same(uint64_t size) {
  probe_worker_t a;
  probe_spawn(&a, "self", worker);
  probe_nvml_t n;
  probe_nvml_open(&n, NULL);
  probe_call(&a, OP_INIT, 0, -1, NULL);
  probe_obs_t base = probe_observe(&n, "device_ready(baseline)", &a, NULL, NULL);
  probe_msg_t exported = probe_call(&a, OP_ALLOC_EXPORT, size, -1, NULL);
  probe_observe(&n, "allocated_exportable", &a, NULL, &base);
  int fd = -1;
  probe_call(&a, OP_GET_FD, 0, -1, &fd);
  probe_msg_t imported = probe_call(&a, OP_IMPORT, size, fd, NULL);
  close(fd);
  probe_observe(&n, "imported_in_same_process", &a, NULL, &base);
  printf("RESULT SAME size=%llu export_alloc=%d import=%d\n", (unsigned long long)size, exported.result,
         imported.result);
  probe_call(&a, OP_FREE_EXPORT, 0, -1, NULL);
  probe_observe(&n, "original_freed_import_alive", &a, NULL, &base);
  probe_call(&a, OP_FREE_IMPORT, 0, -1, NULL);
  probe_observe(&n, "import_freed", &a, NULL, &base);
  probe_call(&a, OP_DESTROY, 0, -1, NULL);
  probe_finish(&a);
}

/* Export, free the VkDeviceMemory, keep only the fd: is the memory still
 * reserved on the device, and is anybody charged for it? If it is reserved and
 * uncharged, a limit computed from per-process usage can be walked past. */
static void orphan_worker(int sock) {
  static probe_vk_t v;
  static int fds[MAX_HELD];
  static VkDeviceMemory imported[MAX_HELD];
  int nfds = 0, nimp = 0;
  probe_msg_t m;
  while (probe_recv(sock, &m, NULL) == 0) {
    m.result = 0;
    if (m.op == OP_INIT) {
      probe_vk_up_external(&v);
    } else if (m.op == OP_ALLOC_EXPORT) {
      /* one full round: allocate, export, free; only the fd survives */
      VkDeviceMemory mem;
      m.result = probe_vk_alloc_export(&v, m.value, &mem);
      if (m.result == VK_SUCCESS) {
        fds[nfds++] = probe_vk_export_fd(&v, mem);
        v.vkFreeMemory(v.device, mem, NULL);
      }
    } else if (m.op == OP_IMPORT) {
      while (nfds > 0) {
        m.result = probe_vk_import(&v, fds[--nfds], m.value,
                                   VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, &imported[nimp]);
        if (m.result != VK_SUCCESS) break;
        nimp++;
      }
      m.value = (uint64_t)nimp;
    } else if (m.op == OP_FREE_IMPORT) {
      while (nimp > 0) v.vkFreeMemory(v.device, imported[--nimp], NULL);
    } else if (m.op == OP_FD_CLOSE) {
      while (nfds > 0) close(fds[--nfds]);
    } else if (m.op == OP_DESTROY) {
      probe_vk_close(&v);
    }
    probe_send(sock, &m, -1);
  }
}

static void run_orphan(uint64_t size, int count) {
  probe_worker_t a;
  probe_spawn(&a, "self", orphan_worker);
  probe_nvml_t n;
  probe_nvml_open(&n, NULL);
  probe_call(&a, OP_INIT, 0, -1, NULL);
  probe_obs_t base = probe_observe(&n, "device_ready(baseline)", &a, NULL, NULL);
  if (count > MAX_HELD) count = MAX_HELD;
  int refused = 0, result = 0, held = count;
  for (int i = 0; i < count; i++) {
    probe_msg_t r = probe_call(&a, OP_ALLOC_EXPORT, size, -1, NULL);
    if (r.result != 0) {
      refused = i + 1;
      result = r.result;
      held = i;
      break;
    }
    char step[64];
    snprintf(step, sizeof(step), "round%d_alloc_export_free_keep_fd", i + 1);
    probe_observe(&n, step, &a, NULL, &base);
  }
  printf("RESULT ORPHAN size=%llu refused_at_round=%d result=%d\n", (unsigned long long)size, refused, result);
  probe_call(&a, OP_IMPORT, size, -1, NULL);
  probe_observe(&n, "all_orphan_fds_imported", &a, NULL, &base);
  probe_call(&a, OP_FREE_IMPORT, 0, -1, NULL);
  probe_observe(&n, "imports_freed", &a, NULL, &base);
  /* second half: the same, released by closing the fds instead */
  for (int i = 0; i < held; i++) probe_call(&a, OP_ALLOC_EXPORT, size, -1, NULL);
  probe_observe(&n, "orphans_again", &a, NULL, &base);
  probe_call(&a, OP_FD_CLOSE, 0, -1, NULL);
  probe_observe(&n, "orphan_fds_closed", &a, NULL, &base);
  /* the room is back once the fds are closed */
  probe_msg_t again = probe_call(&a, OP_ALLOC_EXPORT, size, -1, NULL);
  printf("RESULT ORPHAN after_close alloc=%d\n", again.result);
  probe_call(&a, OP_FD_CLOSE, 0, -1, NULL);
  probe_call(&a, OP_DESTROY, 0, -1, NULL);
  probe_finish(&a);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char *cmd = argc > 1 ? argv[1] : "";
  uint64_t size = argc > 2 ? strtoull(argv[2], NULL, 10) * MIB : 0;
  probe_env_header("vk_import_probe");
  printf("CMD");
  for (int i = 1; i < argc; i++) printf(" %s", argv[i]);
  putchar('\n');
  if (strcmp(cmd, "same") == 0 && size) {
    run_same(size);
  } else if (strcmp(cmd, "cross") == 0 && size) {
    run_cross(size);
  } else if (strcmp(cmd, "orphan") == 0 && size && argc > 3) {
    run_orphan(size, atoi(argv[3]));
  } else {
    fprintf(stderr, "usage: %s same MiB|cross MiB|orphan MiB N\n", argv[0]);
    return 64;
  }
  return 0;
}
