/*
 * What the driver allocates on its own -- a larger stack, a module's globals, a new
 * context -- against the memory limit. Each case first measures what the call takes
 * with room to spare, then repeats it with less room than that: it has to be refused
 * and undone. A call that takes nothing at once on this driver is reported as such and
 * not asserted on.
 */
#include <cuda.h>
#include <nvml.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "test_utils.h"

#define MIB(x) ((double)(x) / (1 << 20))
#define MARGIN ((size_t)16 << 20)   /* NVML granularity and the driver's own small change */

static CUdevice g_dev;
static int g_failed, g_checked;

static size_t room(void) {
  size_t free_bytes = 0, total = 0;
  return cuMemGetInfo(&free_bytes, &total) == CUDA_SUCCESS ? free_bytes : 0;
}

/* Takes all but leave bytes; 0 when there is less room than that already. */
static CUdeviceptr fill_leaving(size_t leave) {
  CUdeviceptr p = 0;
  size_t now = room();
  if (now <= leave || cuMemAlloc(&p, now - leave) != CUDA_SUCCESS) return 0;
  return p;
}

static size_t apart(size_t a, size_t b) { return a > b ? a - b : b - a; }

static void expect(int ok, const char *what) {
  g_checked++;
  if (!ok) {
    g_failed++;
    printf("  FAIL: %s\n", what);
  }
}

/* Half of what the call took is left: too little. */
static CUdeviceptr squeeze(const char *name, size_t took) {
  printf("  %s takes %.1f MiB here\n", name, MIB(took));
  if (took <= 2 * MARGIN) {
    printf("  (too little at once to tell a refusal apart: not checked)\n");
    return 0;
  }
  CUdeviceptr filler = fill_leaving(took / 2);
  if (filler == 0) {
    g_failed++;
    printf("  FAIL: could not take the headroom\n");
  }
  return filler;
}

static void stack_limit(void) {
  printf("[A] raising the stack limit\n");
  const size_t big = 64 * 1024;
  size_t old = 0, now = 0;
  if (cuCtxGetLimit(&old, CU_LIMIT_STACK_SIZE) != CUDA_SUCCESS) return;
  size_t before = room();
  CUresult r = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, big);
  size_t after = room();
  if (r != CUDA_SUCCESS) {
    printf("  refused with %.0f MiB of room (%d): not checked\n", MIB(before), r);
    return;
  }
  cuCtxSetLimit(CU_LIMIT_STACK_SIZE, old);
  printf("  lowering it again gives back all but %.1f MiB\n", MIB(apart(before, room())));
  CUdeviceptr filler = squeeze("a 64 KiB stack", before > after ? before - after : 0);
  if (filler == 0) return;
  before = room();
  r = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, big);
  CUresult read_limit = cuCtxGetLimit(&now, CU_LIMIT_STACK_SIZE);
  after = room();
  printf("  with too little room: ret %d, limit %zu (was %zu), room %.1f -> %.1f MiB\n", r, now, old,
         MIB(before), MIB(after));
  expect(r == CUDA_ERROR_OUT_OF_MEMORY, "the raise was not refused");
  expect(read_limit == CUDA_SUCCESS && now == old, "the old limit was not put back");
  /* The driver can also release unrelated backing during the raise/restore. */
  expect(after >= before || before - after <= MARGIN, "the refused raise kept its memory");
  cuMemFree(filler);
}

static const char k_ptx[] =
    ".version 6.0\n.target sm_30\n.address_size 64\n"
    ".visible .global .align 4 .b8 big[134217728];\n"
    ".visible .entry touch() { ret; }\n";

static CUresult load_module_data_ex(CUmodule *mod, const void *image) {
  return cuModuleLoadDataEx(mod, image, 0, NULL, NULL);
}

static CUresult load_module_file(CUmodule *mod, const void *path) {
  return cuModuleLoad(mod, path);
}

static void module_globals(const char *name, CUresult (*load)(CUmodule *, const void *),
                           const void *input) {
  printf("[B] %s with 128 MiB of globals\n", name);
  CUmodule mod = NULL;
  size_t before = room();
  CUresult r = load(&mod, input);
  size_t after = room();
  if (r != CUDA_SUCCESS) {
    printf("  could not load the PTX with room to spare: %d\n", r);
    expect(0, "the module control load failed");
    return;
  }
  if (cuModuleUnload(mod) != CUDA_SUCCESS) {
    expect(0, "could not unload the measurement module");
    return;
  }
  CUdeviceptr filler = squeeze("the module", before > after ? before - after : 0);
  if (filler == 0) return;
  before = room();
  mod = NULL;
  r = load(&mod, input);
  printf("  with too little room: ret %d, room %.1f -> %.1f MiB\n", r, MIB(before), MIB(room()));
  expect(r == CUDA_ERROR_OUT_OF_MEMORY, "the module was not refused");
  expect(mod == NULL, "a refused module returned a handle");
  expect(apart(before, room()) <= MARGIN, "the refused module kept its memory");
  if (r == CUDA_SUCCESS) cuModuleUnload(mod);
  cuMemFree(filler);
}

static void module_entry_points(void) {
  module_globals("cuModuleLoadData", cuModuleLoadData, k_ptx);
  module_globals("cuModuleLoadDataEx", load_module_data_ex, k_ptx);

  char path[] = "/tmp/vgpu-module-limit-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) {
    expect(0, "could not create the module file");
    return;
  }
  ssize_t written = write(fd, k_ptx, sizeof(k_ptx) - 1);
  int closed = close(fd);
  if (written == (ssize_t)(sizeof(k_ptx) - 1) && closed == 0) {
    module_globals("cuModuleLoad", load_module_file, path);
  } else {
    expect(0, "could not write the module file");
  }
  unlink(path);
}

