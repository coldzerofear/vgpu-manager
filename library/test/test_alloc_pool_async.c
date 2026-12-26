/*
 * Async memory-pool allocation smoke test.
 *
 * Two bug classes this guards against:
 *
 *   (1) cuMemAllocFromPoolAsync must not be a bare pass-through, or a
 *       pool-explicit allocation would never count against the vGPU memory
 *       limit. We hook it through prepare_memory_allocation() (cuda_hook.c),
 *       so it is checked and accounted like every other allocation. Case
 *       [C] locks that in.
 *
 *   (2) An allocator that tracks pointers in a private list can leak a
 *       device allocation if cuMemFreeAsync() returns an error for a
 *       pointer the list never saw, without ever performing the real free.
 *       vgpu-manager keeps no such list -- cuMemFreeAsync() always forwards
 *       to the driver first and only then reconciles its virtual-memory
 *       bookkeeping, where an unknown pointer is a silent no-op (loader.c,
 *       free_gpu_virt_memory). We are structurally immune, and cases
 *       [A]/[B] keep it that way.
 *
 * Cases [D] and [E] cover a defect of the same family that is ours alone: the
 * oversold UVA fallback hands the caller a cuMemAllocManaged pointer that the
 * driver's cuMemFreeAsync refuses. [D] pins the ordinary release path; [E] pins
 * the mid-capture one, where the release cannot be performed at all and must be
 * reported rather than corrupt the graph capture.
 *
 * Cases [A]-[C] pass with or without LD_PRELOAD, so they double as a baseline
 * check against stock CUDA; [D] and [E] assert vgpu-manager behaviour and
 * self-skip when the library is not preloaded.
 *
 * Run:
 *   ./test_alloc_pool_async
 *   LD_PRELOAD=<build>/libvgpu-control.so CUDA_MEM_LIMIT=2048m ./test_alloc_pool_async
 */
#include <cuda.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>    /* unlink */
#include <errno.h>

#include "test_utils.h"
#include "test_ledger.h"

/* The library caches its configuration here and only falls back to the
 * environment when the file is absent (loader.c, load_controller_configuration:
 * mmap the file, else build from env and write it back). Cases [D]/[E] depend
 * on that fallback running, see main(). */
#define VGPU_CONFIG_FILE "/etc/vgpu-manager/config/vgpu.config"

#define ALLOC_BYTES  (32ull * 1024 * 1024)  /* 32 MiB */
#define OVER_LIMIT   (1024ull * 1024 * 1024) /* how far past `free` case [C] asks */

/* Print a CUresult, flagging codes the driver itself does not recognise --
 * exactly what a caller sees when a hook leaks a bare -1 into a CUresult. */
static void describe(const char *label, CUresult res) {
  const char *name = NULL;
  CUresult q = cuGetErrorName(res, &name);
  if (q != CUDA_SUCCESS || name == NULL) {
    printf("  %-38s -> %d  <unrecognized error code>\n", label, (int)res);
  } else {
    printf("  %-38s -> %d  (%s)\n", label, (int)res, name);
  }
}

static CUresult create_device_pool(CUmemoryPool *pool, CUdevice dev) {
  CUmemPoolProps props;
  memset(&props, 0, sizeof(props));
  props.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
  props.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  props.location.id = (int)dev;
  return cuMemPoolCreate(pool, &props);
}

/* [A] Control: default-pool async path. */
static int default_pool_async_test(CUstream stream) {
  CUdeviceptr dptr = 0;
  CHECK_DRV_API(cuMemAllocAsync(&dptr, ALLOC_BYTES, stream));
  CUresult f = cuMemFreeAsync(dptr, stream);
  describe("cuMemFreeAsync (default pool)", f);
  CHECK_DRV_API(cuStreamSynchronize(stream));
  return f == CUDA_SUCCESS ? 0 : 1;
}

/* [B] Allocate from an explicit pool, free it async. A hook that tracks
 * allocations in a private list must either register this pointer or fall
 * through to the real free; either way the caller must see CUDA_SUCCESS
 * and the memory must actually be released. */
