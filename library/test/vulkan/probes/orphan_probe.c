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

/* S0 gate of docs/library_orphan_export_accounting_design.md.
 *
 *   orphan_probe s1                       S0-1  can the export fds be registered in epoll
 *   orphan_probe s2                       S0-2  what keeps a registration alive; imports
 *   orphan_probe owner [nondumpable]      S0-3  build an epoll of export fds, wait on stdin
 *   orphan_probe read <pid> <epfd>        S0-3  read and parse another process's fdinfo
 *   orphan_probe s4                       S0-4  unattributed memory
 *   orphan_probe hold <count>             S0-5  owner with <count> registrations
 *   orphan_probe time <pid> <epfd> <it>   S0-5  cost of one fdinfo read + parse
 *   orphan_probe s4x <src> <dst> <order>  S0-4  who NVML charges for an import;
 *                                               src/dst vk|cuda, order free_first|import_first|same|exit
 *   orphan_probe s6                       S0-6  legacy CUDA IPC
 */
#define PROBE_TOOLKIT_NVML
#include <cuda.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>

#include "probe_vk_ext.h"
#include "probe_xproc.h"

#define XSTR_(x) #x
#define XSTR(x) XSTR_(x)
#define CUDA_FUNCS(X)                                                           \
  X(cuInit)                                                                     \
  X(cuDeviceGet)                                                                \
  X(cuDevicePrimaryCtxRetain)                                                   \
  X(cuCtxSetCurrent)                                                            \
  X(cuMemAlloc)                                                                 \
  X(cuMemFree)                                                                  \
  X(cuMemCreate)                                                                \
  X(cuMemRelease)                                                               \
  X(cuMemExportToShareableHandle)                                               \
  X(cuMemImportFromShareableHandle)                                             \
  X(cuImportExternalMemory)                                                     \
  X(cuExternalMemoryGetMappedBuffer)                                            \
  X(cuDestroyExternalMemory)                                                    \
  X(cuMemAddressReserve)                                                        \
  X(cuMemAddressFree)                                                           \
  X(cuMemMap)                                                                   \
  X(cuMemUnmap)                                                                 \
  X(cuMemSetAccess)                                                             \
  X(cuMemsetD8)                                                                 \
  X(cuIpcGetMemHandle)                                                          \
  X(cuIpcOpenMemHandle)                                                         \
  X(cuIpcCloseMemHandle)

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
  static int up;
  if (up) return;
  void *lib = dlopen("libcuda.so.1", RTLD_NOW);
  if (lib == NULL) DIE("dlopen libcuda.so.1: %s", dlerror());
#define X(n) cu.n##_p = (__typeof__(&n))probe_sym(lib, XSTR(n));
  CUDA_FUNCS(X)
#undef X
  CUCHECK(cu.cuInit_p(0));
  CUdevice dev;
  CUcontext ctx;
  CUCHECK(cu.cuDeviceGet_p(&dev, 0));
  CUCHECK(cu.cuDevicePrimaryCtxRetain_p(&ctx, dev));
  CUCHECK(cu.cuCtxSetCurrent_p(ctx));
  up = 1;
}

static probe_vk_t g_vk;
static int g_dmabuf;

/* VK_EXT_external_memory_dma_buf is only offered to a process that can open the
 * DRM render node, so a user outside the render group gets opaque fds alone. */
static void vk_up(void) {
  static int up;
  if (up) return;
  probe_vk_load(&g_vk);
  probe_vk_instance(&g_vk);
  PFN_vkEnumerateDeviceExtensionProperties en =
      (PFN_vkEnumerateDeviceExtensionProperties)g_vk.gipa(g_vk.instance,
                                                          "vkEnumerateDeviceExtensionProperties");
  static VkExtensionProperties ext[1024];
  uint32_t n = 1024;
  en(g_vk.phys, NULL, &n, ext);
  for (uint32_t i = 0; i < n; i++) {
    if (strcmp(ext[i].extensionName, k_ext_fd[1]) == 0) g_dmabuf = 1;
  }
  printf("ENV uid=%d VK_EXT_external_memory_dma_buf=%s\n", (int)getuid(),
         g_dmabuf ? "offered" : "not offered");
  probe_vk_device(&g_vk, 0, k_ext_fd, g_dmabuf ? 2 : 1);
  if (g_vk.vkGetMemoryFdKHR == NULL) DIE("no vkGetMemoryFdKHR");
  up = 1;
}

/* ---- the three kinds of exported fd --------------------------------------- */

typedef enum { K_VK_OPAQUE, K_VK_DMABUF, K_CUDA_POSIX, NKINDS } kind_t;
static const char *k_kind[NKINDS] = {"vk_opaque_fd", "vk_dma_buf", "cuda_posix_fd"};

static CUresult cuda_create_exportable(CUmemGenericAllocationHandle *h, uint64_t size) {
  CUmemAllocationProp p;
  memset(&p, 0, sizeof(p));
  p.type = CU_MEM_ALLOCATION_TYPE_PINNED;
  p.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  p.location.id = 0;
  p.requestedHandleTypes = CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR;
  return cu.cuMemCreate_p(h, size, &p, 0);
}

static VkResult vk_alloc_exportable(VkDeviceMemory *mem, uint64_t size,
                                    VkExternalMemoryHandleTypeFlagBits type) {
  VkExportMemoryAllocateInfo e = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                  .handleTypes = type};
  return probe_vk_alloc(&g_vk, (uint32_t)probe_vk_vram_type(&g_vk), size, &e, mem);
}

static VkResult vk_get_fd(VkDeviceMemory mem, VkExternalMemoryHandleTypeFlagBits type, int *fd) {
  VkMemoryGetFdInfoKHR gi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
                             .memory = mem,
                             .handleType = type};
  *fd = -1;
  return g_vk.vkGetMemoryFdKHR(g_vk.device, &gi, fd);
}

