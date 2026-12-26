/*
 * VMM memory exported as a POSIX fd and then released (docs/
 * library_orphan_export_accounting_design.md, O2).
 *
 * NVML charges such memory to no process while any copy of the fd is open,
 * so without the orphan accounting it never counts against the limit. These
 * cases hold the library to the design:
 *
 *   [A] create, export, release, keep only the fd, repeat: refused at the
 *       same round as the control that keeps its handles instead
 *   [B] closing the fds gives the room back
 *   [C] exported, mapped, then released (the common VMM pattern): counted
 *       once, not twice -- the charge is capped by what NVML leaves
 *       unattributed
 *   [D] another process of the container exports, passes the fd over
 *       SCM_RIGHTS and releases: charged while the receiver holds the fd
 *
 * Run:
 *   LD_PRELOAD=<build>/libvgpu-control.so CUDA_MEM_LIMIT=4096m ./test_orphan_export
 */
#include <cuda.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test_utils.h"

#define MIB(x) ((double)(x) / (1024.0 * 1024.0))
#define ROUNDS 12

static CUmemAllocationProp g_prop;
static size_t g_block;

static int preloaded(void) {
  const char *p = getenv("LD_PRELOAD");
  return p != NULL && strstr(p, "libvgpu-control") != NULL;
}

static size_t free_view(void) {
  size_t freeb = 0, total = 0;
  if (cuMemGetInfo(&freeb, &total) != CUDA_SUCCESS) return 0;
  return freeb;
}

/* Would one more block fit? Create and release, nothing exported. */
static int block_fits(void) {
  CUmemAllocationProp plain = g_prop;
  plain.requestedHandleTypes = CU_MEM_HANDLE_TYPE_NONE;
  CUmemGenericAllocationHandle h;
  if (cuMemCreate(&h, g_block, &plain, 0) != CUDA_SUCCESS) return 0;
  cuMemRelease(h);
  return 1;
}

static int export_fd(CUmemGenericAllocationHandle h) {
  int fd = -1;
  if (cuMemExportToShareableHandle(&fd, h, CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR, 0) != CUDA_SUCCESS) {
    return -1;
  }
  return fd;
}

/* Rounds of create + (export, release, keep the fd | keep the handle) until a
 * create is refused; the round that was refused, 0 if none was. */
static int fill(int orphan, int fds[ROUNDS], CUmemGenericAllocationHandle handles[ROUNDS], int *held) {
  *held = 0;
  for (int i = 0; i < ROUNDS; i++) {
    CUmemGenericAllocationHandle h;
    if (cuMemCreate(&h, g_block, &g_prop, 0) != CUDA_SUCCESS) return i + 1;
    if (orphan) {
      fds[i] = export_fd(h);
      if (fds[i] < 0) {
        printf("  FAIL: export round %d\n", i + 1);
        return -1;
      }
      cuMemRelease(h);
    } else {
      handles[i] = h;
    }
    (*held)++;
  }
  return 0;
}

static int orphans_count(void) {
  int failed = 0, fds[ROUNDS], held;
  CUmemGenericAllocationHandle handles[ROUNDS];
  int control = fill(0, fds, handles, &held);
  for (int i = 0; i < held; i++) cuMemRelease(handles[i]);
  int orphan = fill(1, fds, handles, &held);
  printf("  control (handles kept) refused at round %d; orphans (only fds kept) refused at round %d\n",
         control, orphan);
  if (control <= 0 || orphan != control) {
    printf("  FAIL: expected the orphans to be refused at the control's round\n");
    failed = 1;
  }
  printf("[B] closing the fds gives the room back\n");
  int before = block_fits();
  for (int i = 0; i < held; i++) close(fds[i]);
  int after = block_fits();
  printf("  a block fits: with the fds %s, after closing them %s (free view %.0f MiB)\n", before ? "yes" : "no",
         after ? "yes" : "no", MIB(free_view()));
  if (before || !after) {
    printf("  FAIL: expected no room with the fds open and room after\n");
    failed = 1;
  }
  return failed;
}

