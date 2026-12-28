/*
 * Shared helpers for vgpu-manager library smoke tests.
 *
 * These tests are intended to run with LD_PRELOAD=libvgpu-control.so so the
 * allocation, kernel launch, and context creation paths exercise our hook
 * layer. Tests link directly against the real CUDA toolkit; vgpu-control is
 * injected at runtime.
 */
#ifndef VGPU_TEST_UTILS_H
#define VGPU_TEST_UTILS_H

/* Prevent <nvml.h> from rewriting unversioned symbols to _v2 in-source; we
 * want our tests to call the unversioned names so vgpu-manager's wrappers
 * get a chance to forward them. */
#ifndef NVML_NO_UNVERSIONED_FUNC_DEFS
#define NVML_NO_UNVERSIONED_FUNC_DEFS
#endif

#include <nvml.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef TEST_DEVICE_ID
#define TEST_DEVICE_ID 0
#endif

/* Exit status meaning "this test did not actually run" (the autotools
 * convention, recognised by run_all_tests.sh).
 *
 * A case that cannot meet its preconditions must not return 0. Reporting
 * success for assertions that never executed makes a skipped test
 * indistinguishable from a passing one in the summary, which is exactly how a
 * regression survives a green run. Tests count their skips and exit with this
 * instead; run_all_tests.sh treats any skip as a failure when VGPU_TEST_STRICT
 * is set, on the grounds that the runner configured everything the tests were
 * promised.
 *
 * NOTE: run_tests_with_env.sh currently has that export COMMENTED OUT, so the
 * suite does NOT run strict by default -- this comment used to claim otherwise.
 * Which means a skip is only as visible as whoever reads the summary, and a
 * test must not lean on strict mode to surface a genuine defect. Report a
 * defect as a FAILURE at the point it is detected; reserve skip for a
 * precondition that is legitimately absent. */
#define VGPU_TEST_RC_SKIP 77

/* Final verdict for a test with `failures` failed and `skipped` skipped cases.
 * Failure wins over skip: a run that both failed and skipped is a failure. */
static inline int vgpu_test_verdict(int failures, int skipped) {
  printf("\nResult: %s", failures ? "FAIL" : (skipped ? "SKIP" : "PASS"));
  if (skipped) printf("  (%d case(s) skipped -- assertions did NOT run)", skipped);
  printf("\n");
  if (failures) return 1;
  return skipped ? VGPU_TEST_RC_SKIP : 0;
}

/* Is libvgpu-control.so actually injected? Every smoke test here exists to
 * exercise our hook layer; run without the LD_PRELOAD the runner supplies, it
 * measures raw CUDA and asserts nothing about vgpu-manager. Reporting PASS in
 * that state is the misleading-green the skip convention exists to prevent, so
 * a test that finds the library missing skips instead. The runner always sets
 * LD_PRELOAD, so this only fires on a standalone invocation. */
static inline int vgpu_preloaded(void) {
  const char *p = getenv("LD_PRELOAD");
  return p != NULL && strstr(p, "libvgpu-control") != NULL;
}

/* Top-of-main() guard: skip the whole test when the library is not injected.
 * Returns VGPU_TEST_RC_SKIP from the enclosing function, which the runner
 * counts as a skip rather than a pass or a failure. */
#define VGPU_REQUIRE_PRELOAD()                                                \
  do {                                                                        \
    if (!vgpu_preloaded()) {                                                  \
      printf("SKIP (needs LD_PRELOAD=libvgpu-control.so)\n");                 \
      return VGPU_TEST_RC_SKIP;                                               \
    }                                                                         \
  } while (0)

#define CHECK_RUNTIME_API(f)                                                  \
  do {                                                                        \
    cudaError_t _status = (f);                                                \
    if (_status != cudaSuccess) {                                             \
      fprintf(stderr, "CUDA runtime error at %s:%d: %d\n",                    \
              __FILE__, __LINE__, _status);                                   \
      return _status;                                                         \
    }                                                                         \
  } while (0)

