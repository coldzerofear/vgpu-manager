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

/* The two G0 items that need CUDA. libcuda and libvulkan are both dlopen'ed;
 * <cuda.h> is used for types only.
 *
 *   vk_cuda_probe g04 vkfirst|cudafirst|cudaonly            G0-4
 *   vk_cuda_probe c2v same|cross <size-MiB>                 CUDA exports, Vulkan imports
 *   vk_cuda_probe c2v-dmabuf same|cross <size-MiB>          the same through dma-buf
 *   vk_cuda_probe v2c same|cross <size-MiB>                 Vulkan exports, CUDA imports
 *   vk_cuda_probe cu-orphan <size-MiB> <count> [keep]       vk_import_probe orphan, in CUDA;
 *                                                           keep = control, never released
 */
#define PROBE_TOOLKIT_NVML
#include <cuda.h>

#include "probe_vk_ext.h"
#include "probe_xproc.h"

#define XSTR_(x) #x
#define XSTR(x) XSTR_(x)
#define CUDA_FUNCS(X)                                                           \
  X(cuInit)                                                                     \
  X(cuDeviceGet)                                                                \
  X(cuDriverGetVersion)                                                         \
  X(cuDevicePrimaryCtxRetain)                                                   \
  X(cuCtxSetCurrent)                                                            \
  X(cuMemAlloc)                                                                 \
  X(cuMemFree)                                                                  \
  X(cuMemCreate)                                                                \
  X(cuMemRelease)                                                               \
  X(cuMemExportToShareableHandle)                                               \
  X(cuMemGetHandleForAddressRange)                                              \
  X(cuImportExternalMemory)                                                     \
  X(cuExternalMemoryGetMappedBuffer)                                            \
  X(cuDestroyExternalMemory)

static struct {
#define X(n) __typeof__(&n) n##_p;
  CUDA_FUNCS(X)
#undef X
} cu;