static int explicit_pool_async_test(CUdevice dev, CUstream stream) {
  CUmemoryPool pool;
  CHECK_DRV_API(create_device_pool(&pool, dev));

  CUdeviceptr dptr = 0;
  CHECK_DRV_API(cuMemAllocFromPoolAsync(&dptr, ALLOC_BYTES, pool, stream));
  CUresult f = cuMemFreeAsync(dptr, stream);
  describe("cuMemFreeAsync (explicit pool)", f);

  /* Best-effort teardown: a rejected free leaves the allocation live, and
   * destroying a pool with outstanding allocations is itself an error. */
  cuStreamSynchronize(stream);
  cuMemPoolDestroy(pool);
  return f == CUDA_SUCCESS ? 0 : 1;
}

/* [C] The pool path must be accounted against the vGPU memory limit.
 *
 * Ask for more than cuMemGetInfo() says is free and require a rejection. Under
 * LD_PRELOAD `free` is the limit-relative figure, so this exercises our OOM
 * check without ever committing the memory; unhooked, the driver rejects it on
 * its own. A pool allocation that bypassed the limiter (bug class (1) above)
 * would be served straight from physical memory and return CUDA_SUCCESS here. */
static int explicit_pool_limit_test(CUdevice dev, CUstream stream) {
  size_t mem_free = 0, mem_total = 0;
  CHECK_DRV_API(cuMemGetInfo(&mem_free, &mem_total));
  printf("  reported free=%zu total=%zu\n", mem_free, mem_total);

  CUmemoryPool pool;
  CHECK_DRV_API(create_device_pool(&pool, dev));

  CUdeviceptr dptr = 0;
  CUresult a = cuMemAllocFromPoolAsync(&dptr, mem_free + OVER_LIMIT, pool, stream);
  describe("cuMemAllocFromPoolAsync (over limit)", a);

  int failed = 0;
  if (a == CUDA_SUCCESS) {
    printf("  allocation beyond the reported limit was accepted\n");
    failed = 1;
    cuMemFreeAsync(dptr, stream);
  } else if (a != CUDA_ERROR_OUT_OF_MEMORY) {
    printf("  expected CUDA_ERROR_OUT_OF_MEMORY (%d)\n", (int)CUDA_ERROR_OUT_OF_MEMORY);
    failed = 1;
  }

  cuStreamSynchronize(stream);
  cuMemPoolDestroy(pool);
  return failed;
}

/* Allocate through the oversold UVA fallback and return the pointer it handed
 * out, or 0 if the fallback was not reached.
 *
 * The fallback fires when the request would push past the PHYSICAL slice while
 * still fitting the configured total (cuda_hook.c, MEMORY_PATH_UVA). main()
 * arranges that window by setting CUDA_MEM_RATIO, which halves real_memory
 * against the configured total; asking for 60% of the total therefore lands
 * inside it. Requesting via cuMemAllocAsync is what makes the record an ASYNC
 * one, which is what cuMemFreeAsync is paired with -- see the note in main().
 *
 * Whether the fallback actually fired is checked rather than assumed:
 * CU_POINTER_ATTRIBUTE_IS_MANAGED distinguishes the managed pointer it returns
 * from ordinary device memory, so a case built on the wrong kind of pointer
 * reports that instead of asserting something unrelated. */
static CUdeviceptr alloc_via_uva_fallback(CUstream stream) {
  size_t freeb = 0, total = 0;
  if (cuMemGetInfo(&freeb, &total) != CUDA_SUCCESS || total == 0) return 0;

  size_t want = total / 10 * 6;
  CUdeviceptr dptr = 0;
  CUresult r = cuMemAllocAsync(&dptr, want, stream);
  if (r != CUDA_SUCCESS) {
    describe("cuMemAllocAsync (want UVA fallback)", r);
    printf("  could not allocate %zu MiB of a %zu MiB total\n",
           want / (1024 * 1024), total / (1024 * 1024));
    return 0;
  }

  int managed = 0;
  CUresult q = cuPointerGetAttribute(&managed, CU_POINTER_ATTRIBUTE_IS_MANAGED, dptr);
  if (q != CUDA_SUCCESS || !managed) {
    printf("  allocation of %zu MiB (total %zu MiB) came back as ordinary device\n"
           "  memory, so the oversold UVA fallback was not reached.\n"
           "  The window is real_memory..total, and CUDA_MEM_RATIO=2 is what\n"
           "  halves real_memory -- check that " VGPU_CONFIG_FILE "\n"
           "  was removed before cuInit(), since a config file left by an\n"
           "  earlier test makes the library ignore the environment entirely.\n",
           want / (1024 * 1024), total / (1024 * 1024));
    cuMemFreeAsync(dptr, stream);
    cuStreamSynchronize(stream);
    return 0;
  }
  return dptr;
}

