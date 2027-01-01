/* This experiment accepts only NUL-terminated PTX from our own generator. */
#include <time.h>
#define PROBE_SNAPSHOT_HOOK
#include "library_image_budget.h"

static uint64_t ptx_now(void) {
  struct timespec ts;
  REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &ts));
  return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void inspect_ptx(const char *layout, size_t payload, int multi, const char *mode,
                        CUcontext ctx, CUcontext peer) {
  int predict = !strcmp(mode, "predict");
  int tight = !strcmp(mode, "tight"), fit = !strcmp(mode, "fit");
  int limited = getenv("EXPECT_LIMIT") != NULL;
  int invalid = !strcmp(mode, "bad-link") || !strcmp(mode, "bad-native") || !strcmp(mode, "bad-hook");
  REQUIRE(predict || invalid || tight || fit || !strcmp(mode, "native"));
  REQUIRE(limited == (tight || fit || !strcmp(mode, "bad-hook")));
  char code[16384], input[sizeof(code)];
  size_t n;
  if (invalid) {
    strcpy(code, ".version 7.0\n.target sm_60\n.invalid_directive\n");
    n = strlen(code) + 1;
  } else if ((!strcmp(layout, "single") || multi) && payload == 128 * MIB) {
    memcpy(code, image, sizeof(image));
    char *marker = strstr(code, "//");
    REQUIRE(marker);
    if (multi) memset(marker, ' ', 2);
    n = sizeof(image);
  } else {
    n = generate_ptx(code, sizeof(code), payload, multi);
  }
  size_t budget = 0;
  uint64_t base = used(), elapsed = 0;
  int link_result = -1;  /* No explicit link by the probe. */
  if (predict || !strcmp(mode, "bad-link")) {
    memcpy(input, code, n);
    CUmemAllocationProp prop = {0};
    prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;
    prop.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
    CHECK(cuCtxGetDevice(&prop.location.id));
    size_t grain;
    CHECK(cuMemGetAllocationGranularity(&grain, &prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM));
    CUlinkState link;
    uint64_t begin = ptx_now();
    CHECK(cuLinkCreate(0, NULL, NULL, &link));
    link_result = cuLinkAddData(link, CU_JIT_INPUT_PTX, input, n, "probe.ptx", 0, NULL, NULL);
    void *binary = NULL;
    size_t length = 0;
    if (link_result == CUDA_SUCCESS) link_result = cuLinkComplete(link, &binary, &length);
    if (link_result == CUDA_SUCCESS) budget = image_budget(binary, length, grain);
    CHECK(cuLinkDestroy(link));
    elapsed = ptx_now() - begin;
    REQUIRE(used() == base);
    REQUIRE(invalid ? link_result == CUDA_ERROR_INVALID_PTX : link_result == CUDA_SUCCESS && budget);
  }
  CUdeviceptr filler = 0;
  uint64_t initial = base;
  if (tight || fit) {
    REQUIRE(getenv("PTX_COST"));
    budget = strtoull(getenv("PTX_COST"), NULL, 10);
    size_t free_bytes = available();
    REQUIRE(budget && budget <= 256 * MIB && free_bytes > budget + 2 * MIB);
    CHECK(cuMemAlloc(&filler, free_bytes - budget - (fit ? 2 * MIB : 0)));
    base = used();
    size_t room = available();
    REQUIRE(tight ? room < budget && room + 2 * MIB >= budget :
                    room >= budget && room <= budget + 2 * MIB);
  }
  CUlibrary lib = NULL;
  CUresult load = cuLibraryLoadData(&lib, code, NULL, NULL, 0, NULL, NULL, 0);
  REQUIRE(load == CUDA_SUCCESS && lib && used() == base);
  if (tight || fit) {
    if (tight) {
      CUdeviceptr ptr = 1;
      size_t bytes = 1;
      size_t room = available();
      CUresult denied = cuLibraryGetGlobal(&ptr, &bytes, lib, "payload");
      REQUIRE(denied == CUDA_ERROR_OUT_OF_MEMORY && !ptr && !bytes);
      REQUIRE(used() == base && available() == room);
    } else {
      CUdeviceptr ptr;
      size_t bytes;
      CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "payload"));
      REQUIRE(ptr && bytes == payload && used() == base + budget);
    }
    CHECK(cuMemFree(filler));
    base = initial;
  }
  uint64_t growth = 0;
  CUresult lookup = CUDA_SUCCESS;
  for (int i = 0; i < 2; ++i) {
    CHECK(cuCtxSetCurrent(i ? peer : ctx));
    CUdeviceptr ptr = 0;
    size_t bytes = 0;
    lookup = cuLibraryGetGlobal(&ptr, &bytes, lib, "payload");
    if (invalid) {
      REQUIRE(lookup == CUDA_ERROR_INVALID_PTX && used() == base);
      break;
    }
    REQUIRE(lookup == CUDA_SUCCESS && ptr && bytes == payload);
    uint64_t now = used();
    if (!i) {
      REQUIRE(now > base);
      growth = now - base;
    }
    REQUIRE(now == base + (i + 1) * growth);
    if (multi || mixed) {
      CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, multi ? "second_payload" : "seed"));
      REQUIRE(ptr && bytes == (multi ? 64 * MIB : seed_bytes ? seed_bytes : 4096));
      REQUIRE(used() == now);
    }
  }
  CHECK(cuLibraryUnload(lib));
  CHECK(cuCtxSetCurrent(ctx));
  CHECK(cuCtxSynchronize());
  REQUIRE(used() == base);
  printf("ptx layout=%s payload=%zu mode=%s link=%d load=%d lookup=%d expected=%zu growth=%llu link_ns=%llu\n",
         layout, payload, mode, link_result, load, lookup, budget,
         (unsigned long long)growth, (unsigned long long)elapsed);
  REQUIRE(!budget || budget == growth);
}

/* Preserve the original cold probe's inputs and headroom. A refusal must
 * happen on the first materializing call, including an absent symbol. */
static void check_ptx_refusal(CUlibrary lib, const char *op, CUdeviceptr filler,
                              uint64_t base, size_t room) {
  CUdeviceptr ptr = 1;
  size_t bytes = 1;
  CUresult result;
  REQUIRE(room > 128 * MIB && room < 192 * MIB);
  if (!strcmp(op, "module")) {
    CUmodule mod = (CUmodule)1;
    result = cuLibraryGetModule(&mod, lib);
    REQUIRE(!mod);
  } else {
    int size_only = !strcmp(op, "size");
    const char *name = !strcmp(op, "missing") ? "absent" : "payload";
    result = cuLibraryGetGlobal(size_only ? NULL : &ptr, &bytes, lib, name);
    REQUIRE(!bytes && (size_only || !ptr));
  }
  REQUIRE(result == CUDA_ERROR_OUT_OF_MEMORY && used() == base && available() == room);
  CHECK(cuMemFree(filler));
  base = used();
  if (!strcmp(op, "missing"))
    REQUIRE(cuLibraryGetGlobal(&ptr, &bytes, lib, "absent") == CUDA_ERROR_NOT_FOUND);
  CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "payload"));
  REQUIRE(ptr && bytes == 128 * MIB && used() == base + 192 * MIB);
  CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "second_payload"));
  REQUIRE(ptr && bytes == 64 * MIB && used() == base + 192 * MIB);
  CHECK(cuLibraryUnload(lib));
  CHECK(cuCtxSynchronize());
  REQUIRE(used() == base);
  printf("guard op=%s refusal=%d retry=0\n", op, result);
}