/* Allocate, export, drop the memory object: the fd is all that is left. Returns
 * -1 when the kind cannot be exported here. */
static int make_orphan(kind_t kind, uint64_t size) {
  int fd = -1;
  if (kind == K_CUDA_POSIX) {
    cuda_up();
    CUmemGenericAllocationHandle h;
    CUresult r = cuda_create_exportable(&h, size);
    if (r != CUDA_SUCCESS) {
      printf("EXPORT %s cuMemCreate=%d\n", k_kind[kind], r);
      return -1;
    }
    r = cu.cuMemExportToShareableHandle_p(&fd, h, CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR, 0);
    printf("EXPORT %s cuMemExportToShareableHandle=%d fd=%d\n", k_kind[kind], r, fd);
    CUCHECK(cu.cuMemRelease_p(h));
    return r == CUDA_SUCCESS ? fd : -1;
  }
  vk_up();
  if (kind == K_VK_DMABUF && !g_dmabuf) {
    printf("EXPORT %s extension not offered\n", k_kind[kind]);
    return -1;
  }
  VkExternalMemoryHandleTypeFlagBits type = kind == K_VK_OPAQUE
                                                ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
                                                : VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  VkDeviceMemory mem;
  VkResult r = vk_alloc_exportable(&mem, size, type);
  if (r != VK_SUCCESS) {
    printf("EXPORT %s vkAllocateMemory=%d\n", k_kind[kind], r);
    return -1;
  }
  r = vk_get_fd(mem, type, &fd);
  printf("EXPORT %s vkGetMemoryFdKHR=%d fd=%d\n", k_kind[kind], r, fd);
  g_vk.vkFreeMemory(g_vk.device, mem, NULL);
  return r == VK_SUCCESS ? fd : -1;
}

/* ---- epoll and fdinfo ------------------------------------------------------ */

static int ep_add(int ep, int fd, uint64_t data) {
  struct epoll_event ev = {.events = 0, .data.u64 = data};
  return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) == 0 ? 0 : errno;
}

typedef struct {
  int tfd;
  uint64_t data;
} reg_t;

/* Parses the "tfd:" / "data:" fields only, which is all the design relies on.
 * Returns the number of registrations, or -errno. */
static int fdinfo_read(int pid, int epfd, reg_t *out, int max, char *raw, size_t rawsz) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/fdinfo/%d", pid, epfd);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -errno;
  static char buf[1 << 18];
  size_t len = 0;
  ssize_t r;
  while ((r = read(fd, buf + len, sizeof(buf) - 1 - len)) > 0) len += (size_t)r;
  int err = r < 0 ? errno : 0;
  close(fd);
  if (err) return -err;
  buf[len] = 0;
  if (raw) snprintf(raw, rawsz, "%.*s", (int)rawsz - 1, buf);
  int n = 0;
  for (char *line = buf; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
    if (strncmp(line, "tfd:", 4) != 0) continue;
    int tfd = -1;
    uint64_t data = 0;
    char *d = strstr(line, "data:");
    if (sscanf(line, "tfd: %d", &tfd) != 1 || d == NULL) continue;
    if (sscanf(d, "data: %lx", &data) != 1) continue;
    if (n < max) out[n] = (reg_t){tfd, data};
    n++;
  }
  return n;
}

static int has_data(int ep, uint64_t data) {
  static reg_t regs[1024];
  int n = fdinfo_read((int)getpid(), ep, regs, 1024, NULL, 0);
  if (n < 0) DIE("own fdinfo: %s", strerror(-n));
  for (int i = 0; i < n; i++) {
    if (regs[i].data == data) return 1;
  }
  return 0;
}

static probe_nvml_t g_nvml;

static unsigned long long dev_used(void) {
  usleep(150000);
  static probe_snapshot_t s;
  probe_snapshot(&g_nvml, &s);
  return s.dev_used;
}

static const char *fd_state(int fd) {
  static char out[320];
  char path[64], target[256];
  snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
  ssize_t n = readlink(path, target, sizeof(target) - 1);
  if (n < 0) return "closed";
  target[n] = 0;
  snprintf(out, sizeof(out), "open->%s", target);
  return out;
}

/* ---- S0-1 ------------------------------------------------------------------ */

static int cmd_s1(void) {
  probe_nvml_open(&g_nvml, NULL);
  int ep = epoll_create1(EPOLL_CLOEXEC);
  /* controls: a pollable file registers, a regular file does not */
  int ev = eventfd(0, EFD_CLOEXEC);
  int file = open("/etc/os-release", O_RDONLY);
  int e1 = ep_add(ep, ev, 1), e2 = ep_add(ep, file, 2);
  printf("RESULT S0-1 control eventfd add=%s\n", e1 ? strerror(e1) : "ok");
  printf("RESULT S0-1 control regular_file add=%s\n", e2 ? strerror(e2) : "ok");
  int all = 1;
  for (kind_t k = 0; k < NKINDS; k++) {
    int fd = make_orphan(k, 64 * MIB);
    if (fd < 0) {
      printf("RESULT S0-1 %s export=FAILED\n", k_kind[k]);
      all = 0;
      continue;
    }
    int e = ep_add(ep, fd, 0x1000 + k);
    printf("RESULT S0-1 %s fd=%s EPOLL_CTL_ADD=%s in_fdinfo=%d\n", k_kind[k], fd_state(fd),
           e ? strerror(e) : "ok", e ? 0 : has_data(ep, 0x1000 + k));
    if (e) all = 0;
  }
  static reg_t regs[64];
  static char raw[8192];
  int n = fdinfo_read((int)getpid(), ep, regs, 64, raw, sizeof(raw));
  printf("FDINFO registrations=%d\n%s", n, raw);
  printf("VERDICT S0-1 %s\n", all ? "PASS" : "FAIL");
  return 0;
}