/* [D] Async-freeing a pointer that came from the oversold UVA fallback.
 *
 * Under memory oversubscription cuMemAllocAsync silently serves the request
 * with cuMemAllocManaged (cuda_hook.c, ALLOCATED_TO_UVA). The caller has no way
 * to know, so it frees with cuMemFreeAsync -- which the driver rejects for a
 * managed pointer with CUDA_ERROR_NOT_SUPPORTED, leaking both the allocation and
 * our vmem accounting (the hook only reconciles the accounting on success).
 *
 * vgpu-manager specific: unhooked, cuMemFreeAsync on a managed pointer is simply
 * invalid, so this case only asserts under LD_PRELOAD. */
static int uva_pointer_async_free_test(CUstream stream) {
  const char *preload = getenv("LD_PRELOAD");
  if (preload == NULL || strstr(preload, "libvgpu-control") == NULL) {
    printf("  SKIP (needs LD_PRELOAD=libvgpu-control.so)\n");
    return -1;
  }

  CUdeviceptr dptr = alloc_via_uva_fallback(stream);
  if (dptr == 0) return 1;
  CUresult f = cuMemFreeAsync(dptr, stream);
  describe("cuMemFreeAsync (managed/UVA pointer)", f);
  if (f != CUDA_SUCCESS) {
    printf("  the UVA fallback's pointer cannot be released by the API the\n"
           "  caller was given; allocation and vmem accounting both leak\n");
    return 1;
  }
  CHECK_DRV_API(cuStreamSynchronize(stream));
  return 0;
}

/* [E] The same free, but issued while the stream is capturing a CUDA graph.
 *
 * Releasing a UVA pointer needs the non-stream-ordered cuMemFree, which in turn
 * has to drain the stream -- and draining a capturing stream invalidates the
 * capture. So the hook must bail out before touching the stream. The pointer is
 * allocated before capture begins, which is the only way one can exist: the
 * alloc path declines to hand out UVA pointers mid-capture.
 *
 * Both assertions below are needed, and the second is the one with teeth. A hook
 * that drains the stream anyway *also* ends up returning 900, because that is
 * what the driver's own cuStreamSynchronize reports for a capturing stream -- so
 * checking the status alone cannot tell the two apart. What separates them is
 * that the driver has by then invalidated the capture, which surfaces as
 * CUDA_ERROR_STREAM_CAPTURE_INVALIDATED from cuStreamEndCapture.
 *
 * Note the allocation stays live either way: refusing the free is not releasing
 * it. This case pins the capture's survival and the accuracy of the status, not
 * the absence of a leak. */
