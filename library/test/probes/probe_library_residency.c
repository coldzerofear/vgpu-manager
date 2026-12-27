/*
 * Sample CUDA library residency at each API boundary. Run in separate
 * processes with CUDA_MODULE_LOADING=EAGER and CUDA_MODULE_LOADING=LAZY.
 */
#include <cuda.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "test_utils.h"

#if CUDA_VERSION >= 12000
static const char ptx[] =
    ".version 6.0\n.target sm_30\n.address_size 64\n"
    ".visible .global .align 4 .b8 big[134217728];\n"
    ".visible .entry touch(.param .u64 output) {\n"
    "  .reg .u64 addr; .reg .u32 value;\n"
    "  ld.param.u64 addr, [output]; mov.u32 value, 73; st.global.u32 [addr], value; ret; }\n";

#define MIB ((size_t)1 << 20)
static const size_t split_room = 64 * MIB;

static int sample(const char *stage, const CUcontext ctx[2], const CUdevice dev[2], size_t room[2]) {
  CUcontext previous = NULL;
  CHECK_DRV_API(cuCtxGetCurrent(&previous));
  for (int i = 0; i < 2; i++) {
    size_t free_bytes = 0, total = 0;
    CHECK_DRV_API(cuCtxSetCurrent(ctx[i]));
    CHECK_DRV_API(cuMemGetInfo(&free_bytes, &total));
    printf("%s context=%d device=%d used=%zu free=%zu\n",
           stage, i, dev[i], total - free_bytes, free_bytes);
    if (room != NULL) room[i] = free_bytes;
  }
  CHECK_DRV_API(cuCtxSetCurrent(previous));
  return 0;
}

static CUresult load_library(CUlibrary *library, int file) {
  __typeof__(&cuLibraryLoadData) load_data = cuLibraryLoadData;
  __typeof__(&cuLibraryLoadFromFile) load_file = cuLibraryLoadFromFile;
  if (getenv("VGPU_PROBE_LIBRARY_GETPROC") != NULL) {
    void *address = NULL;
    CUresult query = cuGetProcAddress(file ? "cuLibraryLoadFromFile" : "cuLibraryLoadData",
                                      &address, 12000, 0, NULL);
    if (query != CUDA_SUCCESS) return query;
    if (address == NULL) return CUDA_ERROR_NOT_FOUND;
    if (file) load_file = (__typeof__(load_file))address;
    else load_data = (__typeof__(load_data))address;
  }
  if (!file) return load_data(library, ptx, NULL, NULL, 0, NULL, NULL, 0);
  char path[] = "/tmp/vgpu-library-residency-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) {
    perror("mkstemp");
    return CUDA_ERROR_OPERATING_SYSTEM;
  }
  ssize_t written = write(fd, ptx, sizeof(ptx) - 1);
  int closed = close(fd);
  CUresult ret = CUDA_ERROR_OPERATING_SYSTEM;
  if (written == (ssize_t)(sizeof(ptx) - 1) && closed == 0) {
    ret = load_file(library, path, NULL, NULL, 0, NULL, NULL, 0);
  } else {
    fprintf(stderr, "could not save the probe's PTX\n");
  }
  unlink(path);
  return ret;
}

static int check_load_quota(int file) {
  size_t room, total, after;
  const size_t leave = (size_t)64 << 20;
  CHECK_DRV_API(cuMemGetInfo(&room, &total));
  if (room <= leave) return 1;
  CUdeviceptr filler;
  CHECK_DRV_API(cuMemAlloc(&filler, room - leave));
  CHECK_DRV_API(cuMemGetInfo(&room, &total));
  CUcontext caller;
  CHECK_DRV_API(cuCtxGetCurrent(&caller));
  CUlibrary library = NULL;
  CUresult ret = load_library(&library, file);
  CUcontext current;
  CHECK_DRV_API(cuCtxGetCurrent(&current));
  CHECK_DRV_API(cuMemGetInfo(&after, &total));
  printf("limited load: ret=%d library=%p room=%zu after=%zu\n",
         ret, (void *)library, room, after);
  int failed = ret != CUDA_ERROR_OUT_OF_MEMORY || library != NULL || after < room || current != caller;
  if (ret == CUDA_SUCCESS) CHECK_DRV_API(cuLibraryUnload(library));
  CHECK_DRV_API(cuMemFree(filler));
  return failed;
}

