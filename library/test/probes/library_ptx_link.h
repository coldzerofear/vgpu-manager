/* Disposable LAZY probe only. All inputs are generated, terminated PTX
 * with no JIT or library options. Never inspect general driver pointers. */
#define PROBE_SNAPSHOT_HOOK
#define MIB (1ULL << 20)
#include "library_image_budget.h"

static void probe_link_budget(CUlibrary library, const char *code) {
  CUdevice device;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device) != CUDA_SUCCESS) return;
  CUmemAllocationProp prop = {0};
  prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;
  prop.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  prop.location.id = device;
  size_t grain = 0;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemGetAllocationGranularity, &grain, &prop,
                          CU_MEM_ALLOC_GRANULARITY_MINIMUM) != CUDA_SUCCESS) return;
  char input[16384];
  size_t n = strnlen(code, sizeof(input));
  if (n == sizeof(input)) return;
  memcpy(input, code, n + 1);
  CUlinkState state;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuLinkCreate_v2, 0, NULL, NULL, &state) != CUDA_SUCCESS)
    return;
  size_t length = 0, cost = 0;
  void *binary = NULL;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuLinkAddData_v2, state, CU_JIT_INPUT_PTX,
                          input, n + 1, "probe.ptx", 0, NULL, NULL) == CUDA_SUCCESS &&
      CUDA_INTERNAL_CHECK(cuda_library_entry, cuLinkComplete, state, &binary, &length) == CUDA_SUCCESS)
    cost = image_budget(binary, length, grain);
  CUresult cleanup = CUDA_INTERNAL_CHECK(cuda_library_entry, cuLinkDestroy, state);
  if (cost && cleanup == CUDA_SUCCESS) library_cost_record(library, device, cost);
}
#undef MIB