/* ---- S0-2 ------------------------------------------------------------------ */

/* A helper forked before any GPU initialisation: receives an fd over
 * SCM_RIGHTS and holds it until told to close it. */
enum { OP_TAKE = 1, OP_DROP };
static void fd_holder(int sock) {
  probe_msg_t m;
  int fd, held = -1;
  while (probe_recv(sock, &m, &fd) == 0) {
    if (m.op == OP_TAKE) held = fd;
    if (m.op == OP_DROP) {
      close(held);
      held = -1;
    }
    probe_send(sock, &m, -1);
  }
}

#define STEP(kind, what, data)                                                  \
  printf("RESULT S0-2 %s step=%s registered=%d dev_used=%llu\n", kind, what,    \
         has_data(ep, data), dev_used())

static void semantics(int ep, kind_t k, probe_worker_t *holder) {
  const char *name = k_kind[k];
  const uint64_t size = 256 * MIB;
  unsigned long long before = dev_used();
  printf("RESULT S0-2 %s step=baseline dev_used=%llu\n", name, before);

  /* control: nothing but the one fd; closing it must drop the registration */
  int fd = make_orphan(k, size);
  if (fd < 0) return;
  uint64_t data = 0x2000 + k * 16;
  if (ep_add(ep, fd, data)) DIE("add");
  STEP(name, "control_registered", data);
  close(fd);
  STEP(name, "control_only_fd_closed", data);

  fd = make_orphan(k, size);
  data++;
  if (ep_add(ep, fd, data)) DIE("add");
  int d = dup(fd);
  close(fd);
  STEP(name, "dup_then_original_closed", data);
  close(d);
  STEP(name, "dup_closed_too", data);

  fd = make_orphan(k, size);
  data++;
  if (ep_add(ep, fd, data)) DIE("add");
  if (dup2(fd, 700) != 700) DIE("dup2");
  close(fd);
  int squatter = open("/dev/null", O_RDONLY); /* takes the old number */
  printf("RESULT S0-2 %s step=old_number_reused old=%d new=%d\n", name, fd, squatter);
  STEP(name, "dup2_moved_old_number_reused", data);
  close(700);
  STEP(name, "moved_fd_closed", data);
  close(squatter);

  fd = make_orphan(k, size);
  data++;
  if (ep_add(ep, fd, data)) DIE("add");
  probe_call(holder, OP_TAKE, 0, fd, NULL);
  close(fd);
  STEP(name, "sent_by_SCM_RIGHTS_and_closed_here", data);
  probe_call(holder, OP_DROP, 0, -1, NULL);
  STEP(name, "receiver_closed", data);
}

typedef enum { I_VK_OPAQUE_TO_VK, I_VK_DMABUF_TO_VK, I_CUDA_TO_VK, I_VK_TO_CUDA_EXT,
               I_CUDA_TO_CUDA, NIMPORTS } import_t;
static const char *k_import[NIMPORTS] = {
    "vk_opaque->vkAllocateMemory", "vk_dmabuf->vkAllocateMemory", "cuda_posix->vkAllocateMemory",
    "vk_opaque->cuImportExternalMemory", "cuda_posix->cuMemImportFromShareableHandle"};

static void imports(int ep, import_t im) {
  const char *name = k_import[im];
  const uint64_t size = 256 * MIB;
  vk_up();
  cuda_up();
  unsigned long long before = dev_used();
  printf("RESULT S0-2 %s step=baseline dev_used=%llu\n", name, before);
  kind_t src = im == I_VK_DMABUF_TO_VK                 ? K_VK_DMABUF
               : im == I_CUDA_TO_VK || im == I_CUDA_TO_CUDA ? K_CUDA_POSIX
                                                            : K_VK_OPAQUE;
  int fd = make_orphan(src, size);
  if (fd < 0) return;
  uint64_t data = 0x3000 + im;
  if (ep_add(ep, fd, data)) DIE("add");
  STEP(name, "orphan_registered", data);

  VkDeviceMemory mem = VK_NULL_HANDLE;
  CUexternalMemory ext = NULL;
  CUdeviceptr mapped = 0;
  CUmemGenericAllocationHandle handle = 0;
  int ok = 0;
  if (im == I_VK_OPAQUE_TO_VK || im == I_VK_DMABUF_TO_VK || im == I_CUDA_TO_VK) {
    VkExternalMemoryHandleTypeFlagBits t = im == I_VK_DMABUF_TO_VK
                                               ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
                                               : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkImportMemoryFdInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .handleType = t, .fd = fd};
    uint32_t type = (uint32_t)probe_vk_vram_type(&g_vk);
    VkResult r = probe_vk_alloc(&g_vk, type, size, &info, &mem);
    printf("RESULT S0-2 %s import=%d fd_after=%s\n", name, r, fd_state(fd));
    ok = r == VK_SUCCESS;
  } else if (im == I_VK_TO_CUDA_EXT) {
    CUDA_EXTERNAL_MEMORY_HANDLE_DESC desc;
    memset(&desc, 0, sizeof(desc));
    desc.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
    desc.handle.fd = fd;
    desc.size = size;
    CUresult r = cu.cuImportExternalMemory_p(&ext, &desc);
    if (r == CUDA_SUCCESS) {
      CUDA_EXTERNAL_MEMORY_BUFFER_DESC b;
      memset(&b, 0, sizeof(b));
      b.size = size;
      r = cu.cuExternalMemoryGetMappedBuffer_p(&mapped, ext, &b);
    }
    printf("RESULT S0-2 %s import=%d fd_after=%s\n", name, r, fd_state(fd));
    ok = r == CUDA_SUCCESS;
  } else {
    CUresult r = cu.cuMemImportFromShareableHandle_p(&handle, (void *)(uintptr_t)fd,
                                                     CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR);
    printf("RESULT S0-2 %s import=%d fd_after=%s\n", name, r, fd_state(fd));
    ok = r == CUDA_SUCCESS;
  }
  STEP(name, "after_import", data);
  if (strcmp(fd_state(fd), "closed") != 0) {
    close(fd);
    STEP(name, "after_our_close", data);
  }
  if (ok) {
    if (mem) g_vk.vkFreeMemory(g_vk.device, mem, NULL);
    if (ext) {
      CUCHECK(cu.cuMemFree_p(mapped));
      CUCHECK(cu.cuDestroyExternalMemory_p(ext));
    }
    if (handle) CUCHECK(cu.cuMemRelease_p(handle));
    STEP(name, "imported_object_released", data);
  }
}