static int uva_pointer_free_during_capture_test(CUstream stream) {
  const char *preload = getenv("LD_PRELOAD");
  if (preload == NULL || strstr(preload, "libvgpu-control") == NULL) {
    printf("  SKIP (needs LD_PRELOAD=libvgpu-control.so)\n");
    return -1;
  }

  CUdeviceptr dptr = alloc_via_uva_fallback(stream);
  if (dptr == 0) return 1;
  CHECK_DRV_API(cuStreamBeginCapture(stream, CU_STREAM_CAPTURE_MODE_GLOBAL));

  CUresult f = cuMemFreeAsync(dptr, stream);
  describe("cuMemFreeAsync (UVA, mid-capture)", f);

  /* Tear the capture down either way. If cuMemFreeAsync drained the stream, the
   * capture is already invalidated: cuStreamEndCapture then reports
   * CUDA_ERROR_STREAM_CAPTURE_INVALIDATED and yields no graph -- exactly the
   * outcome the early bail-out exists to avoid. */
  CUgraph graph = NULL;
  CUresult e = cuStreamEndCapture(stream, &graph);
  describe("cuStreamEndCapture", e);
  if (graph != NULL) cuGraphDestroy(graph);

  int failed = 0;
  if (f != CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED) {
    printf("  expected CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED (%d)\n",
           (int)CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED);
    failed = 1;
  }
  if (e != CUDA_SUCCESS) {
    printf("  the capture did not survive the rejected free\n");
    failed = 1;
  }

  cuStreamSynchronize(stream);
  cuMemFree(dptr); /* refused above, so it is still live */
  return failed;
}

static int check_managed_owner(CUdeviceptr dptr, CUcontext expected) {
  CUcontext owner = NULL;
  CUresult result = cuPointerGetAttribute(&owner, CU_POINTER_ATTRIBUTE_CONTEXT, dptr);
  printf("  managed owner matches allocating context: %s (status %d)\n",
         result == CUDA_SUCCESS && owner == expected ? "yes" : "no", (int)result);
  return result == CUDA_SUCCESS && owner == expected ? 0 : 1;
}

static int check_managed_released(CUdeviceptr dptr) {
  int managed = 0;
  CUresult result = cuPointerGetAttribute(&managed, CU_POINTER_ATTRIBUTE_IS_MANAGED, dptr);
  printf("  old pointer query after teardown: %d (managed=%d)\n", (int)result, managed);
  return result == CUDA_ERROR_INVALID_VALUE ? 0 : 1;
}

static int check_ledger(const char *label, long long expected) {
  long long used = ledger_used_self();
  printf("  %s: ledger=%lld expected=%lld\n", label, used, expected);
  return used == expected ? 0 : 1;
}

enum managed_teardown {
  DESTROY_CONTEXT,
  RESET_PRIMARY,
  RELEASE_PRIMARY,
};

static int managed_teardown_test(CUdevice device, CUcontext keeper, enum managed_teardown teardown) {
  CUcontext owner;
  CUdeviceptr ptr;
  long long before = ledger_used_self();
  if (teardown == DESTROY_CONTEXT) {
    CHECK_DRV_API(CUCTX_CREATE(&owner, 0, device));
  } else {
    CHECK_DRV_API(cuDevicePrimaryCtxRetain(&owner, device));
    CHECK_DRV_API(cuCtxSetCurrent(owner));
  }
  CHECK_DRV_API(cuMemAllocManaged(&ptr, ALLOC_BYTES, CU_MEM_ATTACH_GLOBAL));
  int failed = check_managed_owner(ptr, owner);
  failed |= check_ledger("after managed allocation", before + ALLOC_BYTES);
  CHECK_DRV_API(cuCtxSetCurrent(keeper));
  switch (teardown) {
    case DESTROY_CONTEXT:
      CHECK_DRV_API(cuCtxDestroy(owner));
      break;
    case RESET_PRIMARY:
      CHECK_DRV_API(cuDevicePrimaryCtxReset(device));
      break;
    case RELEASE_PRIMARY: {
      CUcontext retained;
      CHECK_DRV_API(cuDevicePrimaryCtxRetain(&retained, device));
      CHECK_DRV_API(cuDevicePrimaryCtxRelease(device));
      failed |= check_ledger("after non-final primary release", before + ALLOC_BYTES);
      CHECK_DRV_API(cuDevicePrimaryCtxRelease(device));
      break;
    }
  }
  failed |= check_managed_released(ptr);
  failed |= check_ledger("after teardown without explicit free", before);
  if (teardown == RESET_PRIMARY) {
    CHECK_DRV_API(cuDevicePrimaryCtxRelease(device));
  }
  return failed;
}

