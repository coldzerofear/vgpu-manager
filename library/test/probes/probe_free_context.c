/* Compare the owner context with the caller before freeing device memory. */
#include <cuda.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(call) do { CUresult r = (call); if (r != CUDA_SUCCESS) { \
  fprintf(stderr, "%s returned %d\n", #call, (int)r); exit(1); } } while (0)
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "failed: %s\n", #x); exit(1); } } while (0)

static size_t available(void) {
  size_t bytes, total;
  CHECK(cuMemGetInfo(&bytes, &total));
  return bytes;
}

int main(void) {
  CUdevice device, caller_device;
  CUcontext owner, peer, actual, current;
  CUdeviceptr ptr;
  int ordinal = -1;
  const size_t bytes = 128ULL << 20;
  CHECK(cuInit(0));
  CHECK(cuDeviceGet(&device, 0));
  CHECK(cuCtxCreate_v2(&owner, 0, device));
  CHECK(cuCtxCreate_v2(&peer, 0, device));
  CHECK(cuCtxSetCurrent(owner));
  size_t before = available();
  CHECK(cuMemAlloc(&ptr, bytes));
  CHECK(cuMemsetD8(ptr, 17, bytes));
  CHECK(cuCtxSynchronize());
  size_t allocated = available();
  REQUIRE(before >= allocated + bytes);
  CHECK(cuCtxSetCurrent(peer));
  CHECK(cuCtxGetDevice(&caller_device));
  CHECK(cuPointerGetAttribute(&actual, CU_POINTER_ATTRIBUTE_CONTEXT, ptr));
  CHECK(cuPointerGetAttribute(&ordinal, CU_POINTER_ATTRIBUTE_DEVICE_ORDINAL, ptr));
  REQUIRE(actual == owner && actual != peer && ordinal == device && caller_device == device);
  CUresult result = cuMemFree(ptr);
  CHECK(cuCtxGetCurrent(&current));
  REQUIRE(current == peer);
  CHECK(cuCtxSetCurrent(owner));
  if (result != CUDA_SUCCESS) {
    unsigned char value = 0;
    CHECK(cuMemcpyDtoH(&value, ptr, 1));
    REQUIRE(value == 17);
    CHECK(cuMemFree(ptr));
  }
  CHECK(cuCtxSynchronize());
  size_t after = available();
  printf("cross-context owner_device=%d caller_device=%d free=%d recovered=%zu\n",
         ordinal, caller_device, (int)result, after - allocated);
  REQUIRE(after >= allocated + bytes);
  REQUIRE(result == CUDA_SUCCESS);
  CHECK(cuCtxDestroy(peer));
  CHECK(cuCtxDestroy(owner));
  return 0;
}