static int cmd_s2(void) {
  static probe_worker_t holder;
  probe_spawn(&holder, "holder", fd_holder);
  probe_nvml_open(&g_nvml, NULL);
  int ep = epoll_create1(EPOLL_CLOEXEC);
  vk_up();
  cuda_up();
  for (kind_t k = 0; k < NKINDS; k++) semantics(ep, k, &holder);
  for (import_t i = 0; i < NIMPORTS; i++) imports(ep, i);
  printf("RESULT S0-2 end dev_used=%llu\n", dev_used());
  probe_finish(&holder);
  return 0;
}

/* ---- S0-3 / S0-5: an owner of an epoll, and readers of it ------------------ */

static int cmd_owner(int count, int nondumpable) {
  int ep = epoll_create1(EPOLL_CLOEXEC);
  int sentinel = eventfd(0, EFD_CLOEXEC);
  if (ep_add(ep, sentinel, 0x5e5e5e5e00000000ULL | (uint64_t)getpid())) DIE("sentinel");
  if (count < 0) {
    /* one registration of each kind, with the bit layout of section 3.2 */
    for (kind_t k = 0; k < NKINDS; k++) {
      int fd = make_orphan(k, 64 * MIB);
      if (fd >= 0 && ep_add(ep, fd, (1ULL << 63) | (64ULL << 32) | (k + 1))) DIE("add");
    }
  } else {
    int fd = make_orphan(K_VK_OPAQUE, 16 * MIB);
    if (fd < 0) DIE("export");
    for (int i = 0; i < count; i++) {
      int d = i ? dup(fd) : fd;
      if (d < 0 || ep_add(ep, d, (1ULL << 63) | (16ULL << 32) | (uint64_t)(i + 1))) DIE("add %d", i);
    }
  }
  if (nondumpable && prctl(PR_SET_DUMPABLE, 0) != 0) DIE("prctl");
  printf("READY pid=%d epfd=%d uid=%d dumpable=%d\n", (int)getpid(), ep, (int)getuid(),
         prctl(PR_GET_DUMPABLE));
  fflush(stdout);
  char c;
  while (read(0, &c, 1) > 0) {
  }
  return 0;
}

static int cmd_read(int pid, int epfd) {
  static reg_t regs[1024];
  static char raw[8192];
  int n = fdinfo_read(pid, epfd, regs, 1024, raw, sizeof(raw));
  printf("READER uid=%d target_pid=%d epfd=%d\n", (int)getuid(), pid, epfd);
  if (n < 0) {
    printf("RESULT S0-3 read=FAILED errno=%s\n", strerror(-n));
    return 0;
  }
  printf("%s", raw);
  printf("RESULT S0-3 read=ok registrations=%d\n", n);
  for (int i = 0; i < n && i < 8; i++) {
    uint64_t d = regs[i].data;
    printf("PARSED tfd=%d data=0x%016lx magic=%lu host_index=%lu pages=%lu group=%lu\n", regs[i].tfd,
           d, d >> 63, (d >> 58) & 31, (d >> 32) & 0x3ffffff, d & 0xffffffffUL);
  }
  return 0;
}

static int cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static int cmd_time(int pid, int epfd, int it) {
  static reg_t regs[1024];
  uint64_t *ns = calloc((size_t)it, sizeof(*ns));
  if (!ns) DIE("oom");
  int n = 0;
  for (int i = 0; i < it; i++) {
    uint64_t t0 = probe_now_ns();
    n = fdinfo_read(pid, epfd, regs, 1024, NULL, 0);
    ns[i] = probe_now_ns() - t0;
    if (n < 0) DIE("fdinfo: %s", strerror(-n));
    usleep(500);
  }
  qsort(ns, (size_t)it, sizeof(*ns), cmp_u64);
  printf("RESULT S0-5 registrations=%d iterations=%d p50_us=%.1f p90_us=%.1f p99_us=%.1f max_us=%.1f\n",
         n, it, ns[it / 2] / 1e3, ns[(int)(it * 0.9)] / 1e3, ns[(int)(it * 0.99)] / 1e3,
         ns[it - 1] / 1e3);
  return 0;
}

/* ---- S0-4 ------------------------------------------------------------------ */

typedef nvmlReturn_t (*pfn_meminfo_v2)(nvmlDevice_t, nvmlMemory_v2_t *);
static pfn_meminfo_v2 g_meminfo_v2;

/* used of every process on the device, one entry per PID, the graphics list
 * winning -- what get_used_gpu_memory_by_device merges. */
static unsigned long long all_processes(const probe_snapshot_t *s, unsigned int *count) {
  unsigned long long sum = 0;
  unsigned int n = 0;
  for (unsigned int i = 0; i < s->ngraphics; i++) {
    sum += s->graphics[i].usedGpuMemory;
    n++;
  }
  for (unsigned int i = 0; i < s->ncompute; i++) {
    if (probe_find(s->graphics, s->ngraphics, s->compute[i].pid)) continue;
    sum += s->compute[i].usedGpuMemory;
    n++;
  }
  *count = n;
  return sum;
}

static long long g_base_unattr, g_base_unattr2;