static int managed_host_policy_test(void) {
  long long before = ledger_used_self();
  CUdeviceptr ptr;
  CHECK_DRV_API(cuMemAllocManaged(&ptr, ALLOC_BYTES, CU_MEM_ATTACH_HOST));
  int failed = check_ledger("after ATTACH_HOST allocation", before);
  CHECK_DRV_API(cuMemFree(ptr));
  return failed | check_ledger("after ATTACH_HOST free", before);
}

static int managed_detach_test(CUdevice device, CUcontext keeper) {
  CUresult (*attach)(CUcontext *, unsigned int) = dlsym(RTLD_DEFAULT, "cuCtxAttach");
  CUresult (*detach)(CUcontext) = dlsym(RTLD_DEFAULT, "cuCtxDetach");
  CUresult (*get_id)(CUcontext, unsigned long long *) = dlsym(RTLD_DEFAULT, "cuCtxGetId");
  if (attach == NULL || detach == NULL || get_id == NULL) {
    printf("  SKIP (needs the legacy attach/detach and context ID APIs)\n");
    return -1;
  }

  long long before = ledger_used_self();
  CUcontext owner, retained;
  CUdeviceptr ptr;
  unsigned long long id;
  CHECK_DRV_API(CUCTX_CREATE(&owner, 0, device));
  if (get_id(owner, &id) != CUDA_SUCCESS) {
    CHECK_DRV_API(cuCtxDestroy(owner));
    CHECK_DRV_API(cuCtxSetCurrent(keeper));
    printf("  SKIP (the driver does not report context IDs)\n");
    return -1;
  }
  CHECK_DRV_API(attach(&retained, 0));
  CHECK_DRV_API(cuMemAllocManaged(&ptr, ALLOC_BYTES, CU_MEM_ATTACH_GLOBAL));
  int failed = check_ledger("after managed allocation", before + ALLOC_BYTES);
  CHECK_DRV_API(detach(retained));
  failed |= check_managed_owner(ptr, owner);
  failed |= check_ledger("after non-final detach", before + ALLOC_BYTES);
  CHECK_DRV_API(detach(owner));
  CHECK_DRV_API(cuCtxSetCurrent(keeper));
  failed |= check_managed_released(ptr);
  return failed | check_ledger("after final detach", before);
}

/* Discover the shared slot using a small GLOBAL allocation on the stream's
 * device, so the test also works when configured slots and CUDA ordinals
 * differ. Keep the stream alive while destroying the allocation's context. */