static void contexts(CUcontext home) {
  printf("[C] creating a context\n");
  CUcontext ctx = NULL, current = NULL;
  size_t before = room();
  CUresult r = CUCTX_CREATE(&ctx, 0, g_dev);
  if (r != CUDA_SUCCESS) {
    printf("  refused with %.0f MiB of room (%d): not checked\n", MIB(before), r);
    return;
  }
  size_t after = room();
  cuCtxDestroy(ctx);
  cuCtxSetCurrent(home);
  CUdeviceptr filler = squeeze("a context", before > after ? before - after : 0);
  if (filler == 0) return;
  before = room();
  ctx = NULL;
  r = CUCTX_CREATE(&ctx, 0, g_dev);
  cuCtxGetCurrent(&current);
  printf("  with too little room: ret %d, room %.1f -> %.1f MiB\n", r, MIB(before), MIB(room()));
  expect(r == CUDA_ERROR_OUT_OF_MEMORY, "the context was not refused");
  expect(ctx == NULL, "a refused context returned a handle");
  expect(current == home, "the caller's context is no longer current");
  expect(apart(before, room()) <= MARGIN, "the refused context kept its memory");
  if (r == CUDA_SUCCESS) cuCtxDestroy(ctx);
  cuCtxSetCurrent(home);
  /* An active primary context is only counted, however little room there is. */
  r = cuDevicePrimaryCtxRetain(&ctx, g_dev);
  expect(r == CUDA_SUCCESS && ctx == home, "retaining the active primary context was refused");
  if (r == CUDA_SUCCESS) cuDevicePrimaryCtxRelease(g_dev);
  cuMemFree(filler);
}

static void cold_primary_context(void) {
  printf("[D] first retain of the primary context\n");
  CUcontext caller = NULL;
  if (CUCTX_CREATE(&caller, 0, g_dev) != CUDA_SUCCESS) {
    expect(0, "could not create the context used to fill the quota");
    return;
  }
  size_t before = room();
  CUcontext primary = NULL;
  CUresult ret = cuDevicePrimaryCtxRetain(&primary, g_dev);
  if (ret != CUDA_SUCCESS) {
    expect(0, "the initial retain with room to spare failed");
    cuCtxDestroy(caller);
    return;
  }
  size_t after = room();
  expect(cuDevicePrimaryCtxRelease(g_dev) == CUDA_SUCCESS, "could not release the measurement retain");
  CUdeviceptr filler = squeeze("the first primary retain", before > after ? before - after : 0);
  if (filler != 0) {
    before = room();
    primary = NULL;
    ret = cuDevicePrimaryCtxRetain(&primary, g_dev);
    unsigned int flags = 0;
    int active = -1;
    CUresult state = cuDevicePrimaryCtxGetState(g_dev, &flags, &active);
    CUcontext current = NULL;
    CUresult get_current = cuCtxGetCurrent(&current);
    expect(ret == CUDA_ERROR_OUT_OF_MEMORY && primary == NULL, "the first retain was not refused");
    expect(state == CUDA_SUCCESS && active == 0, "the refused retain left an active primary context");
    expect(get_current == CUDA_SUCCESS && current == caller, "the refused retain changed the current context");
    after = room();
    expect(after >= before || before - after <= MARGIN, "the refused retain kept its memory");
    if (ret == CUDA_SUCCESS) cuDevicePrimaryCtxRelease(g_dev);
    expect(cuMemFree(filler) == CUDA_SUCCESS, "could not free the primary-context filler");
    ret = cuDevicePrimaryCtxRetain(&primary, g_dev);
    expect(ret == CUDA_SUCCESS && primary != NULL, "the primary context could not be retained after freeing room");
    if (ret == CUDA_SUCCESS) cuDevicePrimaryCtxRelease(g_dev);
  }
  expect(cuCtxDestroy(caller) == CUDA_SUCCESS, "could not destroy the quota-filling context");
}

int main(void) {
  VGPU_REQUIRE_PRELOAD();
  if (getenv("CUDA_MEM_LIMIT") == NULL) {
    printf("SKIP (needs CUDA_MEM_LIMIT)\n");
    return VGPU_TEST_RC_SKIP;
  }
  /* Lazily loaded modules take nothing until first used. */
  setenv("CUDA_MODULE_LOADING", "EAGER", 1);
  CUcontext home;
  CHECK_DRV_API(cuInit(0));
  CHECK_DRV_API(cuDeviceGet(&g_dev, TEST_DEVICE_ID));
  CHECK_DRV_API(cuDevicePrimaryCtxRetain(&home, g_dev));
  CHECK_DRV_API(cuCtxSetCurrent(home));
  stack_limit();
  module_entry_points();
  contexts(home);
  CHECK_DRV_API(cuCtxSetCurrent(NULL));
  CHECK_DRV_API(cuDevicePrimaryCtxRelease(g_dev));
  cold_primary_context();
  if (g_failed) {
    printf("Result: FAIL\n");
    return 1;
  }
  if (!g_checked) {
    printf("Result: SKIP (nothing took memory at once on this driver)\n");
    return VGPU_TEST_RC_SKIP;
  }
  printf("Result: PASS (%d checks)\n", g_checked);
  return 0;
}