static long long unattributed(const char *step, int set_base) {
  usleep(300000);
  static probe_snapshot_t s;
  probe_snapshot(&g_nvml, &s);
  unsigned int n;
  unsigned long long sum = all_processes(&s, &n);
  nvmlMemory_v2_t m2;
  memset(&m2, 0, sizeof(m2));
  m2.version = nvmlMemory_v2;
  if (g_meminfo_v2(g_nvml.dev, &m2) != NVML_SUCCESS) DIE("meminfo_v2");
  long long u = (long long)s.dev_used - (long long)sum;
  long long u2 = (long long)m2.used - (long long)sum;
  if (set_base) {
    g_base_unattr = u;
    g_base_unattr2 = u2;
  }
  printf("RESULT S0-4 step=%s v1_used=%llu v2_used=%llu v2_reserved=%llu processes=%u sum=%llu "
         "unattributed_v1=%lld delta_v1=%lld unattributed_v2=%lld delta_v2=%lld\n",
         step, s.dev_used, (unsigned long long)m2.used, (unsigned long long)m2.reserved, n, sum, u,
         u - g_base_unattr, u2, u2 - g_base_unattr2);
  return u;
}

enum { W_UP = 1, W_VK_ALLOC, W_VK_EXPORT_FREE, W_FDS_CLOSE, W_VK_IMPORT, W_VK_FREE_IMPORT,
       W_CU_MAP, W_CU_EXPORT, W_CU_RELEASE, W_CU_UNMAP, W_NOP };

static void s4_worker(int sock) {
  static VkDeviceMemory mem, imported;
  static CUmemGenericAllocationHandle handle;
  static CUdeviceptr va;
  static int fds[16], nfds;
  static uint64_t mapped_size;
  probe_msg_t m;
  int fd;
  while (probe_recv(sock, &m, &fd) == 0) {
    int out = -1;
    m.result = 0;
    switch (m.op) {
      case W_UP:
        vk_up();
        cuda_up();
        break;
      case W_VK_ALLOC:
        m.result = vk_alloc_exportable(&mem, m.value, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT);
        break;
      case W_VK_EXPORT_FREE:
        m.result = vk_get_fd(mem, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, &fds[nfds]);
        if (m.result == 0) out = dup(fds[nfds++]);
        g_vk.vkFreeMemory(g_vk.device, mem, NULL);
        break;
      case W_FDS_CLOSE:
        while (nfds > 0) close(fds[--nfds]);
        break;
      case W_VK_IMPORT:
        m.result = probe_vk_import(&g_vk, fd, m.value, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                                   &imported);
        fd = -1;
        break;
      case W_VK_FREE_IMPORT:
        g_vk.vkFreeMemory(g_vk.device, imported, NULL);
        break;
      case W_CU_MAP: {
        mapped_size = m.value;
        CUCHECK(cuda_create_exportable(&handle, m.value));
        CUCHECK(cu.cuMemAddressReserve_p(&va, m.value, 0, 0, 0));
        CUCHECK(cu.cuMemMap_p(va, m.value, 0, handle, 0));
        CUmemAccessDesc a;
        memset(&a, 0, sizeof(a));
        a.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
        a.flags = CU_MEM_ACCESS_FLAGS_PROT_READWRITE;
        CUCHECK(cu.cuMemSetAccess_p(va, m.value, &a, 1));
        CUCHECK(cu.cuMemsetD8_p(va, 0x5a, m.value));
        break;
      }
      case W_CU_EXPORT:
        m.result = cu.cuMemExportToShareableHandle_p(&fds[nfds], handle,
                                                     CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR, 0);
        if (m.result == 0) nfds++;
        break;
      case W_CU_RELEASE:
        m.result = cu.cuMemRelease_p(handle);
        if (m.result == 0) m.result = cu.cuMemsetD8_p(va, 0xa5, mapped_size); /* still usable */
        break;
      case W_CU_UNMAP:
        CUCHECK(cu.cuMemUnmap_p(va, mapped_size));
        CUCHECK(cu.cuMemAddressFree_p(va, mapped_size));
        break;
      default:
        break;
    }
    if (fd >= 0) close(fd);
    probe_send(sock, &m, out);
    if (out >= 0) close(out);
  }
}

static int cmd_s4(void) {
  static probe_worker_t a, b;
  probe_spawn(&a, "A", s4_worker);
  probe_spawn(&b, "B", s4_worker);
  probe_nvml_open(&g_nvml, NULL);
  void *lib = dlopen("libnvidia-ml.so.1", RTLD_NOW);
  g_meminfo_v2 = (pfn_meminfo_v2)probe_sym(lib, "nvmlDeviceGetMemoryInfo_v2");
  const uint64_t gib = 1024 * MIB;

  unattributed("idle", 1);
  probe_call(&a, W_UP, 0, -1, NULL);
  probe_call(&b, W_UP, 0, -1, NULL);
  unattributed("two_workers_ready_no_orphan(baseline)", 1);
  for (int i = 0; i < 5; i++) {
    sleep(1);
    unattributed("baseline_repeat", 0);
  }
  /* Vulkan */
  probe_msg_t m = probe_call(&a, W_VK_ALLOC, gib, -1, NULL);
  if (m.result) DIE("vk alloc %d", m.result);
  unattributed("vk_1GiB_alive_no_orphan", 0);
  int fd = -1;
  probe_call(&a, W_VK_EXPORT_FREE, 0, -1, &fd);
  unattributed("vk_1GiB_orphan", 0);
  probe_call(&b, W_VK_IMPORT, gib, fd, NULL);
  close(fd);
  unattributed("vk_orphan_imported_by_B", 0);
  probe_call(&a, W_FDS_CLOSE, 0, -1, NULL);
  probe_call(&b, W_VK_FREE_IMPORT, 0, -1, NULL);
  unattributed("vk_all_released", 0);
  /* CUDA: map, then release the handle -- the usual VMM idiom, not an orphan */
  probe_call(&a, W_CU_MAP, gib, -1, NULL);
  unattributed("cuda_1GiB_mapped", 0);
  m = probe_call(&a, W_CU_RELEASE, 0, -1, NULL);
  printf("RESULT S0-4 mapped memory usable after cuMemRelease: %s\n", m.result ? "NO" : "yes");
  unattributed("cuda_mapped_after_cuMemRelease", 0);
  probe_call(&a, W_CU_UNMAP, 0, -1, NULL);
  unattributed("cuda_unmapped", 0);
  /* CUDA: exported fd alive, handle released, mapping alive, then unmapped */
  probe_call(&a, W_CU_MAP, gib, -1, NULL);
  probe_call(&a, W_CU_EXPORT, 0, -1, NULL);
  probe_call(&a, W_CU_RELEASE, 0, -1, NULL);
  unattributed("cuda_released_with_fd_still_mapped", 0);
  probe_call(&a, W_CU_UNMAP, 0, -1, NULL);
  unattributed("cuda_1GiB_orphan", 0);
  probe_call(&a, W_FDS_CLOSE, 0, -1, NULL);
  unattributed("cuda_orphan_fd_closed", 0);
  probe_finish(&a);
  probe_finish(&b);
  unattributed("workers_gone", 0);
  return 0;
}