static int managed_cross_device_test(CUdevice current_device, CUcontext keeper) {
  long long before[LEDGER_MAX_DEVICES];
  for (int i = 0; i < LEDGER_MAX_DEVICES; i++) before[i] = ledger_used_self_on_device(i);

  CUdevice stream_device;
  CUcontext stream_ctx, owner;
  CUstream stream;
  CUdeviceptr calibration;
  CHECK_DRV_API(cuDeviceGet(&stream_device, current_device == 0 ? 1 : 0));
  CHECK_DRV_API(CUCTX_CREATE(&stream_ctx, 0, stream_device));
  CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
  CHECK_DRV_API(cuMemAllocManaged(&calibration, ALLOC_BYTES, CU_MEM_ATTACH_GLOBAL));
  int slot = -1;
  for (int i = 0; i < LEDGER_MAX_DEVICES; i++) {
    if (ledger_used_self_on_device(i) == before[i] + ALLOC_BYTES) {
      if (slot >= 0) return 1;
      slot = i;
    }
  }
  CHECK_DRV_API(cuMemFree(calibration));
  if (slot < 0) {
    printf("  could not identify the stream device's ledger slot\n");
    return 1;
  }
  CHECK_DRV_API(CUCTX_CREATE(&owner, 0, current_device));
  size_t free_bytes, total;
  CHECK_DRV_API(cuMemGetInfo(&free_bytes, &total));
  CUdeviceptr ptr = alloc_via_uva_fallback(stream);
  if (ptr == 0) return 1;
  int failed = check_managed_owner(ptr, owner);
  for (int i = 0; i < LEDGER_MAX_DEVICES; i++) {
    long long expected = before[i] + (i == slot ? total / 10 * 6 : 0);
    long long used = ledger_used_self_on_device(i);
    if (i == slot || used != expected) {
      printf("  cross-device allocation: slot=%d ledger=%lld expected=%lld\n", i, used, expected);
    }
    failed |= used != expected;
  }
  CHECK_DRV_API(cuMemFreeAsync(ptr, stream));
  CHECK_DRV_API(cuStreamSynchronize(stream));
  for (int i = 0; i < LEDGER_MAX_DEVICES; i++) {
    failed |= ledger_used_self_on_device(i) != before[i];
  }
  printf("  after cross-device async free: slot=%d ledger=%lld expected=%lld\n",
         slot, ledger_used_self_on_device(slot), before[slot]);

  ptr = alloc_via_uva_fallback(stream);
  if (ptr == 0) return 1;
  failed |= check_managed_owner(ptr, owner);
  failed |= ledger_used_self_on_device(slot) != before[slot] + (long long)(total / 10 * 6);
  CHECK_DRV_API(cuStreamSynchronize(stream));
  CHECK_DRV_API(cuCtxSetCurrent(keeper));
  CHECK_DRV_API(cuCtxDestroy(owner));
  failed |= check_managed_released(ptr);
  for (int i = 0; i < LEDGER_MAX_DEVICES; i++) {
    long long used = ledger_used_self_on_device(i);
    if (i == slot || used != before[i]) {
      printf("  after allocation context destroy: slot=%d ledger=%lld expected=%lld\n", i, used, before[i]);
    }
    failed |= used != before[i];
  }
  CHECK_DRV_API(cuCtxSetCurrent(stream_ctx));
  CHECK_DRV_API(cuStreamSynchronize(stream));
  CHECK_DRV_API(cuStreamDestroy(stream));
  CHECK_DRV_API(cuCtxDestroy(stream_ctx));
  CHECK_DRV_API(cuCtxSetCurrent(keeper));
  if (!failed) puts("dual async ledger: PASS");
  return failed;
}

/* Leave no ratio behind: the next test binary must build its configuration from
 * the runner's environment, not from ours. A failure here is worth reporting --
 * it means [D]/[E] are about to run against somebody else's configuration. */
static void drop_cached_config(void) {
  if (unlink(VGPU_CONFIG_FILE) != 0 && errno != ENOENT) {
    printf("  [warn] could not remove %s: %s\n", VGPU_CONFIG_FILE, strerror(errno));
  }
}