#define CHECK_DRV_API(f)                                                      \
  do {                                                                        \
    CUresult _status = (f);                                                   \
    if (_status != CUDA_SUCCESS) {                                            \
      fprintf(stderr, "CUDA driver api error at %s:%d: %d\n",                 \
              __FILE__, __LINE__, _status);                                   \
      return _status;                                                         \
    }                                                                         \
  } while (0)

#define CHECK_NVML_API(f)                                                     \
  do {                                                                        \
    nvmlReturn_t _status = (f);                                               \
    if (_status != NVML_SUCCESS) {                                            \
      fprintf(stderr, "NVML api error at line %d: %d\n", __LINE__, _status);  \
      return _status;                                                         \
    }                                                                         \
  } while (0)

#define CHECK_ALLOC_TEST(f)                                                   \
  do {                                                                        \
    fprintf(stderr, "Testing %s\n", #f);                                      \
    int _status = (f);                                                        \
    if (_status != 0) return _status;                                         \
    fprintf(stderr, "Test %s succeed\n", #f);                                 \
  } while (0)

/*
 * CUDA 11/12 ship cuCtxCreate with a 3-arg (pctx, flags, dev) signature
 * (really an alias for cuCtxCreate_v2). CUDA 13 redefines the unversioned
 * name to cuCtxCreate_v4 with a 4-arg (pctx, CUctxCreateParams*, flags, dev)
 * signature. Centralise the branch here so every test file stays compact.
 */
#if CUDA_VERSION >= 13000
  #define CUCTX_CREATE(ctx_pp, flags, dev) cuCtxCreate((ctx_pp), NULL, (flags), (dev))
#else
  #define CUCTX_CREATE(ctx_pp, flags, dev) cuCtxCreate((ctx_pp), (flags), (dev))
#endif

/* Keep the five-argument graph probe on the original ELF symbol even when
 * CUDA headers map the unversioned API name to cuGraphAddNode_v2. */
#ifdef cuGraphAddNode
#undef cuGraphAddNode
extern CUresult CUDAAPI cuGraphAddNode(CUgraphNode *, CUgraph,
                                      const CUgraphNode *, size_t, CUgraphNodeParams *);
#endif

/* NVML singleton for memory-usage observation. Lazily initialised on first
 * call to get_current_memory_usage() so tests need not worry about ordering
 * relative to cuInit(). */
static pthread_once_t __status_initialize_nvml = PTHREAD_ONCE_INIT;
static nvmlDevice_t __current_nvml_device;
static int __nvml_init_rc;

static void __nvml_init(void) {
  nvmlReturn_t r = nvmlInit();
  if (r != NVML_SUCCESS) { __nvml_init_rc = (int)r; return; }
  r = nvmlDeviceGetHandleByIndex(TEST_DEVICE_ID, &__current_nvml_device);
  __nvml_init_rc = (int)r;
}

static nvmlDevice_t get_nvml_device(void) {
  pthread_once(&__status_initialize_nvml, __nvml_init);
  return __current_nvml_device;
}

static nvmlReturn_t get_current_memory_usage(size_t *usage) {
  nvmlDevice_t dev = get_nvml_device();
  if (__nvml_init_rc != NVML_SUCCESS) return (nvmlReturn_t)__nvml_init_rc;
  nvmlMemory_t memory;
  CHECK_NVML_API(nvmlDeviceGetMemoryInfo(dev, &memory));
  int64_t diff = memory.used > (*usage)
      ? (int64_t)(memory.used - (*usage))
      : -(int64_t)((*usage) - memory.used);
  printf("Current usage: %llu bytes, diff: %lld bytes, total: %llu bytes\n",
         (unsigned long long)memory.used, (long long)diff,
         (unsigned long long)memory.total);
  *usage = memory.used;
  return NVML_SUCCESS;
}

#endif /* VGPU_TEST_UTILS_H */