#define CUCHECK(call)                                                           \
  do {                                                                          \
    CUresult cr_ = (call);                                                      \
    if (cr_ != CUDA_SUCCESS) DIE("%s = %d", #call, cr_);                        \
  } while (0)

static void cuda_up(void) {
  void *lib = dlopen("libcuda.so.1", RTLD_NOW);
  if (lib == NULL) DIE("dlopen libcuda.so.1: %s", dlerror());
  /* XSTR so that the versioned name cuda.h maps each call to is the one looked up */
#define X(n) cu.n##_p = (__typeof__(&n))probe_sym(lib, XSTR(n));
  CUDA_FUNCS(X)
#undef X
  CUCHECK(cu.cuInit_p(0));
  CUdevice dev;
  CUcontext ctx;
  CUCHECK(cu.cuDeviceGet_p(&dev, 0));
  CUCHECK(cu.cuDevicePrimaryCtxRetain_p(&ctx, dev));
  CUCHECK(cu.cuCtxSetCurrent_p(ctx));
  int ver = 0;
  CUCHECK(cu.cuDriverGetVersion_p(&ver));
  printf("ENV cuda_driver_api=%d cuda_header=%d\n", ver, CUDA_VERSION);
}

/* ---- G0-4 ---------------------------------------------------------------- */

static probe_snapshot_t g_s;

static void self_view(const probe_nvml_t *n, const char *step, unsigned long long base_dev) {
  usleep(200000);
  probe_snapshot(n, &g_s);
  int ig, ic;
  unsigned long long g = probe_used(g_s.graphics, g_s.ngraphics, (unsigned int)getpid(), &ig);
  unsigned long long c = probe_used(g_s.compute, g_s.ncompute, (unsigned int)getpid(), &ic);
  printf("RESULT G0-4 step=%s in_gfx=%d in_comp=%d gfx=%llu comp=%llu same=%s dev=%llu d_dev=%lld\n",
         step, ig, ic, g, c, (ig && ic) ? (g == c ? "yes" : "NO") : "n/a", g_s.dev_used,
         (long long)(g_s.dev_used - base_dev));
}

static int cmd_g04(const char *mode) {
  const uint64_t vk_size = 256 * MIB, cu_size = 512 * MIB;
  probe_nvml_t n;
  probe_nvml_open(&n, NULL);
  probe_snapshot(&n, &g_s);
  unsigned long long base = g_s.dev_used;
  static probe_vk_t v;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  CUdeviceptr dptr = 0;
  int vk_first = strcmp(mode, "vkfirst") == 0, only = strcmp(mode, "cudaonly") == 0;
  self_view(&n, "start", base);
  for (int step = 0; step < 2; step++) {
    int do_vk = only ? 0 : (step == 0) == vk_first;
    if (only && step == 0) continue;
    if (do_vk) {
      probe_vk_load(&v);
      probe_vk_instance(&v);
      probe_vk_device(&v, 0, NULL, 0);
      self_view(&n, "vk_device", base);
      VKCHECK(probe_vk_alloc(&v, (uint32_t)probe_vk_vram_type(&v), vk_size, NULL, &mem));
      self_view(&n, "vk_alloc_256MiB", base);
    } else {
      cuda_up();
      self_view(&n, "cuda_context", base);
      CUCHECK(cu.cuMemAlloc_p(&dptr, cu_size));
      self_view(&n, "cuda_alloc_512MiB", base);
    }
  }
  CUCHECK(cu.cuMemFree_p(dptr));
  self_view(&n, "cuda_freed", base);
  if (mem) {
    v.vkFreeMemory(v.device, mem, NULL);
    self_view(&n, "vk_freed", base);
  }
  return 0;
}

/* ---- G0-5 with CUDA ------------------------------------------------------ */

enum { OP_CU_INIT = 1, OP_CU_CREATE, OP_CU_EXPORT, OP_CU_RELEASE, OP_CU_ALLOC, OP_CU_DMABUF,
       OP_CU_FREE, OP_CU_IMPORT, OP_CU_DESTROY_IMPORT, OP_VK_INIT, OP_VK_ALLOC_EXPORT,
       OP_VK_GET_FD, OP_VK_IMPORT_OPAQUE, OP_VK_IMPORT_DMABUF, OP_VK_FREE_EXPORT,
       OP_VK_FREE_IMPORT, OP_CU_ORPHAN, OP_CU_ORPHAN_CLOSE, OP_CU_KEEP };

/* One command table for both roles, so the same-process variants are just both
 * roles in one worker. */
static void worker(int sock) {
  static probe_vk_t v;
  static VkDeviceMemory exported, imported;
  static CUmemGenericAllocationHandle handle;
  static CUdeviceptr dptr, mapped;
  static CUexternalMemory ext;
  static int orphans[64], norphans;
  probe_msg_t m;
  int fd;
  while (probe_recv(sock, &m, &fd) == 0) {
    int out_fd = -1;
    m.result = 0;
    switch (m.op) {
      case OP_CU_INIT:
        cuda_up();
        break;
      case OP_CU_CREATE: {
        CUmemAllocationProp p;
        memset(&p, 0, sizeof(p));
        p.type = CU_MEM_ALLOCATION_TYPE_PINNED;
        p.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
        p.location.id = 0;
        p.requestedHandleTypes = CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR;
        m.result = cu.cuMemCreate_p(&handle, m.value, &p, 0);
        break;
      }
      case OP_CU_EXPORT:
        m.result = cu.cuMemExportToShareableHandle_p(&out_fd, handle,
                                                     CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR, 0);
        break;
      case OP_CU_RELEASE:
        m.result = cu.cuMemRelease_p(handle);
        break;
      case OP_CU_ORPHAN: {
        /* create, export, release: only the fd keeps the allocation */
        CUmemAllocationProp p;
        memset(&p, 0, sizeof(p));
        p.type = CU_MEM_ALLOCATION_TYPE_PINNED;
        p.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
        p.requestedHandleTypes = CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR;
        m.result = cu.cuMemCreate_p(&handle, m.value, &p, 0);
        if (m.result == CUDA_SUCCESS) {
          if (norphans >= 64) DIE("too many orphans");
          m.result = cu.cuMemExportToShareableHandle_p(
              &orphans[norphans], handle, CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR, 0);
          if (m.result == CUDA_SUCCESS) norphans++;
          if (m.result == CUDA_SUCCESS) m.result = cu.cuMemRelease_p(handle);
        }
        break;
      }
      case OP_CU_KEEP: {
        CUmemAllocationProp p;
        memset(&p, 0, sizeof(p));
        p.type = CU_MEM_ALLOCATION_TYPE_PINNED;
        p.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
        p.requestedHandleTypes = CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR;
        m.result = cu.cuMemCreate_p(&handle, m.value, &p, 0);
        break;
      }
      case OP_CU_ORPHAN_CLOSE:
        while (norphans > 0) close(orphans[--norphans]);
        break;
      case OP_CU_ALLOC:
        m.result = cu.cuMemAlloc_p(&dptr, m.value);
        break;
      case OP_CU_DMABUF:
        m.result = cu.cuMemGetHandleForAddressRange_p(&out_fd, dptr, m.value,
                                                      CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD, 0);
        break;
      case OP_CU_FREE:
        m.result = cu.cuMemFree_p(dptr);
        break;
      case OP_CU_IMPORT: {
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC d;
        memset(&d, 0, sizeof(d));
        d.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
        d.handle.fd = fd;
        d.size = m.value;
        m.result = cu.cuImportExternalMemory_p(&ext, &d);
        if (m.result == CUDA_SUCCESS) {
          CUDA_EXTERNAL_MEMORY_BUFFER_DESC b;
          memset(&b, 0, sizeof(b));
          b.size = m.value;
          m.result = cu.cuExternalMemoryGetMappedBuffer_p(&mapped, ext, &b);
        } else {
          close(fd);
        }
        fd = -1;
        break;
      }
      case OP_CU_DESTROY_IMPORT:
        m.result = cu.cuMemFree_p(mapped);
        if (m.result == CUDA_SUCCESS) m.result = cu.cuDestroyExternalMemory_p(ext);
        break;
      case OP_VK_INIT:
        probe_vk_up_external(&v);
        break;
      case OP_VK_ALLOC_EXPORT:
        m.result = probe_vk_alloc_export(&v, m.value, &exported);
        break;
      case OP_VK_GET_FD:
        out_fd = probe_vk_export_fd(&v, exported);
        break;
      case OP_VK_IMPORT_OPAQUE:
      case OP_VK_IMPORT_DMABUF:
        if (fd < 0) DIE("import without fd");
        m.result = probe_vk_import(&v, fd, m.value,
                                   m.op == OP_VK_IMPORT_OPAQUE
                                       ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
                                       : VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                                   &imported);
        fd = -1;
        break;
      case OP_VK_FREE_EXPORT:
        v.vkFreeMemory(v.device, exported, NULL);
        break;
      case OP_VK_FREE_IMPORT:
        v.vkFreeMemory(v.device, imported, NULL);
        imported = VK_NULL_HANDLE;
        break;
      default:
        DIE("unknown op %d", m.op);
    }
    if (fd >= 0) DIE("unexpected fd with op %d", m.op);
    probe_send(sock, &m, m.result == 0 ? out_fd : -1);
    if (out_fd >= 0) close(out_fd);
  }
}

typedef struct {
  probe_worker_t a, b_storage;
  probe_worker_t *b; /* NULL when both roles live in a */
  probe_worker_t *imp;
  probe_nvml_t n;
} pair_t;

static void pair_up(pair_t *p, int cross, const char *a_name, const char *b_name) {
  probe_spawn(&p->a, cross ? a_name : "self", worker);
  p->b = NULL;
  p->imp = &p->a;
  if (cross) {
    probe_spawn(&p->b_storage, b_name, worker);
    p->b = &p->b_storage;
    p->imp = p->b;
  }
  probe_nvml_open(&p->n, NULL);
}

static int cmd_c2v(int cross, uint64_t size, int dmabuf) {
  static pair_t p;
  pair_up(&p, cross, "cuda", "vulkan");
  probe_call(&p.a, OP_CU_INIT, 0, -1, NULL);
  probe_call(p.imp, OP_VK_INIT, 0, -1, NULL);
  probe_obs_t base = probe_observe(&p.n, "ready(baseline)", &p.a, p.b, NULL);
  probe_msg_t m = probe_call(&p.a, dmabuf ? OP_CU_ALLOC : OP_CU_CREATE, size, -1, NULL);
  if (m.result) goto done;
  probe_observe(&p.n, "cuda_allocated", &p.a, p.b, &base);
  int fd = -1;
  m = probe_call(&p.a, dmabuf ? OP_CU_DMABUF : OP_CU_EXPORT, size, -1, &fd);
  if (m.result || fd < 0) {
    printf("RESULT G0-5 cuda_export_failed result=%d\n", m.result);
    goto done;
  }
  m = probe_call(p.imp, dmabuf ? OP_VK_IMPORT_DMABUF : OP_VK_IMPORT_OPAQUE, size, fd, NULL);
  close(fd);
  printf("RESULT G0-5 vulkan_import_of_cuda_%s VkResult=%d\n", dmabuf ? "dmabuf" : "opaque_fd",
         m.result);
  if (m.result) goto done;
  probe_observe(&p.n, "vulkan_imported", &p.a, p.b, &base);
  probe_call(&p.a, dmabuf ? OP_CU_FREE : OP_CU_RELEASE, 0, -1, NULL);
  probe_observe(&p.n, "cuda_released_vulkan_still_imports", &p.a, p.b, &base);
  probe_call(p.imp, OP_VK_FREE_IMPORT, 0, -1, NULL);
  probe_observe(&p.n, "vulkan_import_freed", &p.a, p.b, &base);
done:
  probe_finish(&p.a);
  if (p.b) probe_finish(p.b);
  return 0;
}

static int cmd_v2c(int cross, uint64_t size) {
  static pair_t p;
  pair_up(&p, cross, "vulkan", "cuda");
  probe_call(&p.a, OP_VK_INIT, 0, -1, NULL);
  probe_call(p.imp, OP_CU_INIT, 0, -1, NULL);
  probe_obs_t base = probe_observe(&p.n, "ready(baseline)", &p.a, p.b, NULL);
  probe_msg_t m = probe_call(&p.a, OP_VK_ALLOC_EXPORT, size, -1, NULL);
  if (m.result) goto done;
  probe_observe(&p.n, "vulkan_allocated_exportable", &p.a, p.b, &base);
  int fd = -1;
  probe_call(&p.a, OP_VK_GET_FD, 0, -1, &fd);
  m = probe_call(p.imp, OP_CU_IMPORT, size, fd, NULL);
  close(fd);
  printf("RESULT G0-5 cuda_import_of_vulkan_opaque_fd CUresult=%d\n", m.result);
  if (m.result) goto done;
  probe_observe(&p.n, "cuda_imported_and_mapped", &p.a, p.b, &base);
  probe_call(&p.a, OP_VK_FREE_EXPORT, 0, -1, NULL);
  probe_observe(&p.n, "vulkan_freed_cuda_still_imports", &p.a, p.b, &base);
  probe_call(p.imp, OP_CU_DESTROY_IMPORT, 0, -1, NULL);
  probe_observe(&p.n, "cuda_import_destroyed", &p.a, p.b, &base);
done:
  probe_finish(&p.a);
  if (p.b) probe_finish(p.b);
  return 0;
}

static int cmd_cu_orphan(uint64_t size, int count, int keep) {
  static pair_t p;
  pair_up(&p, 0, "cuda", "cuda");
  probe_call(&p.a, OP_CU_INIT, 0, -1, NULL);
  probe_obs_t base = probe_observe(&p.n, "ready(baseline)", &p.a, NULL, NULL);
  for (int i = 0; i < count; i++) {
    probe_msg_t m = probe_call(&p.a, keep ? OP_CU_KEEP : OP_CU_ORPHAN, size, -1, NULL);
    if (m.result) {
      printf("RESULT CU-ORPHAN keep=%d refused_at_round=%d CUresult=%d\n", keep, i + 1, m.result);
      break;
    }
    char step[64];
    snprintf(step, sizeof(step), "round%d_%s", i + 1,
             keep ? "create_keep" : "create_export_release_keep_fd");
    probe_observe(&p.n, step, &p.a, NULL, &base);
  }
  probe_call(&p.a, OP_CU_ORPHAN_CLOSE, 0, -1, NULL);
  probe_observe(&p.n, "orphan_fds_closed", &p.a, NULL, &base);
  probe_finish(&p.a);
  return 0;
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char *cmd = argc > 1 ? argv[1] : "";
  probe_env_header("vk_cuda_probe");
  printf("CMD");
  for (int i = 1; i < argc; i++) printf(" %s", argv[i]);
  putchar('\n');
  if (strcmp(cmd, "g04") == 0 && argc > 2) return cmd_g04(argv[2]);
  if (strcmp(cmd, "cu-orphan") == 0 && argc > 3) {
    return cmd_cu_orphan(strtoull(argv[2], NULL, 10) * MIB, atoi(argv[3]),
                         argc > 4 && strcmp(argv[4], "keep") == 0);
  }
  if (argc > 3) {
    int cross = strcmp(argv[2], "cross") == 0;
    uint64_t size = strtoull(argv[3], NULL, 10) * MIB;
    if (strcmp(cmd, "c2v") == 0) return cmd_c2v(cross, size, 0);
    if (strcmp(cmd, "c2v-dmabuf") == 0) return cmd_c2v(cross, size, 1);
    if (strcmp(cmd, "v2c") == 0) return cmd_v2c(cross, size);
  }
  fprintf(stderr, "usage: %s g04 vkfirst|cudafirst|cudaonly | c2v|c2v-dmabuf|v2c same|cross MiB | cu-orphan MiB N [keep]\n",
          argv[0]);
  return 64;
}
