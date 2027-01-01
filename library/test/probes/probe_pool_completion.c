/* One process, one GPU. Compare an event after free with the whole stream. */
#include <cuda.h>
#include <nvml.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define CHECK(x) do { CUresult r = (x); if (r) { fprintf(stderr, "%s: %d\n", #x, r); exit(1); } } while (0)
#define BYTES (64ULL << 20)

typedef struct { sem_t entered, resume; } gate_t;
static nvmlDevice_t gpu;

static void CUDA_CB hold(void *data) {
  gate_t *g = data;
  if (sem_post(&g->entered) || sem_wait(&g->resume)) abort();
}

static uint64_t now_us(void) {
  struct timespec t;
  REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &t));
  return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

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

static void wait_event(CUevent event) {
  CUresult result;
  do {
    result = cuEventQuery(event);
  } while (result == CUDA_ERROR_NOT_READY);
  REQUIRE(result == CUDA_SUCCESS);
}

int main(int argc, char **argv) {
  REQUIRE(argc == 2);
  int retained = !strcmp(argv[1], "retained");
  int sync_prefix = !strcmp(argv[1], "prefix-sync");
  int tail = sync_prefix || retained || !strcmp(argv[1], "tail");
  int sync_event = !strcmp(argv[1], "event-sync");
  int query_again = !strcmp(argv[1], "query-again");
  REQUIRE(tail || sync_event || query_again || !strcmp(argv[1], "idle"));
  alarm(25);
  setbuf(stdout, NULL);
  CUdevice dev;
  CUcontext ctx;
  CUstream stream;
  CUevent done;
  CUmemoryPool pool;
  CUdeviceptr ptr;
  gate_t gates[2];
  for (int i = 0; i < 2; ++i) {
    REQUIRE(!sem_init(&gates[i].entered, 0, 0));
    REQUIRE(!sem_init(&gates[i].resume, 0, 0));
  }
  CHECK(cuInit(0));
  CHECK(cuDeviceGet(&dev, 0));
  CHECK(cuCtxCreate_v2(&ctx, 0, dev));
  CHECK(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
  CHECK(cuEventCreate(&done, CU_EVENT_DISABLE_TIMING));
  char bus[32];
  CHECK(cuDeviceGetPCIBusId(bus, sizeof(bus), dev));
  REQUIRE(nvmlInit_v2() == NVML_SUCCESS);
  REQUIRE(nvmlDeviceGetHandleByPciBusId_v2(bus, &gpu) == NVML_SUCCESS);
  CUmemPoolProps props = {0};
  props.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
  props.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  props.location.id = dev;
  CHECK(cuMemPoolCreate(&pool, &props));
  uint64_t threshold = UINT64_MAX;
  CHECK(cuMemPoolSetAttribute(pool, CU_MEMPOOL_ATTR_RELEASE_THRESHOLD, &threshold));
  CHECK(cuMemAllocFromPoolAsync(&ptr, BYTES, pool, stream));
  CHECK(cuMemsetD8Async(ptr, 7, BYTES, stream));
  CHECK(cuStreamSynchronize(stream));
  uint64_t reserved;
  CHECK(cuMemPoolGetAttribute(pool, CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &reserved));
  REQUIRE(reserved == BYTES);
  if (!retained) CHECK(cuMemPoolDestroy(pool));
  CHECK(cuLaunchHostFunc(stream, hold, &gates[0]));
  REQUIRE(!sem_wait(&gates[0].entered));
  uint64_t initial = used();
  size_t room = available();
  CHECK(cuMemFreeAsync(ptr, stream));
  CHECK(cuEventRecord(done, stream));
  if (tail) CHECK(cuLaunchHostFunc(stream, hold, &gates[1]));
  REQUIRE(cuEventQuery(done) == CUDA_ERROR_NOT_READY);
  REQUIRE(cuStreamQuery(stream) == CUDA_ERROR_NOT_READY);
  REQUIRE(used() == initial && available() == room);
  REQUIRE(!sem_post(&gates[0].resume));
  wait_event(done);
  uint64_t start = now_us();
  uint64_t event_used = used();
  CUresult query = cuStreamQuery(stream);
  REQUIRE(query == CUDA_SUCCESS || query == CUDA_ERROR_NOT_READY);
  if (tail) {
    REQUIRE(query == CUDA_ERROR_NOT_READY);
    REQUIRE(!sem_wait(&gates[1].entered));
    REQUIRE(cuStreamQuery(stream) == CUDA_ERROR_NOT_READY);
  }
  size_t event_room = available();
  printf("event mode=%s stream_ready=%d nvml_drop=%lld room_gain=%lld\n", argv[1],
         query == CUDA_SUCCESS, (long long)initial - (long long)event_used,
         (long long)event_room - (long long)room);
  if (sync_prefix) {
    CHECK(cuEventSynchronize(done));
    uint64_t limit = now_us() + 100000;
    while (used() + BYTES != initial || available() != room + BYTES) {
      REQUIRE(now_us() < limit);
      usleep(1000);
    }
    REQUIRE(cuStreamQuery(stream) == CUDA_ERROR_NOT_READY);
    puts("prefix recovered=67108864 stream_ready=0");
  }
  if (tail) REQUIRE(!sem_post(&gates[1].resume));
  CUresult status;
  do {
    status = cuStreamQuery(stream);
  } while (status == CUDA_ERROR_NOT_READY);
  REQUIRE(status == CUDA_SUCCESS);
  uint64_t idle_used = used();
  size_t idle_room = available();
  printf("idle mode=%s nvml_drop=%lld room_gain=%lld\n", argv[1],
         (long long)initial - (long long)idle_used, (long long)idle_room - (long long)room);
  if (sync_event) CHECK(cuEventSynchronize(done));
  /* Do not synchronize or trim during this observation window. */
  uint64_t deadline = now_us() + 100000;
  long long nvml_us = -1, room_us = -1;
  do {
    if (query_again) {
      CHECK(cuEventQuery(done));
      CHECK(cuStreamQuery(stream));
    }
    if (nvml_us < 0 && used() + BYTES == initial) nvml_us = (long long)(now_us() - start);
    if (room_us < 0 && available() == room + BYTES) room_us = (long long)(now_us() - start);
    if (nvml_us >= 0 && room_us >= 0) break;
    usleep(1000);
  } while (now_us() < deadline);
  printf("poll mode=%s nvml_us=%lld room_us=%lld\n", argv[1], nvml_us, room_us);
  if (sync_event || sync_prefix) REQUIRE(nvml_us >= 0 && room_us >= 0);
  CHECK(cuStreamSynchronize(stream));
  if (retained) {
    REQUIRE(nvml_us < 0 && room_us < 0);
    CHECK(cuMemPoolGetAttribute(pool, CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &reserved));
    REQUIRE(reserved == BYTES && used() == initial && available() == room);
    CHECK(cuMemPoolTrimTo(pool, 0));
    CHECK(cuMemPoolDestroy(pool));
  }
  uint64_t sync_time = now_us();
  while (used() + BYTES != initial || available() != room + BYTES) {
    REQUIRE(now_us() - sync_time < 2000000);
    usleep(1000);
  }
  CHECK(cuEventDestroy(done));
  CHECK(cuStreamDestroy(stream));
  CHECK(cuCtxDestroy(ctx));
  REQUIRE(nvmlShutdown() == NVML_SUCCESS);
  for (int i = 0; i < 2; ++i) {
    REQUIRE(!sem_destroy(&gates[i].entered));
    REQUIRE(!sem_destroy(&gates[i].resume));
  }
  printf("PASS mode=%s recovered=%llu\n", argv[1], BYTES);
  return 0;
}