/* ---- who is charged for an import, by order of free and import -------------- */

enum { X_UP = 1, X_ALLOC_EXPORT, X_FREE_OBJECT, X_CLOSE_FD, X_IMPORT, X_IMPORT_OWN, X_RELEASE };

static void x_worker(int sock) {
  static VkDeviceMemory vk_obj, vk_imp;
  static CUmemGenericAllocationHandle cu_obj, cu_imp;
  static CUexternalMemory ext;
  static CUdeviceptr ext_ptr;
  static int fd = -1, src = -1, imported = -1;
  probe_msg_t m;
  int in;
  const uint64_t size = 512 * MIB;
  while (probe_recv(sock, &m, &in) == 0) {
    int out = -1;
    m.result = 0;
    if (m.op == X_UP) {
      vk_up();
      cuda_up();
    } else if (m.op == X_ALLOC_EXPORT) { /* value: 0 = Vulkan, 1 = CUDA */
      src = (int)m.value;
      if (src == 0) {
        m.result = vk_alloc_exportable(&vk_obj, size, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT);
        if (!m.result) m.result = vk_get_fd(vk_obj, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, &fd);
      } else {
        m.result = cuda_create_exportable(&cu_obj, size);
        if (!m.result) {
          m.result = cu.cuMemExportToShareableHandle_p(&fd, cu_obj,
                                                       CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR, 0);
        }
      }
      if (!m.result) out = dup(fd);
    } else if (m.op == X_FREE_OBJECT) {
      if (src == 0) {
        g_vk.vkFreeMemory(g_vk.device, vk_obj, NULL);
      } else {
        m.result = cu.cuMemRelease_p(cu_obj);
      }
    } else if (m.op == X_CLOSE_FD) {
      close(fd);
      fd = -1;
    } else if (m.op == X_IMPORT || m.op == X_IMPORT_OWN) {
      /* value: importing API (0 = Vulkan, 1 = CUDA) | source API << 4 */
      imported = (int)(m.value & 15);
      int from = (int)(m.value >> 4);
      int use = m.op == X_IMPORT_OWN ? dup(fd) : in;
      in = -1;
      if (imported == 0) {
        m.result = probe_vk_import(&g_vk, use, size, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                                   &vk_imp);
      } else if (from == 1) {
        m.result = cu.cuMemImportFromShareableHandle_p(&cu_imp, (void *)(uintptr_t)use,
                                                       CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR);
        close(use); /* CUDA leaves this fd with the caller */
      } else {
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC d;
        memset(&d, 0, sizeof(d));
        d.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
        d.handle.fd = use;
        d.size = size;
        m.result = cu.cuImportExternalMemory_p(&ext, &d);
        if (!m.result) {
          CUDA_EXTERNAL_MEMORY_BUFFER_DESC b;
          memset(&b, 0, sizeof(b));
          b.size = size;
          m.result = cu.cuExternalMemoryGetMappedBuffer_p(&ext_ptr, ext, &b);
          if (!m.result) m.result = cu.cuMemsetD8_p(ext_ptr, 0x7f, size); /* really usable */
        } else {
          close(use);
        }
      }
    } else if (m.op == X_RELEASE) {
      if (imported == 0) {
        g_vk.vkFreeMemory(g_vk.device, vk_imp, NULL);
      } else if (cu_imp) {
        m.result = cu.cuMemRelease_p(cu_imp);
        cu_imp = 0;
      } else {
        CUCHECK(cu.cuMemFree_p(ext_ptr));
        CUCHECK(cu.cuDestroyExternalMemory_p(ext));
      }
    }
    if (in >= 0) close(in);
    probe_send(sock, &m, out);
    if (out >= 0) close(out);
  }
}

static long long x_base_unattr;
static unsigned long long x_base_a, x_base_b;

static void x_observe(const char *scene, const char *step, const probe_worker_t *a,
                      const probe_worker_t *b, int set_base) {
  usleep(300000);
  static probe_snapshot_t s;
  probe_snapshot(&g_nvml, &s);
  unsigned int n;
  long long u = (long long)s.dev_used - (long long)all_processes(&s, &n);
  unsigned long long ua = probe_used(s.graphics, s.ngraphics, (unsigned)a->pid, NULL);
  unsigned long long ub = b ? probe_used(s.graphics, s.ngraphics, (unsigned)b->pid, NULL) : 0;
  if (!ua) ua = probe_used(s.compute, s.ncompute, (unsigned)a->pid, NULL);
  if (b && !ub) ub = probe_used(s.compute, s.ncompute, (unsigned)b->pid, NULL);
  if (set_base) {
    x_base_unattr = u;
    x_base_a = ua;
    x_base_b = ub;
  }
  printf("RESULT S0-4X scene=%s step=%s A_delta_MiB=%lld B_delta_MiB=%lld unattributed_delta_MiB=%lld\n",
         scene, step, ((long long)ua - (long long)x_base_a) / (long long)MIB,
         b ? ((long long)ub - (long long)x_base_b) / (long long)MIB : 0,
         (u - x_base_unattr) / (long long)MIB);
}

