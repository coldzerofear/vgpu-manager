/* Each process makes exactly one cold lookup before the payload control. */
#include <cuda.h>
#include <nvml.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MIB (1ULL << 20)
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define CHECK(x) do { CUresult r = (x); if (r) { fprintf(stderr, "%s: %d\n", #x, r); exit(1); } } while (0)

static CUdeviceptr noise;
static size_t noise_bytes;

CUdeviceptr *probe_noise(size_t *bytes) {
  if (!noise_bytes || noise) return NULL;
  *bytes = noise_bytes;
  return &noise;
}

static nvmlDevice_t gpu;
static uint64_t used(void) {
  nvmlProcessInfo_t procs[64];
  unsigned count = 64;
  REQUIRE(nvmlDeviceGetComputeRunningProcesses_v3(gpu, &count, procs) == NVML_SUCCESS);
  for (unsigned i = 0; i < count; ++i) {
    if (procs[i].pid == (unsigned)getpid()) {
      REQUIRE(procs[i].usedGpuMemory != (uint64_t)NVML_VALUE_NOT_AVAILABLE);
      return procs[i].usedGpuMemory;
    }
  }
  REQUIRE(0);
  return 0;
}

static size_t available(void) {
  size_t free_bytes, total;
  CHECK(cuMemGetInfo(&free_bytes, &total));
  if (getenv("EXPECT_LIMIT")) REQUIRE(total == (1024ULL << 20));
  return free_bytes;
}

static const char image[] =
    ".version 7.0\n.target sm_60\n.address_size 64\n"
    ".visible .global .align 16 .b8 payload[134217728];\n"
    ".visible .entry touch() { .reg .b64 %rd; .reg .b32 %r; "
    "mov.u64 %rd, payload; mov.u32 %r, 42; st.global.u32 [%rd], %r; ret; }\n"
    "//.visible .global .align 16 .b8 second_payload[67108864];\n";

int main(int argc, char **argv) {
  REQUIRE(argc == 3);
  const char *op = argv[1];
  int multi = !strcmp(argv[2], "pair");
  REQUIRE(multi || !strcmp(argv[2], "single"));
  int unrelated = !strcmp(op, "unrelated");
  int roomy = unrelated || !strcmp(op, "missing-room");
  int missing = roomy || !strcmp(op, "missing");
  size_t target = (roomy ? 224 : 160) * MIB;
  int limited = getenv("EXPECT_LIMIT") != NULL;
  CUdevice dev;
  CUcontext ctx, peer;
  CUmoduleLoadingMode mode;
  CHECK(cuInit(0));
  CHECK(cuDeviceGet(&dev, 0));
  CHECK(cuCtxCreate_v2(&peer, 0, dev));
  CHECK(cuCtxCreate_v2(&ctx, 0, dev));
  CHECK(cuModuleGetLoadingMode(&mode));
  REQUIRE(mode == CU_MODULE_LAZY_LOADING);
  char bus[32];
  CHECK(cuDeviceGetPCIBusId(bus, sizeof(bus), dev));
  REQUIRE(nvmlInit_v2() == NVML_SUCCESS);
  REQUIRE(nvmlDeviceGetHandleByPciBusId_v2(bus, &gpu) == NVML_SUCCESS);

  char code[sizeof(image)];
  memcpy(code, image, sizeof(code));
  char *marker = strstr(code, "//");
  REQUIRE(marker);
  if (multi) memset(marker, ' ', 2);
  CUdeviceptr filler = 0, ptr = 0;
  size_t free_bytes = available();
  REQUIRE(free_bytes > target);
  if (limited) CHECK(cuMemAlloc(&filler, free_bytes - target));
  size_t room = available();
  if (limited) REQUIRE(room > target - 32 * MIB && room < target + 32 * MIB);
  uint64_t start = used();
  CUlibrary lib;
  CHECK(cuLibraryLoadData(&lib, code, NULL, NULL, 0, NULL, NULL, 0));
  REQUIRE(used() == start);
  size_t bytes = 0;
  int attr = -1;
  unsigned count = 0;
  CUkernel kernel;
  CUresult result = CUDA_SUCCESS;
  if (!strcmp(op, "metadata")) {
    CHECK(cuLibraryGetKernelCount(&count, lib));
    REQUIRE(count == 1);
    CHECK(cuLibraryEnumerateKernels(&kernel, count, lib));
    const char *name = NULL;
    CHECK(cuKernelGetName(&name, kernel));
    REQUIRE(name && !strcmp(name, "touch"));
  } else if (!strcmp(op, "constant")) {
    CHECK(cuLibraryGetKernel(&kernel, lib, "touch"));
    CHECK(cuKernelGetAttribute(&attr, CU_FUNC_ATTRIBUTE_CONST_SIZE_BYTES, kernel, dev));
  } else if (!strcmp(op, "module")) {
    CUmodule module;
    CHECK(cuLibraryGetModule(&module, lib));
    REQUIRE(module);
  } else if (missing) {
    if (unrelated) noise_bytes = (multi ? 192 : 128) * MIB;
    result = cuLibraryGetGlobal(&ptr, &bytes, lib, "absent");
    REQUIRE(result == CUDA_ERROR_NOT_FOUND);
  } else if (!strcmp(op, "size")) {
    CHECK(cuLibraryGetGlobal(NULL, &bytes, lib, "payload"));
    REQUIRE(bytes == 128 * MIB);
  } else REQUIRE(!strcmp(op, "direct"));
  uint64_t after = used();
  size_t remaining = available();
  if (limited && missing) {
    /* The other context really would need a fresh allocation. */
    CHECK(cuCtxSetCurrent(peer));
    CUdeviceptr other = 1;
    size_t length = 1;
    REQUIRE(cuLibraryGetGlobal(&other, &length, lib, "payload") == CUDA_ERROR_OUT_OF_MEMORY);
    REQUIRE(!other && !length && used() == after && available() == remaining);
    CHECK(cuCtxSetCurrent(ctx));
  }
  ptr = 1;
  bytes = 1;
  CUresult lookup = cuLibraryGetGlobal(&ptr, &bytes, lib, "payload");
  int refused = lookup == CUDA_ERROR_OUT_OF_MEMORY;
  if (unrelated) {
    printf("noise bytes=%zu room=%zu remaining=%zu lookup=%d\n", noise_bytes, room, remaining, lookup);
    REQUIRE(limited && noise && after == start + noise_bytes && room > noise_bytes);
    REQUIRE(remaining == room - noise_bytes && remaining < noise_bytes);
    if (refused) {
      REQUIRE(!ptr && !bytes && used() == after && available() == remaining);
      CHECK(cuMemFree(filler));
      CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "payload"));
    } else REQUIRE(lookup == CUDA_SUCCESS && available() == 0);
    REQUIRE(ptr && bytes == 128 * MIB);
    CHECK(cuMemsetD8(ptr, 17, bytes));
    CHECK(cuCtxSynchronize());
    uint64_t loaded = used();
    CHECK(cuLibraryUnload(lib));
    CHECK(cuCtxSynchronize());
    REQUIRE(loaded == used() + noise_bytes);
    if (!refused) CHECK(cuMemFree(filler));
    CHECK(cuMemFree(noise));
    REQUIRE(available() + 8 * MIB >= free_bytes);
    CHECK(cuCtxDestroy(ctx));
    CHECK(cuCtxDestroy(peer));
    REQUIRE(nvmlShutdown() == NVML_SUCCESS);
    return refused ? 0 : 2;
  }
  uint64_t released = 0;
  if (refused) {
    REQUIRE(limited && missing && !ptr && !bytes);
    REQUIRE(available() == remaining && used() == after);
    CHECK(cuMemFree(filler));
    uint64_t unfilled = used();
    REQUIRE(after > unfilled && after - unfilled >= free_bytes - target);
    released = after - unfilled;
    CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "payload"));
    REQUIRE(used() == unfilled);
  } else REQUIRE(lookup == CUDA_SUCCESS);
  REQUIRE(ptr && bytes == 128 * MIB);
  CHECK(cuMemsetD8(ptr, 17, bytes));
  if (multi) {
    CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "second_payload"));
    REQUIRE(ptr && bytes == 64 * MIB);
    CHECK(cuMemsetD8(ptr, 29, bytes));
  }
  CHECK(cuCtxSynchronize());
  uint64_t final = used() + released;
  size_t left = available();
  printf("cold op=%s image=%s len=%zu count=%u const=%d result=%d lookup=%d first=%llu total=%llu room=%zu remaining=%zu left=%zu\n",
         op, argv[2], sizeof(code), count, attr, result, lookup, (unsigned long long)(after - start),
         (unsigned long long)(final - start), room, remaining, left);
  REQUIRE(final - start == (multi ? 192 : 128) * MIB);
  int materializes = missing || !strcmp(op, "module") || !strcmp(op, "size");
  REQUIRE(after == (materializes ? final : start));
  if (!strcmp(op, "constant")) REQUIRE(attr == 0);
  int over = limited && final - start > room;
  if (limited) {
    size_t expected = over ? 0 : room - (final - start);
    REQUIRE(remaining == (materializes ? expected : room));
    if (!refused) REQUIRE(left == expected);
  }
  if (!limited && missing) {
    CHECK(cuCtxSetCurrent(peer));
    CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "payload"));
    REQUIRE(ptr && bytes == 128 * MIB);
    CHECK(cuMemsetD8(ptr, 23, bytes));
    CHECK(cuCtxSynchronize());
    REQUIRE(used() - final == final - start);
    CHECK(cuCtxSetCurrent(ctx));
  }
  CHECK(cuLibraryUnload(lib));
  CHECK(cuCtxSynchronize());
  REQUIRE(used() + released == start);
  if (limited && !refused) CHECK(cuMemFree(filler));
  REQUIRE(available() + 8 * MIB >= free_bytes);
  CHECK(cuCtxDestroy(ctx));
  CHECK(cuCtxDestroy(peer));
  REQUIRE(nvmlShutdown() == NVML_SUCCESS);
  return over ? 2 : refused ? 3 : 0;
}
