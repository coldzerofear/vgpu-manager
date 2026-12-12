/* SPDX-License-Identifier: Apache-2.0 */

#include <cuda.h>
#include <nvml.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const size_t bytes = 64 * 1024 * 1024;

struct allocation {
  CUcontext context;
  CUstream stream;
  CUdeviceptr pointer;
  CUfunction kernel;
  uint32_t pattern;
};

static const char write_pattern[] =
  ".version 7.0\n.target sm_52\n.address_size 64\n"
  ".visible .entry write_pattern(.param .u64 pointer, .param .u32 pattern) {\n"
  ".reg .u64 %address; .reg .u32 %value;\n"
  "ld.param.u64 %address, [pointer]; ld.param.u32 %value, [pattern];\n"
  "st.global.u32 [%address], %value; ret; }\n";

static void check(CUresult result, const char *operation) {
  if (result != CUDA_SUCCESS) {
    fprintf(stderr, "%s failed: %d\n", operation, result);
    exit(1);
  }
}

#define CHECK(call) check((call), #call)

static void uuid_of(CUdevice device, char uuid[NVML_DEVICE_UUID_BUFFER_SIZE]) {
  CUuuid raw;
  CHECK(cuDeviceGetUuid_v2(&raw, device));
  char *out = uuid;
  out += sprintf(out, "GPU-");
  for (size_t i = 0; i < sizeof(raw.bytes); i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10) *out++ = '-';
    out += sprintf(out, "%02x", (unsigned char)raw.bytes[i]);
  }
}

static void observe(int ordinal, nvmlDevice_t saved, const struct allocation *allocation) {
  CUdevice device;
  char uuid[NVML_DEVICE_UUID_BUFFER_SIZE];
  char pci[32];
  CHECK(cuDeviceGet(&device, ordinal));
  uuid_of(device, uuid);
  CHECK(cuDeviceGetPCIBusId(pci, sizeof(pci), device));

  char saved_uuid[NVML_DEVICE_UUID_BUFFER_SIZE] = "-";
  nvmlReturn_t saved_result = saved ? nvmlDeviceGetUUID(saved, saved_uuid, sizeof(saved_uuid)) : NVML_ERROR_UNINITIALIZED;
  nvmlDevice_t fresh = NULL;
  unsigned int nvml_index = 0;
  nvmlPciInfo_t nvml_pci = {0};
  nvmlMemory_t nvml_memory = {0};
  nvmlReturn_t fresh_result = saved ? nvmlDeviceGetHandleByUUID(uuid, &fresh) : NVML_ERROR_UNINITIALIZED;
  if (fresh_result == NVML_SUCCESS) fresh_result = nvmlDeviceGetIndex(fresh, &nvml_index);
  if (fresh_result == NVML_SUCCESS) fresh_result = nvmlDeviceGetPciInfo(fresh, &nvml_pci);
  if (fresh_result == NVML_SUCCESS) fresh_result = nvmlDeviceGetMemoryInfo(fresh, &nvml_memory);

  printf("view ordinal=%d cuda=%s cuda_pci=%s saved_nvml=%s saved_rc=%d fresh_rc=%d nvml_index=%u nvml_pci=%s nvml_total=%llu\n",
         ordinal, uuid, pci, saved_uuid, saved_result, fresh_result, nvml_index, nvml_pci.busId, nvml_memory.total);
  if (!allocation->context) return;

  CHECK(cuCtxSetCurrent(allocation->context));
  CHECK(cuCtxGetDevice(&device));
  uuid_of(device, uuid);
  if (allocation->kernel) {
    CUdeviceptr pointer = allocation->pointer;
    uint32_t pattern = ~allocation->pattern;
    void *args[] = {&pointer, &pattern};
    printf("kernel_begin ordinal=%d\n", ordinal);
    CHECK(cuLaunchKernel(allocation->kernel, 1, 1, 1, 32, 1, 1, 0, allocation->stream, args, NULL));
    CHECK(cuStreamSynchronize(allocation->stream));
    uint32_t kernel_result;
    CHECK(cuMemcpyDtoH(&kernel_result, pointer, sizeof(kernel_result)));
    if (kernel_result != pattern) exit(6);
    printf("kernel_ok ordinal=%d\n", ordinal);
  }
  CHECK(cuStreamSynchronize(allocation->stream));
  uint32_t actual;
  CHECK(cuMemcpyDtoH(&actual, allocation->pointer + bytes - sizeof(actual), sizeof(actual)));
  if (actual != allocation->pattern) {
    fprintf(stderr, "ordinal %d expected %08x, read %08x\n", ordinal, allocation->pattern, actual);
    exit(2);
  }
  size_t free_bytes, total_bytes;
  CHECK(cuMemGetInfo(&free_bytes, &total_bytes));
  printf("data ordinal=%d ctx_uuid=%s ptr=%llx pattern=%08x free=%zu total=%zu\n",
         ordinal, uuid, (unsigned long long)allocation->pointer, actual, free_bytes, total_bytes);
}