static CUresult execute(CUfunction fn, CUdeviceptr output, unsigned int *value) {
  CHECK_DRV_API(cuMemsetD32(output, 0, 1));
  void *args[] = {&output};
  CHECK_DRV_API(cuLaunchKernel(fn, 1, 1, 1, 1, 1, 1, 0, NULL, args, NULL));
  CHECK_DRV_API(cuCtxSynchronize());
  return cuMemcpyDtoH(value, output, sizeof(*value));
}

/* EAGER loads from ordinal 0 with only ordinal 1 squeezed. LAZY has already
 * learned ordinal 1's cost and tries a fresh context on that same device. */
static int check_split_tight(int file, const CUcontext ctx[2], const CUdevice dev[2],
                             CUkernel kernel) {
  const int lazy = kernel != NULL;
  CUcontext target = ctx[1];
  if (lazy) CHECK_DRV_API(CUCTX_CREATE(&target, 0, dev[1]));
  CUcontext pair[2] = {ctx[0], target};
  size_t initial[2], before[2], after[2];
  if (sample("tight initial", pair, dev, initial)) return 1;
  if (initial[0] <= split_room || initial[1] <= split_room) return 1;
  CHECK_DRV_API(cuCtxSetCurrent(target));
  CUdeviceptr filler;
  CHECK_DRV_API(cuMemAlloc(&filler, initial[1] - split_room));
  CUcontext caller = lazy ? target : ctx[0];
  CHECK_DRV_API(cuCtxSetCurrent(caller));
  if (sample("tight before", pair, dev, before)) return 1;
  /* The driver can round the fill allocation up. The observed room is what
   * must survive refusal, and must be below the native growth threshold. */
  if (before[0] != initial[0] || before[1] == 0 || before[1] > split_room) return 1;

  CUlibrary library = NULL;
  CUfunction fn = NULL;
  CUresult ret = lazy ? cuKernelGetFunction(&fn, kernel) : load_library(&library, file);
  CUcontext current;
  CHECK_DRV_API(cuCtxGetCurrent(&current));
  if (sample("tight after", pair, dev, after)) return 1;
  int handle = lazy ? fn != NULL : library != NULL;
  printf("split tight %s: current=%d target=1 ret=%d handle=%d\n",
         lazy ? "get-function" : "load", lazy ? 1 : 0, ret, handle);
  int failed = ret != CUDA_ERROR_OUT_OF_MEMORY || handle || current != caller ||
               after[0] != before[0] || after[1] != before[1];
  if (library != NULL && ret == CUDA_SUCCESS) CHECK_DRV_API(cuLibraryUnload(library));
  CHECK_DRV_API(cuCtxSetCurrent(target));
  CHECK_DRV_API(cuMemFree(filler));
  if (lazy) {
    CHECK_DRV_API(cuKernelGetFunction(&fn, kernel));
    if (sample("tight retry", pair, dev, after)) return 1;
    /* If the rejected call materialized the context anyway, retry shows no growth. */
    failed |= after[0] != initial[0] || initial[1] <= after[1] + split_room;
    CUdeviceptr output;
    unsigned int value;
    CHECK_DRV_API(cuMemAlloc(&output, sizeof(value)));
    CHECK_DRV_API(execute(fn, output, &value));
    CHECK_DRV_API(cuMemFree(output));
    CHECK_DRV_API(cuCtxDestroy(target));
    printf("split tight get-function retry output=%u\n", value);
    failed |= value != 73;
  } else {
    if (sample("tight released", pair, dev, after)) return 1;
    failed |= after[0] != initial[0] || after[1] != initial[1];
  }
  return failed;
}

