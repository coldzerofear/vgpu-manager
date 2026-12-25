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

static int sample(const char *stage, const CUcontext ctx[2], const CUdevice dev[2]) {
  CUcontext previous = NULL;
  CHECK_DRV_API(cuCtxGetCurrent(&previous));
  for (int i = 0; i < 2; i++) {
    size_t free_bytes = 0, total = 0;
    CHECK_DRV_API(cuCtxSetCurrent(ctx[i]));
    CHECK_DRV_API(cuMemGetInfo(&free_bytes, &total));
    printf("%s context=%d device=%d used=%zu free=%zu\n",
           stage, i, dev[i], total - free_bytes, free_bytes);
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
#endif

int main(int argc, char **argv) {
#if CUDA_VERSION < 12000
  (void)argc;
  (void)argv;
  printf("SKIP (requires CUDA 12 headers)\n");
  return VGPU_TEST_RC_SKIP;
#else
  int split = 0, file = 0, quota = 0, lazy_quota = 0;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "split") == 0 && !split) {
      split = 1;
    } else if (strcmp(argv[i], "file") == 0 && !file) {
      file = 1;
    } else if (strcmp(argv[i], "quota") == 0 && !quota) {
      quota = 1;
    } else if (strcmp(argv[i], "lazy-quota") == 0 && !lazy_quota) {
      lazy_quota = 1;
    } else {
      fprintf(stderr, "usage: %s [split] [file] [quota|lazy-quota]\n", argv[0]);
      return 1;
    }
  }
  CHECK_DRV_API(cuInit(0));
  int count;
  CHECK_DRV_API(cuDeviceGetCount(&count));
  if (lazy_quota && (split || quota)) return 1;
  if (quota || lazy_quota) {
    VGPU_REQUIRE_PRELOAD();
    const char *loading = getenv("CUDA_MODULE_LOADING");
    const char *required = lazy_quota ? "LAZY" : "EAGER";
    if (count != 1 || loading == NULL || strcmp(loading, required) != 0) {
      printf("SKIP (quota check needs one visible GPU and %s mode)\n", required);
      return VGPU_TEST_RC_SKIP;
    }
  }
  if (split && count < 2) {
    printf("SKIP (split mode requires two visible GPUs)\n");
    return VGPU_TEST_RC_SKIP;
  }
  CUcontext ctx[2];
  CUdevice dev[2];
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuDeviceGet(&dev[i], split ? i : 0));
    CHECK_DRV_API(CUCTX_CREATE(&ctx[i], 0, dev[i]));
  }
  int failed = quota ? check_load_quota(file) : 0;
  if (sample("before load", ctx, dev)) return 1;
  CUlibrary library;
  CHECK_DRV_API(load_library(&library, file));
  if (sample("after load", ctx, dev)) return 1;
  CUkernel kernel;
  CHECK_DRV_API(cuLibraryGetKernel(&kernel, library, "touch"));
  if (sample("after get kernel", ctx, dev)) return 1;
  CUfunction first = NULL;
  CUdeviceptr first_output = 0;
  for (int i = 0; i < 2; i++) {
    CHECK_DRV_API(cuCtxSetCurrent(ctx[i]));
    CUdeviceptr output;
    CHECK_DRV_API(cuMemAlloc(&output, sizeof(unsigned int)));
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
    if (sample(i == 0 ? "after get function 0" : "after get function 1", ctx, dev)) return 1;
    unsigned int value;
    CHECK_DRV_API(execute(fn, output, &value));
    if (lazy_quota && i == 0) {
      first = fn;
      first_output = output;
    } else {
      CHECK_DRV_API(cuMemFree(output));
    }
    printf("context %d kernel output=%u\n", i, value);
    failed |= value != 73;
    if (sample(i == 0 ? "after launch and sync 0" : "after launch and sync 1", ctx, dev)) return 1;
  }
  CHECK_DRV_API(cuLibraryUnload(library));
  if (sample("after unload", ctx, dev)) return 1;
  CHECK_DRV_API(cuCtxDestroy(ctx[1]));
  CHECK_DRV_API(cuCtxDestroy(ctx[0]));
  return failed;
#endif
}