/* src/dst: 0 = Vulkan, 1 = CUDA. free_first: A drops its object before B
 * imports; otherwise B imports while A still holds it (the V0 order). */
static void x_cross(int src, int dst, int free_first) {
  char scene[64];
  snprintf(scene, sizeof(scene), "%s->%s,%s", src ? "cuda" : "vk", dst ? "cuda" : "vk",
           free_first ? "free_then_import" : "import_then_free");
  static probe_worker_t a, b;
  g_observer_nsocks = 0;
  probe_spawn(&a, "A", x_worker);
  probe_spawn(&b, "B", x_worker);
  probe_call(&a, X_UP, 0, -1, NULL);
  probe_call(&b, X_UP, 0, -1, NULL);
  x_observe(scene, "ready", &a, &b, 1);
  int fd = -1;
  probe_msg_t m = probe_call(&a, X_ALLOC_EXPORT, (uint64_t)src, -1, &fd);
  if (m.result) DIE("export %d", m.result);
  x_observe(scene, "A_allocated_512MiB_exported", &a, &b, 0);
  if (free_first) {
    probe_call(&a, X_FREE_OBJECT, 0, -1, NULL);
    x_observe(scene, "A_freed_object(orphan)", &a, &b, 0);
    m = probe_call(&b, X_IMPORT, (uint64_t)(dst | (src << 4)), fd, NULL);
    printf("RESULT S0-4X scene=%s import_result=%d\n", scene, m.result);
    x_observe(scene, "B_imported", &a, &b, 0);
  } else {
    m = probe_call(&b, X_IMPORT, (uint64_t)(dst | (src << 4)), fd, NULL);
    printf("RESULT S0-4X scene=%s import_result=%d\n", scene, m.result);
    x_observe(scene, "B_imported", &a, &b, 0);
    probe_call(&a, X_FREE_OBJECT, 0, -1, NULL);
    x_observe(scene, "A_freed_object", &a, &b, 0);
  }
  close(fd);
  probe_call(&a, X_CLOSE_FD, 0, -1, NULL);
  x_observe(scene, "all_exported_fds_closed", &a, &b, 0);
  probe_finish(&a);
  x_observe(scene, "A_exited", &a, &b, 0);
  probe_call(&b, X_RELEASE, 0, -1, NULL);
  x_observe(scene, "B_released", &a, &b, 0);
  probe_finish(&b);
}

static void x_same(int api) {
  const char *scene = api ? "cuda_same_process,free_then_import" : "vk_same_process,free_then_import";
  static probe_worker_t a;
  g_observer_nsocks = 0;
  probe_spawn(&a, "A", x_worker);
  probe_call(&a, X_UP, 0, -1, NULL);
  x_observe(scene, "ready", &a, NULL, 1);
  int fd = -1;
  probe_msg_t m = probe_call(&a, X_ALLOC_EXPORT, (uint64_t)api, -1, &fd);
  if (m.result) DIE("export %d", m.result);
  close(fd);
  probe_call(&a, X_FREE_OBJECT, 0, -1, NULL);
  x_observe(scene, "A_freed_object(orphan)", &a, NULL, 0);
  m = probe_call(&a, X_IMPORT_OWN, (uint64_t)(api | (api << 4)), -1, NULL);
  printf("RESULT S0-4X scene=%s import_result=%d\n", scene, m.result);
  x_observe(scene, "A_imported_own", &a, NULL, 0);
  probe_call(&a, X_CLOSE_FD, 0, -1, NULL);
  x_observe(scene, "all_exported_fds_closed", &a, NULL, 0);
  probe_call(&a, X_RELEASE, 0, -1, NULL);
  x_observe(scene, "A_released", &a, NULL, 0);
  probe_finish(&a);
}

/* R-1: the exporter is gone while the importer still has a copy of the fd. */
static void x_exporter_exit(int api) {
  const char *scene = api ? "cuda->cuda,exporter_exits_importer_keeps_fd"
                          : "vk->vk,exporter_exits_importer_keeps_fd";
  static probe_worker_t a, b;
  g_observer_nsocks = 0;
  probe_spawn(&a, "A", x_worker);
  probe_spawn(&b, "B", x_worker);
  probe_call(&a, X_UP, 0, -1, NULL);
  probe_call(&b, X_UP, 0, -1, NULL);
  x_observe(scene, "ready", &a, &b, 1);
  int fd = -1;
  probe_msg_t m = probe_call(&a, X_ALLOC_EXPORT, (uint64_t)api, -1, &fd);
  if (m.result) DIE("export %d", m.result);
  probe_call(&a, X_FREE_OBJECT, 0, -1, NULL);
  m = probe_call(&b, X_IMPORT, (uint64_t)(api | (api << 4)), fd, NULL);
  printf("RESULT S0-4X scene=%s import_result=%d\n", scene, m.result);
  /* the observer's copy stands for the one the importer kept: same file */
  x_observe(scene, "B_imported_fd_copy_open", &a, &b, 0);
  probe_finish(&a);
  x_observe(scene, "A_exited_fd_copy_open", &a, &b, 0);
  close(fd);
  x_observe(scene, "fd_copy_closed", &a, &b, 0);
  probe_call(&b, X_RELEASE, 0, -1, NULL);
  x_observe(scene, "B_released", &a, &b, 0);
  probe_finish(&b);
}

