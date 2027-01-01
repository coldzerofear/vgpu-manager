/* Run each cold lookup, state observation or CUBIN measurement in its own process. */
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

/* Compare a real failed lookup with the same amount of unrelated memory.
 * Keep ample space so the admission hook does not hide the driver's behavior. */
static void function_state(CUlibrary lib, const char *op, size_t growth, uint64_t start) {
  int absent = !strcmp(op, "state-missing");
  int independent = !strcmp(op, "state-noise");
  REQUIRE(absent || independent || !strcmp(op, "state-cold"));
  CUdeviceptr ptr;
  size_t bytes;
  if (absent) REQUIRE(cuLibraryGetGlobal(&ptr, &bytes, lib, "absent") == CUDA_ERROR_NOT_FOUND);
  if (independent) CHECK(cuMemAlloc(&noise, growth));
  uint64_t before = used();
  REQUIRE(before == start + ((absent || independent) ? growth : 0));
  CUkernel kernel;
  CHECK(cuLibraryGetKernel(&kernel, lib, "touch"));
  uint64_t named = used();
  CUfunction fn;
  CHECK(cuKernelGetFunction(&fn, kernel));
  uint64_t resolved = used();
  CUfunctionLoadingState state = CU_FUNCTION_LOADING_STATE_MAX;
  CHECK(cuFuncIsLoaded(&state, fn));
  uint64_t queried = used();
  CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "payload"));
  REQUIRE(ptr && bytes == 128 * MIB);
  CHECK(cuMemsetD8(ptr, 7, bytes));
  CHECK(cuCtxSynchronize());
  CUfunctionLoadingState later = CU_FUNCTION_LOADING_STATE_MAX;
  CHECK(cuFuncIsLoaded(&later, fn));
  printf("state op=%s growth=%zu initial=%llu kernel=%llu function=%llu query=%llu state=%d later=%d\n",
         op, growth, (unsigned long long)(before - start), (unsigned long long)(named - before),
         (unsigned long long)(resolved - named), (unsigned long long)(queried - resolved), state, later);
  REQUIRE(named == before && resolved == named + (absent ? 0 : growth));
  REQUIRE(queried == resolved && used() == queried);
  REQUIRE(state == later && (state == CU_FUNCTION_LOADING_STATE_LOADED ||
                             state == CU_FUNCTION_LOADING_STATE_UNLOADED));
  CHECK(cuLibraryUnload(lib));
  CHECK(cuCtxSynchronize());
  REQUIRE(used() == start + (independent ? growth : 0));
  if (independent) CHECK(cuMemFree(noise));
  REQUIRE(used() == start);
}

static int initialized, mixed, many;
static size_t predicted;
static unsigned preflights;

size_t probe_cubin_budget(void) {
  if (predicted) ++preflights;
  return predicted;
}

/* The runner computes its estimate from the file before starting a new process. */

static void link_cubin(const char *path, size_t requested, int multi) {
  char code[16384];
  int len = snprintf(code, sizeof(code),
      ".version 7.0\n.target sm_60\n.address_size 64\n"
      ".visible .global .align 16 .b8 payload[%zu]%s;\n"
      ".visible .entry touch() { ret; }\n%s%s", requested, initialized ? " = {37}" : "",
      mixed ? ".visible .global .align 16 .b8 seed[4096] = {53};\n" : "",
      multi ? ".visible .global .align 16 .b8 second_payload[67108864];\n" : "");
  REQUIRE(len > 0 && (size_t)len < sizeof(code));
  for (int i = 1; many && i < 128; ++i) {
    size_t room = sizeof(code) - (size_t)len;
    int n = snprintf(code + len, room, ".visible .entry extra%d() { ret; }\n", i);
    REQUIRE(n > 0 && (size_t)n < room);
    len += n;
  }
  uint64_t start = used();
  CUlinkState link;
  CHECK(cuLinkCreate(0, NULL, NULL, &link));
  CHECK(cuLinkAddData(link, CU_JIT_INPUT_PTX, code, (size_t)len + 1, "probe.ptx", 0, NULL, NULL));
  void *binary;
  size_t length;
  CHECK(cuLinkComplete(link, &binary, &length));
  REQUIRE(binary && length && used() == start);
  CUmemAllocationProp prop = {0};
  prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;
  prop.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  CHECK(cuCtxGetDevice(&prop.location.id));
  size_t minimum, recommended;
  CHECK(cuMemGetAllocationGranularity(&minimum, &prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM));
  CHECK(cuMemGetAllocationGranularity(&recommended, &prop, CU_MEM_ALLOC_GRANULARITY_RECOMMENDED));
  printf("granularity min=%zu recommended=%zu\n", minimum, recommended);
  FILE *out = fopen(path, "wbx");
  REQUIRE(out && fwrite(binary, 1, length, out) == length && !fclose(out));
  CHECK(cuLinkDestroy(link));
  REQUIRE(used() == start);
}