static int check_budget(const char *ordinal, const char *request) {
  CUdevice device;
  CUcontext context;
  CUdeviceptr pointer;
  CHECK(cuDeviceGet(&device, atoi(ordinal)));
  CHECK(cuDevicePrimaryCtxRetain(&context, device));
  CHECK(cuCtxSetCurrent(context));
  size_t free_bytes, total_bytes;
  CHECK(cuMemGetInfo(&free_bytes, &total_bytes));
  CUresult result = cuMemAlloc(&pointer, strtoull(request, NULL, 10));
  printf("budget ordinal=%s free=%zu total=%zu request=%s result=%d\n",
         ordinal, free_bytes, total_bytes, request, result);
  if (result == CUDA_SUCCESS) CHECK(cuMemFree(pointer));
  CHECK(cuDevicePrimaryCtxRelease(device));
  return result == CUDA_SUCCESS ? 0 : (result == CUDA_ERROR_OUT_OF_MEMORY ? 2 : 1);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  CHECK(cuInit(0));
  if (argc == 4 && strcmp(argv[1], "budget") == 0) return check_budget(argv[2], argv[3]);
  const int use_nvml = !getenv("VGPU_MIGRATION_SKIP_NVML");
  if (use_nvml && nvmlInit_v2() != NVML_SUCCESS) return 3;

  int count;
  CHECK(cuDeviceGetCount(&count));
  if (count < 1 || count > 2 || argc < 2) return 4;
  struct allocation allocations[2] = {0};
  nvmlDevice_t saved[2] = {0};
  for (int ordinal = 0; use_nvml && ordinal < count; ordinal++) {
    CUdevice device;
    char uuid[NVML_DEVICE_UUID_BUFFER_SIZE];
    CHECK(cuDeviceGet(&device, ordinal));
    uuid_of(device, uuid);
    if (nvmlDeviceGetHandleByUUID(uuid, &saved[ordinal]) != NVML_SUCCESS) return 5;
  }

  for (int arg = 1; arg < argc; arg++) {
    char *end;
    long ordinal = strtol(argv[arg], &end, 10);
    if (end == argv[arg] || *end || ordinal < 0 || ordinal >= count) return 4;
    struct allocation *allocation = &allocations[ordinal];
    if (allocation->context) return 4;
    CUdevice device;
    CHECK(cuDeviceGet(&device, (int)ordinal));
    CHECK(cuDevicePrimaryCtxRetain(&allocation->context, device));
    CHECK(cuCtxSetCurrent(allocation->context));
    CHECK(cuStreamCreate(&allocation->stream, CU_STREAM_DEFAULT));
    CHECK(cuMemAlloc(&allocation->pointer, bytes));
    allocation->pattern = 0x5a000000u | ((uint32_t)getpid() & 0xffffu) << 2 | (uint32_t)ordinal;
    CHECK(cuMemsetD32Async(allocation->pointer, allocation->pattern, bytes / sizeof(uint32_t),
                           allocation->stream));
    if (getenv("VGPU_MIGRATION_PROBE_KERNEL")) {
      CUmodule module;
      CHECK(cuModuleLoadData(&module, write_pattern));
      CHECK(cuModuleGetFunction(&allocation->kernel, module, "write_pattern"));
    }
  }

  for (unsigned int tick = 0;; tick++) {
    for (int ordinal = 0; ordinal < count; ordinal++) observe(ordinal, saved[ordinal], &allocations[ordinal]);
    printf("verified tick=%u pid=%ld devices=%d\n", tick, (long)getpid(), count);
    sleep(1);
  }
}