static int split_lazy_growth(const CUcontext ctx[2], const CUdevice dev[2], CUkernel kernel,
                             int *growth) {
  CUcontext fresh;
  CHECK_DRV_API(CUCTX_CREATE(&fresh, 0, dev[1]));
  CUcontext pair[2] = {ctx[0], fresh};
  size_t before[2], after[2];
  if (sample("fresh peer before get function", pair, dev, before)) return 1;
  CUfunction fn;
  CHECK_DRV_API(cuKernelGetFunction(&fn, kernel));
  if (sample("fresh peer after get function", pair, dev, after)) return 1;
  *growth = before[0] == after[0] && before[1] > after[1] + split_room;
  CHECK_DRV_API(cuCtxDestroy(fresh));
  return 0;
}
#endif

int main(int argc, char **argv) {
#if CUDA_VERSION < 12000
  (void)argc;
  (void)argv;
  printf("SKIP (requires CUDA 12 headers)\n");
  return VGPU_TEST_RC_SKIP;
#else
  int split = 0, split_tight = 0, file = 0, quota = 0, lazy_quota = 0;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "split") == 0 && !split) {
      split = 1;
    } else if (strcmp(argv[i], "split-tight") == 0 && !split) {
      split = split_tight = 1;
    } else if (strcmp(argv[i], "file") == 0 && !file) {
      file = 1;
    } else if (strcmp(argv[i], "quota") == 0 && !quota) {
      quota = 1;
    } else if (strcmp(argv[i], "lazy-quota") == 0 && !lazy_quota) {
      lazy_quota = 1;
    } else {
      fprintf(stderr, "usage: %s [split|split-tight|quota|lazy-quota] [file]\n", argv[0]);
      return 1;
    }
  }
  CHECK_DRV_API(cuInit(0));
  int count;
  CHECK_DRV_API(cuDeviceGetCount(&count));
  if ((quota && lazy_quota) || (split && (quota || lazy_quota))) return 1;
  if (quota || lazy_quota) {
    VGPU_REQUIRE_PRELOAD();
    const char *loading = getenv("CUDA_MODULE_LOADING");
    const char *required = lazy_quota ? "LAZY" : "EAGER";
    if (count != 1 || loading == NULL || strcmp(loading, required) != 0) {
      printf("SKIP (quota check needs one visible GPU and %s mode)\n", required);
      return VGPU_TEST_RC_SKIP;
    }
  }
  if (split && count != 2) {
    printf("SKIP (split mode requires exactly two visible GPUs)\n");
    return VGPU_TEST_RC_SKIP;
  }
  const char *loading = getenv("CUDA_MODULE_LOADING");
  int split_lazy = split && loading != NULL && strcmp(loading, "LAZY") == 0;
  if (split_tight) {
    VGPU_REQUIRE_PRELOAD();
    if (loading == NULL || (!split_lazy && strcmp(loading, "EAGER") != 0)) return 1;
  }
  CUcontext ctx[2];
  CUdevice dev[2];
  CUdeviceptr split_outputs[2];
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuDeviceGet(&dev[i], split ? i : 0));
    CHECK_DRV_API(CUCTX_CREATE(&ctx[i], 0, dev[i]));
    if (split) CHECK_DRV_API(cuMemAlloc(&split_outputs[i], sizeof(unsigned int)));
  }
  int failed = quota ? check_load_quota(file) : 0;
  if (split_tight && !split_lazy) failed |= check_split_tight(file, ctx, dev, NULL);
  if (split) CHECK_DRV_API(cuCtxSetCurrent(ctx[0]));
  size_t baseline[2], loaded[2];
  if (sample("before load", ctx, dev, baseline)) return 1;
  CUlibrary library;
  CHECK_DRV_API(load_library(&library, file));
  if (sample("after load", ctx, dev, loaded)) return 1;
  CUkernel kernel;
  CHECK_DRV_API(cuLibraryGetKernel(&kernel, library, "touch"));
  if (sample("after get kernel", ctx, dev, NULL)) return 1;
  CUfunction first = NULL;
  CUdeviceptr first_output = 0;
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuCtxSetCurrent(ctx[i]));
    CUdeviceptr output;
    if (split) output = split_outputs[i];
    else CHECK_DRV_API(cuMemAlloc(&output, sizeof(unsigned int)));
    CUfunction fn = NULL;
    if (lazy_quota && i == 1) {
      const size_t leave = (size_t)64 << 20;
      size_t room, after, total;
      CUdeviceptr filler;
      CHECK_DRV_API(cuMemGetInfo(&room, &total));
      if (room <= leave) return 1;
      CHECK_DRV_API(cuMemAlloc(&filler, room - leave));
      CHECK_DRV_API(cuMemGetInfo(&room, &total));
      CUresult ret = cuKernelGetFunction(&fn, kernel);
      CUcontext current;
      CHECK_DRV_API(cuCtxGetCurrent(&current));
      CHECK_DRV_API(cuMemGetInfo(&after, &total));
      printf("limited get function: ret=%d function=%p room=%zu after=%zu\n",
             ret, (void *)fn, room, after);
      failed |= ret != CUDA_ERROR_OUT_OF_MEMORY || fn != NULL || after < room || current != ctx[i];
      CHECK_DRV_API(cuCtxSetCurrent(ctx[0]));
      unsigned int value;
      CHECK_DRV_API(execute(first, first_output, &value));
      printf("existing function after limited request output=%u\n", value);
      failed |= value != 73;
      CHECK_DRV_API(cuMemFree(first_output));
      CHECK_DRV_API(cuCtxSetCurrent(ctx[i]));
      CHECK_DRV_API(cuMemFree(filler));
    }
    CHECK_DRV_API(cuKernelGetFunction(&fn, kernel));
    if (sample(i == 0 ? "after get function 0" : "after get function 1", ctx, dev, NULL)) return 1;
    unsigned int value;
    CHECK_DRV_API(execute(fn, output, &value));
    if (lazy_quota && i == 0) {
      first = fn;
      first_output = output;
    } else if (!split) {
      CHECK_DRV_API(cuMemFree(output));
    }
    printf("context %d kernel output=%u\n", i, value);
    failed |= value != 73;
    if (sample(i == 0 ? "after launch and sync 0" : "after launch and sync 1", ctx, dev, NULL)) return 1;
  }
  int growth = split && !split_lazy && baseline[1] > loaded[1] + split_room;
  if (split_lazy && !split_tight && split_lazy_growth(ctx, dev, kernel, &growth)) return 1;
  if (split_tight && split_lazy) failed |= check_split_tight(file, ctx, dev, kernel);
  if (split && !split_tight) printf("split %s growth over 64 MiB: target=1 observed=%d\n",
                                   split_lazy ? "get-function" : "load", growth);
  if (split_tight && !split_lazy && !growth) failed = 1;
  CHECK_DRV_API(cuLibraryUnload(library));
  size_t unloaded[2];
  if (sample("after unload", ctx, dev, unloaded)) return 1;
  if (split) {
    int restored = unloaded[0] == baseline[0] && unloaded[1] == baseline[1];
    printf("split unload: restored=%d\n", restored);
    failed |= !restored;
    for (int i = 0; i < 2; i++) {
      CHECK_DRV_API(cuCtxSetCurrent(ctx[i]));
      CHECK_DRV_API(cuMemFree(split_outputs[i]));
    }
  }
  CHECK_DRV_API(cuCtxDestroy(ctx[1]));
  CHECK_DRV_API(cuCtxDestroy(ctx[0]));
  return failed;
#endif
}