int main(int argc, char **argv) {
  int dual_only = argc == 2 && strcmp(argv[1], "--dual") == 0;
  if (argc != 1 && !dual_only) {
    fprintf(stderr, "Usage: %s [--dual]\n", argv[0]);
    return 1;
  }
  if (dual_only) VGPU_REQUIRE_PRELOAD();
  /* Open the oversold window that [D] and [E] need, before the first CUDA call.
   *
   * A ratio above 1 makes real_memory = total / ratio and turns oversubscription
   * on (loader.c), so requests between real_memory and the configured total are
   * served by the UVA fallback instead of being refused.
   *
   * Both steps below are required. Setting the variable alone does nothing:
   * tests run in sequence, and by the time this binary starts an earlier one has
   * already written the config file from the runner's environment, after which
   * the environment is never consulted again. Removing the file first is what
   * sends this process down the env path; the library reads it lazily on the
   * first hooked call and installs no constructors (enforced by
   * hack/check_no_constructors.sh), so doing this before cuInit() is in time.
   * The file is removed again on exit so the ratio does not leak into the tests
   * that run after this one.
   *
   * [A]-[C] are unaffected: they allocate far below real_memory, and the
   * explicit-pool path passes allow_uva=0 so it still refuses rather than
   * diverting to UVA.
   *
   * WHY the fallback has to be reached for real: the pointer's record type is
   * what routes cuMemFreeAsync (MEMORY_TYPE_UVA_ASYNC -> the drain-and-cuMemFree
   * path). cuMemAllocManaged, which these cases used to stand in with, records a
   * SYNC pointer instead -- the type paired with cuMemFree -- so it stopped
   * exercising the async release path once those types were introduced. That
   * pairing mirrors CUDA's own rule that cuMemFreeAsync only accepts memory from
   * cuMemAllocAsync, so the stand-in was the stale part, not the library. */
  drop_cached_config();
  setenv("CUDA_MEM_RATIO", "2", 1);
  atexit(drop_cached_config);

  CHECK_DRV_API(cuInit(0));
  if (dual_only) {
    int count;
    CHECK_DRV_API(cuDeviceGetCount(&count));
    if (count != 2) {
      puts("SKIP (requires exactly two visible GPUs)");
      return VGPU_TEST_RC_SKIP;
    }
  }
  CUdevice device;
  CHECK_DRV_API(cuDeviceGet(&device, TEST_DEVICE_ID));
  CUcontext ctx;
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, device));
  if (dual_only) {
    ledger_open();
    if (g_ledger_broken) return 1;
    if (g_ledger == NULL) {
      puts("SKIP (needs VMEMORY_NODE_ENABLED=1)");
      return VGPU_TEST_RC_SKIP;
    }
    int failed = managed_cross_device_test(device, ctx);
    CHECK_DRV_API(cuCtxDestroy(ctx));
    return vgpu_test_verdict(failed, 0);
  }
  CUstream stream;
  CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));

  int failures = 0, skipped = 0;
  /* Cases return 0 (passed), 1 (failed) or -1 (did not run); skips are counted
   * apart from passes so the verdict cannot overstate what was checked. */
  int rc;
  #define RUN_CASE(title, call)                                               \
    do {                                                                      \
      printf(title "\n");                                                     \
      rc = (call);                                                            \
      if (rc < 0) skipped++; else failures += rc;                             \
    } while (0)

  RUN_CASE("[A] cuMemAllocAsync + cuMemFreeAsync (default pool)",
           default_pool_async_test(stream));
  RUN_CASE("[B] cuMemAllocFromPoolAsync + cuMemFreeAsync (explicit pool)",
           explicit_pool_async_test(device, stream));
  RUN_CASE("[C] cuMemAllocFromPoolAsync honours the memory limit",
           explicit_pool_limit_test(device, stream));
  RUN_CASE("[D] cuMemFreeAsync accepts an oversold UVA pointer",
           uva_pointer_async_free_test(stream));
  RUN_CASE("[E] cuMemFreeAsync refuses a UVA pointer mid-capture",
           uva_pointer_free_during_capture_test(stream));
  if (vgpu_preloaded()) {
    ledger_open();
    if (g_ledger_broken) {
      failures++;
    } else if (g_ledger == NULL) {
      printf("  SKIP Managed teardown tests (needs VMEMORY_NODE_ENABLED=1)\n");
      skipped++;
    } else {
      int count;
      CHECK_DRV_API(cuDeviceGetCount(&count));
      if (count >= 2) {
        RUN_CASE("[F] Cross-device async fallback is released from the original ledger slot",
                 managed_cross_device_test(device, ctx));
      } else {
        printf("[F] Not run (cross-device test needs two visible devices)\n");
      }
      RUN_CASE("[G] Managed charge is released by cuCtxDestroy",
               managed_teardown_test(device, ctx, DESTROY_CONTEXT));
      RUN_CASE("[H] Managed charge is released by primary reset",
               managed_teardown_test(device, ctx, RESET_PRIMARY));
      RUN_CASE("[I] Managed charge is retained until the final primary release",
               managed_teardown_test(device, ctx, RELEASE_PRIMARY));
      RUN_CASE("[J] ATTACH_HOST allocation has no virtual-memory charge",
               managed_host_policy_test());
      printf("[K] Managed charge is retained until the final legacy detach\n");
      rc = managed_detach_test(device, ctx);
      if (rc > 0) failures += rc;
    }
  }
  #undef RUN_CASE

  int verdict = vgpu_test_verdict(failures, skipped);

  cuStreamDestroy(stream);
  CHECK_DRV_API(cuCtxDestroy(ctx));
  return verdict;
}