/* Each scene gets fresh workers; the observer itself only ever uses NVML. */
static int cmd_s4x(const char *src_s, const char *dst_s, const char *order) {
  probe_nvml_open(&g_nvml, NULL);
  if (!strcmp(order, "exit")) {
    x_exporter_exit(!strcmp(src_s, "cuda"));
    return 0;
  }
  if (!strcmp(order, "same")) {
    x_same(!strcmp(src_s, "cuda"));
    return 0;
  }
  x_cross(!strcmp(src_s, "cuda"), !strcmp(dst_s, "cuda"), !strcmp(order, "free_first"));
  return 0;
}

/* ---- S0-6 ------------------------------------------------------------------ */

enum { I_UP = 1, I_ALLOC_GET, I_OPEN, I_FREE, I_CLOSE };
static char g_handle_path[64];

static void ipc_worker(int sock) {
  static CUdeviceptr ptr, opened;
  probe_msg_t m;
  while (probe_recv(sock, &m, NULL) == 0) {
    m.result = 0;
    CUipcMemHandle h;
    if (m.op == I_UP) {
      cuda_up();
    } else if (m.op == I_ALLOC_GET) {
      CUCHECK(cu.cuMemAlloc_p(&ptr, m.value));
      CUCHECK(cu.cuMemsetD8_p(ptr, 0x5a, m.value));
      m.result = cu.cuIpcGetMemHandle_p(&h, ptr);
      FILE *f = fopen(g_handle_path, "wb");
      if (!f || fwrite(&h, sizeof(h), 1, f) != 1) DIE("write handle");
      fclose(f);
    } else if (m.op == I_OPEN) {
      FILE *f = fopen(g_handle_path, "rb");
      if (!f || fread(&h, sizeof(h), 1, f) != 1) DIE("read handle");
      fclose(f);
      m.result = cu.cuIpcOpenMemHandle_p(&opened, h, CU_IPC_MEM_LAZY_ENABLE_PEER_ACCESS);
    } else if (m.op == I_FREE) {
      m.result = cu.cuMemFree_p(ptr);
    } else if (m.op == I_CLOSE) {
      m.result = cu.cuIpcCloseMemHandle_p(opened);
    }
    probe_send(sock, &m, -1);
  }
}

static int cmd_s6(void) {
  snprintf(g_handle_path, sizeof(g_handle_path), "/tmp/ipc_handle.%d", (int)getpid());
  static probe_worker_t a, b;
  probe_spawn(&a, "exporter", ipc_worker);
  probe_spawn(&b, "importer", ipc_worker);
  probe_nvml_open(&g_nvml, NULL);
  probe_call(&a, I_UP, 0, -1, NULL);
  probe_call(&b, I_UP, 0, -1, NULL);
  const uint64_t size = 512 * MIB;
  probe_obs_t base = probe_observe(&g_nvml, "baseline", &a, &b, NULL);

  probe_call(&a, I_ALLOC_GET, size, -1, NULL);
  probe_observe(&g_nvml, "case1_allocated_handle_taken", &a, &b, &base);
  probe_call(&a, I_FREE, 0, -1, NULL);
  probe_observe(&g_nvml, "case1_exporter_freed_never_opened", &a, &b, &base);
  probe_msg_t m = probe_call(&b, I_OPEN, 0, -1, NULL);
  printf("RESULT S0-6 open_after_exporter_free CUresult=%d\n", m.result);
  probe_observe(&g_nvml, "case1_after_open_attempt", &a, &b, &base);
  if (m.result == 0) probe_call(&b, I_CLOSE, 0, -1, NULL);

  probe_call(&a, I_ALLOC_GET, size, -1, NULL);
  m = probe_call(&b, I_OPEN, 0, -1, NULL);
  printf("RESULT S0-6 open_while_alive CUresult=%d\n", m.result);
  probe_observe(&g_nvml, "case2_opened", &a, &b, &base);
  m = probe_call(&a, I_FREE, 0, -1, NULL);
  printf("RESULT S0-6 exporter_free_while_opened CUresult=%d\n", m.result);
  probe_observe(&g_nvml, "case2_exporter_freed_importer_open", &a, &b, &base);
  m = probe_call(&b, I_CLOSE, 0, -1, NULL);
  printf("RESULT S0-6 importer_close CUresult=%d\n", m.result);
  probe_observe(&g_nvml, "case2_importer_closed", &a, &b, &base);
  probe_finish(&a);
  probe_finish(&b);
  unlink(g_handle_path);
  return 0;
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char *cmd = argc > 1 ? argv[1] : "";
  if (strcmp(cmd, "read") != 0 && strcmp(cmd, "time") != 0) probe_env_header("orphan_probe");
  printf("CMD");
  for (int i = 1; i < argc; i++) printf(" %s", argv[i]);
  putchar('\n');
  if (!strcmp(cmd, "s1")) return cmd_s1();
  if (!strcmp(cmd, "s2")) return cmd_s2();
  if (!strcmp(cmd, "s4")) return cmd_s4();
  if (!strcmp(cmd, "s6")) return cmd_s6();
  if (!strcmp(cmd, "s4x") && argc > 4) return cmd_s4x(argv[2], argv[3], argv[4]);
  if (!strcmp(cmd, "owner")) return cmd_owner(-1, argc > 2 && !strcmp(argv[2], "nondumpable"));
  if (!strcmp(cmd, "hold") && argc > 2) return cmd_owner(atoi(argv[2]), 0);
  if (!strcmp(cmd, "read") && argc > 3) return cmd_read(atoi(argv[2]), atoi(argv[3]));
  if (!strcmp(cmd, "time") && argc > 4) return cmd_time(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));
  fprintf(stderr, "usage: %s s1|s2|s4|s4x SRC DST ORDER|s6|owner [nondumpable]|hold N|read PID EPFD|time PID EPFD IT\n",
          argv[0]);
  return 64;
}