static int mapped_then_released(void) {
  int failed = 0;
  CUdeviceptr va;
  CHECK_DRV_API(cuMemAddressReserve(&va, g_block, 0, 0, 0));
  size_t before = free_view();
  CUmemGenericAllocationHandle h;
  CHECK_DRV_API(cuMemCreate(&h, g_block, &g_prop, 0));
  int fd = export_fd(h);
  CHECK_DRV_API(cuMemMap(va, g_block, 0, h, 0));
  CUmemAccessDesc access = {.location = g_prop.location, .flags = CU_MEM_ACCESS_FLAGS_PROT_READWRITE};
  CHECK_DRV_API(cuMemSetAccess(va, g_block, &access, 1));
  CHECK_DRV_API(cuMemRelease(h));
  size_t after = free_view();
  double charged = MIB(before - after), block = MIB(g_block);
  printf("  mapped, exported and released: the free view dropped by %.0f MiB for a %.0f MiB block\n", charged, block);
  if (charged > block * 1.5) {
    printf("  FAIL: counted twice\n");
    failed = 1;
  }
  if (charged < block * 0.5) {
    printf("  FAIL: not counted\n");
    failed = 1;
  }
  CHECK_DRV_API(cuMemUnmap(va, g_block));
  if (fd >= 0) close(fd);
  cuMemAddressFree(va, g_block);
  return failed;
}

static int imported_then_released(size_t gran) {
  const size_t bytes = 2 * gran;
  size_t base = free_view();
  CUmemGenericAllocationHandle original, imported;
  CUdeviceptr va;
  CHECK_DRV_API(cuMemCreate(&original, bytes, &g_prop, 0));
  int fd = export_fd(original);
  if (fd < 0) return 1;
  CHECK_DRV_API(cuMemImportFromShareableHandle(&imported, (void *)(intptr_t)fd,
                                             CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR));
  CUmemAccessDesc access = {.location = g_prop.location, .flags = CU_MEM_ACCESS_FLAGS_PROT_READWRITE};
  /* Each mapping is a complete physical allocation. Mapping only a slice
   * of one handle is not supported by all drivers. */
  CHECK_DRV_API(cuMemAddressReserve(&va, 2 * bytes, 0, 0, 0));
  CHECK_DRV_API(cuMemMap(va, bytes, 0, original, 0));
  CHECK_DRV_API(cuMemMap(va + bytes, bytes, 0, imported, 0));
  CHECK_DRV_API(cuMemSetAccess(va, 2 * bytes, &access, 1));
  CHECK_DRV_API(cuMemsetD32(va, 73, 1));
  CHECK_DRV_API(cuCtxSynchronize());
  CHECK_DRV_API(cuMemRelease(original));
  if (close(fd) != 0) return 1;
  CHECK_DRV_API(cuMemUnmap(va, bytes));
  unsigned value = 0;
  CHECK_DRV_API(cuMemcpyDtoH(&value, va + bytes, sizeof(value)));
  size_t mapped = free_view();
  CHECK_DRV_API(cuMemUnmap(va + bytes, bytes));
  size_t held = free_view();
  CUmemAllocationProp plain = g_prop;
  plain.requestedHandleTypes = CU_MEM_HANDLE_TYPE_NONE;
  size_t request = (base / gran) * gran;
  if (request == 0 || request <= held) return 1;
  CUmemGenericAllocationHandle attempt = 0;
  CUresult refused = cuMemCreate(&attempt, request, &plain, 0);
  size_t after = free_view();
  if (refused == CUDA_SUCCESS) CHECK_DRV_API(cuMemRelease(attempt));
  CHECK_DRV_API(cuMemRelease(imported));
  size_t released = free_view();
  CHECK_DRV_API(cuMemAddressFree(va, 2 * bytes));
  CUresult retry = cuMemCreate(&attempt, request, &plain, 0);
  if (retry == CUDA_SUCCESS) CHECK_DRV_API(cuMemRelease(attempt));
  printf("  import lifetime: bytes=%zu base=%zu mapped=%zu held=%zu after=%zu released=%zu "
         "value=%u tight=%d retry=%d\n", bytes, base, mapped, held, after, released, value, refused, retry);
  return base != mapped + bytes || mapped != held || held != after || released != base ||
         value != 73 || refused != CUDA_ERROR_OUT_OF_MEMORY || retry != CUDA_SUCCESS;
}

static void send_fd(int sock, int fd) {
  char byte = 'f';
  struct iovec iov = {.iov_base = &byte, .iov_len = 1};
  char control[CMSG_SPACE(sizeof(int))];
  memset(control, 0, sizeof(control));
  struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
  struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(c), &fd, sizeof(int));
  if (sendmsg(sock, &msg, 0) != 1) _exit(3);
}

static int recv_fd(int sock) {
  char byte;
  struct iovec iov = {.iov_base = &byte, .iov_len = 1};
  char control[CMSG_SPACE(sizeof(int))];
  struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
  if (recvmsg(sock, &msg, 0) != 1) return -1;
  struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
  if (c == NULL || c->cmsg_type != SCM_RIGHTS) return -1;
  int fd;
  memcpy(&fd, CMSG_DATA(c), sizeof(int));
  return fd;
}