static void inspect_cubin(const char *path, size_t requested, int multi, size_t estimate) {
  const char *side = getenv("PROBE_ADMISSION");
  int tight = side && !strcmp(side, "tight");
  int baseline = side && !strcmp(side, "baseline");
  size_t initial = available();
  CUdeviceptr filler = 0;
  if (side) {
    REQUIRE(getenv("EXPECT_LIMIT") && (tight || baseline || !strcmp(side, "fit")));
    size_t target = estimate + (tight || baseline ? 0 : 2 * MIB);
    REQUIRE(initial > target);
    CHECK(cuMemAlloc(&filler, initial - target));
    if (!baseline) predicted = estimate;
  }
  size_t room = available();
  if (tight || baseline) REQUIRE(room < estimate && room + 2 * MIB >= estimate);
  else if (side) REQUIRE(room >= estimate && room <= estimate + 2 * MIB);
  else REQUIRE(room >= estimate);
  uint64_t start = used();
  CUlibrary lib;
  CHECK(cuLibraryLoadFromFile(&lib, path, NULL, NULL, 0, NULL, NULL, 0));
  REQUIRE(used() == start);
  unsigned kernels;
  CHECK(cuLibraryGetKernelCount(&kernels, lib));
  REQUIRE(kernels == (many ? 128U : 1U) && used() == start);
  CUdeviceptr ptr = 1;
  size_t bytes = 1;
  CUresult result = cuLibraryGetGlobal(&ptr, &bytes, lib, "payload");
  if (side) {
    printf("admission side=%s estimate=%zu room=%zu result=%d\n", side, estimate, room, result);
    REQUIRE(preflights == (baseline ? 0U : 1U));
  }
  if (tight) {
    REQUIRE(result == CUDA_ERROR_OUT_OF_MEMORY && !ptr && !bytes);
    REQUIRE(used() == start && available() == room);
    CHECK(cuMemFree(filler));
    filler = 0;
    room = available();
    start = used();
    CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "payload"));
    REQUIRE(preflights == 2);
  } else REQUIRE(result == CUDA_SUCCESS);
  REQUIRE(ptr && bytes == requested);
  uint64_t first = used();
  unsigned char value;
  if (initialized) {
    CHECK(cuMemcpyDtoH(&value, ptr, 1));
    REQUIRE(value == 37);
  }
  CHECK(cuMemsetD8(ptr, 19, bytes));
  if (mixed) {
    CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "seed"));
    REQUIRE(ptr && bytes == 4096);
    CHECK(cuMemcpyDtoH(&value, ptr, 1));
    REQUIRE(value == 53);
  }
  if (multi) {
    CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "second_payload"));
    REQUIRE(ptr && bytes == 64 * MIB);
    CHECK(cuMemsetD8(ptr, 23, bytes));
  }
  CHECK(cuCtxSynchronize());
  REQUIRE(used() == first && first >= start);
  printf("cubin payload=%zu pair=%d estimate=%zu growth=%llu\n",
         requested, multi, estimate, (unsigned long long)(first - start));
  size_t left = available();
  REQUIRE(first - start == estimate);
  if (baseline) REQUIRE(!left);
  else REQUIRE(left <= room && room - left == estimate);
  CHECK(cuLibraryUnload(lib));
  CHECK(cuCtxSynchronize());
  REQUIRE(used() == start);
  if (filler) CHECK(cuMemFree(filler));
  REQUIRE(available() + 8 * MIB >= initial);
}

int main(int argc, char **argv) {
  REQUIRE(argc == 3 || (argc == 5 && !strcmp(argv[1], "link")) ||
          (argc == 6 && !strcmp(argv[1], "cubin")));
  const char *op = argv[1];
  int multi = !strcmp(argv[2], "pair");
  initialized = !strcmp(argv[2], "init");
  many = !strcmp(argv[2], "many") || !strcmp(argv[2], "mixed-many");
  mixed = !strcmp(argv[2], "mixed") || !strcmp(argv[2], "mixed-many");
  REQUIRE(multi || !strcmp(argv[2], "single") || (argc >= 5 && (initialized || mixed || many)));
  int inspect_state = !strncmp(op, "state-", 6);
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

  if (argc >= 5) {
    size_t requested = strtoull(argv[3], NULL, 10);
    REQUIRE(requested && requested <= 129 * MIB);
    if (argc == 5) link_cubin(argv[4], requested, multi);
    else inspect_cubin(argv[4], requested, multi, strtoull(argv[5], NULL, 10));
    CHECK(cuCtxDestroy(ctx));
    CHECK(cuCtxDestroy(peer));
    REQUIRE(nvmlShutdown() == NVML_SUCCESS);
    return 0;
  }
  char code[sizeof(image)];
  memcpy(code, image, sizeof(code));
  char *marker = strstr(code, "//");
  REQUIRE(marker);
  if (multi) memset(marker, ' ', 2);
  CUdeviceptr filler = 0, ptr = 0;
  size_t free_bytes = available();
  REQUIRE(free_bytes > target);
  if (limited && !inspect_state) CHECK(cuMemAlloc(&filler, free_bytes - target));
  size_t room = available();
  if (limited && !inspect_state) REQUIRE(room > target - 32 * MIB && room < target + 32 * MIB);
  uint64_t start = used();
  CUlibrary lib;
  CHECK(cuLibraryLoadData(&lib, code, NULL, NULL, 0, NULL, NULL, 0));
  REQUIRE(used() == start);
  if (inspect_state) {
    REQUIRE(room > 384 * MIB);
    function_state(lib, op, (multi ? 192 : 128) * MIB, start);
    REQUIRE(available() + 8 * MIB >= free_bytes);
    CHECK(cuCtxDestroy(ctx));
    CHECK(cuCtxDestroy(peer));
    REQUIRE(nvmlShutdown() == NVML_SUCCESS);
    return 0;
  }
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