/* The exporter, forked before anything touched CUDA: it waits for the block
 * size, brings up its own CUDA, exports one block, passes the fd over and
 * releases the block; then it waits to be told to go, so that it is alive
 * while measured. */
static void exporter(int sock) {
  size_t block = 0;
  if (read(sock, &block, sizeof(block)) != (ssize_t)sizeof(block) || block == 0) _exit(0);
  CUdevice dev;
  CUcontext ctx;
  if (cuInit(0) != CUDA_SUCCESS || cuDeviceGet(&dev, TEST_DEVICE_ID) != CUDA_SUCCESS ||
      CUCTX_CREATE(&ctx, 0, dev) != CUDA_SUCCESS) {
    _exit(2);
  }
  CUmemAllocationProp prop;
  memset(&prop, 0, sizeof(prop));
  prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;
  prop.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  prop.location.id = dev;
  prop.requestedHandleTypes = CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR;
  CUmemGenericAllocationHandle h;
  if (cuMemCreate(&h, block, &prop, 0) != CUDA_SUCCESS) _exit(4);
  int fd = export_fd(h);
  if (fd < 0) _exit(5);
  send_fd(sock, fd);
  close(fd);
  cuMemRelease(h);
  char go = 'r';
  if (write(sock, &go, 1) != 1) _exit(6);
  if (read(sock, &go, 1) != 1) _exit(7);
  cuCtxDestroy(ctx);
  _exit(0);
}

int main(void) {
  if (!preloaded()) {
    printf("SKIP (needs LD_PRELOAD=libvgpu-control.so and a memory limit)\n");
    return VGPU_TEST_RC_SKIP;
  }
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 1;
  /* [D]'s exporter: forked now, before CUDA is up in this process */
  pid_t child = fork();
  if (child < 0) return 1;
  if (child == 0) {
    close(sv[0]);
    exporter(sv[1]);
  }
  close(sv[1]);

  CUdevice dev;
  CUcontext ctx;
  CHECK_DRV_API(cuInit(0));
  CHECK_DRV_API(cuDeviceGet(&dev, TEST_DEVICE_ID));
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, dev));
  memset(&g_prop, 0, sizeof(g_prop));
  g_prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;
  g_prop.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  g_prop.location.id = dev;
  g_prop.requestedHandleTypes = CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR;
  size_t gran = 0;
  CHECK_DRV_API(cuMemGetAllocationGranularity(&gran, &g_prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM));
  /* a quarter of the room: the fourth or fifth is refused */
  g_block = (free_view() / 4) / gran * gran;
  if (g_block == 0) {
    printf("SKIP (limit too small)\n");
    close(sv[0]); /* the exporter reads EOF and leaves */
    waitpid(child, NULL, 0);
    return VGPU_TEST_RC_SKIP;
  }
  printf("each block %.0f MiB, free view %.0f MiB\n", MIB(g_block), MIB(free_view()));

  int failures = 0;
  printf("[A] orphans count like the handles they were\n");
  failures += orphans_count();
  printf("[C] exported, mapped, then released: counted once\n");
  failures += mapped_then_released();

  printf("[D] passed to another process over SCM_RIGHTS\n");
  size_t base = free_view();
  if (write(sv[0], &g_block, sizeof(g_block)) != (ssize_t)sizeof(g_block)) failures++;
  int fd = recv_fd(sv[0]);
  char ready;
  if (fd < 0 || read(sv[0], &ready, 1) != 1) {
    printf("  FAIL: the exporter did not hand over its fd\n");
    failures++;
  } else {
    size_t held = free_view();
    close(fd);
    size_t closed = free_view();
    printf("  exporter alive, fd held here: free view %.0f -> %.0f MiB; fd closed: %.0f MiB (block %.0f MiB)\n",
           MIB(base), MIB(held), MIB(closed), MIB(g_block));
    /* the exporter's own context counts in both; the block only while held */
    if (MIB(closed) - MIB(held) < MIB(g_block) * 0.5) {
      printf("  FAIL: the passed orphan was not charged while held\n");
      failures++;
    }
  }
  char go = 'g';
  if (write(sv[0], &go, 1) != 1) failures++;
  int status;
  waitpid(child, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    printf("  FAIL: exporter exited with %d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    failures++;
  }
  printf("[E] imported handle keeps one charge after the fd and mappings are gone\n");
  failures += imported_then_released(gran);
  cuCtxDestroy(ctx);
  return vgpu_test_verdict(failures, 0);
}
