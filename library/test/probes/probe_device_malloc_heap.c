/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cuda.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "test_utils.h"

#ifdef VGPU_PROBE_HEAP_VULKAN
#define PROBE_TOOLKIT_NVML
#include "probe_vk.h"
#else
#define MIB ((size_t)1 << 20)
#endif

#ifdef VGPU_PROBE_HEAP_CUPTI
#include <cupti.h>
#include <stdatomic.h>

static atomic_int activity_failure;

static void CUPTIAPI activity_request(uint8_t **buffer, size_t *size, size_t *records) {
  *size = 64 * 1024;
  *records = 0;
  *buffer = malloc(*size);
  if (*buffer == NULL) {
    *size = 0;
    atomic_store(&activity_failure, 1);
  }
}

static void CUPTIAPI activity_complete(CUcontext context, uint32_t stream, uint8_t *buffer,
                                      size_t size, size_t valid) {
  (void)size;
  CUpti_Activity *record;
  CUptiResult rc = CUPTI_ERROR_MAX_LIMIT_REACHED;
  while (valid != 0 && (rc = cuptiActivityGetNextRecord(buffer, valid, &record)) == CUPTI_SUCCESS) {
    if (record->kind == CUPTI_ACTIVITY_KIND_MEMORY2) {
      const CUpti_ActivityMemory3 *memory = (const CUpti_ActivityMemory3 *)record;
      printf("CUPTI memory: context=%u operation=%u bytes=%llu correlation=%u\n",
             memory->contextId, (unsigned)memory->memoryOperationType,
             (unsigned long long)memory->bytes, memory->correlationId);
    }
  }
  size_t dropped = 0;
  if (rc != CUPTI_ERROR_MAX_LIMIT_REACHED ||
      cuptiActivityGetNumDroppedRecords(context, stream, &dropped) != CUPTI_SUCCESS || dropped != 0) {
    fprintf(stderr, "CUPTI activity incomplete: result=%d dropped=%zu\n", rc, dropped);
    atomic_store(&activity_failure, 1);
  }
  free(buffer);
}

static int activity_start(void) {
  uint32_t version = 0;
  CUptiResult rc = cuptiGetVersion(&version);
  if (rc == CUPTI_SUCCESS) rc = cuptiActivityRegisterCallbacks(activity_request, activity_complete);
  if (rc == CUPTI_SUCCESS) rc = cuptiActivityEnable(CUPTI_ACTIVITY_KIND_MEMORY2);
  printf("CUPTI start: version=%u result=%d\n", version, rc);
  return rc != CUPTI_SUCCESS;
}

static int activity_stage(const char *stage) {
  printf("CUPTI stage: %s\n", stage);
  return cuptiActivityFlushAll(0) != CUPTI_SUCCESS || atomic_load(&activity_failure);
}

static int activity_context(const char *label, CUcontext context) {
  uint32_t id;
  CUptiResult rc = cuptiGetContextId(context, &id);
  if (rc != CUPTI_SUCCESS) return 1;
  printf("CUPTI identity: %s=%u\n", label, id);
  return 0;
}
#endif

static int sample(nvmlDevice_t gpu, const char *stage, size_t *used) {
  nvmlProcessInfo_t processes[128];
  unsigned count = sizeof(processes) / sizeof(processes[0]);
  nvmlReturn_t rc = nvmlDeviceGetComputeRunningProcesses_v2(gpu, &count, processes);
  if (rc != NVML_SUCCESS) {
    fprintf(stderr, "%s: NVML query failed: %d\n", stage, rc);
    return 1;
  }
  *used = 0;
  for (unsigned i = 0; i < count; i++) {
    if (processes[i].pid != (unsigned)getpid()) continue;
    if (processes[i].usedGpuMemory == (unsigned long long)NVML_VALUE_NOT_AVAILABLE) return 1;
    *used = processes[i].usedGpuMemory;
    break;
  }
  printf("%s: pid_bytes=%zu\n", stage, *used);
  return 0;
}

typedef struct {
  CUcontext context;
  int ready;
  bool release;
  bool destroy;
  size_t bytes;
  CUdeviceptr *allocation;
  CUresult result;
} peer_lock_operation_t;

static void *run_peer_lock_operation(void *arg) {
  peer_lock_operation_t *op = arg;
  op->result = cuCtxSetCurrent(op->context);
  char started = op->result == CUDA_SUCCESS ? '+' : '-';
  if (write(op->ready, &started, 1) != 1 || op->result != CUDA_SUCCESS) return NULL;
  if (op->destroy) {
    op->result = cuCtxDestroy(op->context);
    if (op->result == CUDA_SUCCESS) *op->allocation = 0;
  } else if (op->release) {
    op->result = cuMemFree(*op->allocation);
    if (op->result == CUDA_SUCCESS) *op->allocation = 0;
  } else {
    op->result = cuMemAlloc(op->allocation, op->bytes);
  }
  return NULL;
}

static int timed_peer_join(pthread_t thread, long milliseconds) {
  struct timespec deadline;
  if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) return errno;
  deadline.tv_sec += milliseconds / 1000;
  deadline.tv_nsec += (milliseconds % 1000) * 1000000L;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec++;
    deadline.tv_nsec -= 1000000000L;
  }
  return pthread_timedjoin_np(thread, NULL, &deadline);
}

#ifdef VGPU_PROBE_HEAP_VULKAN
static probe_vk_t mixed_vk;
static probe_nvml_t mixed_nvml;
static VkDeviceMemory mixed_memory;
static pthread_t mixed_thread;
static pthread_barrier_t mixed_ready;
static unsigned long long mixed_held;

static unsigned long long mixed_graphics_bytes(void) {
  nvmlProcessInfo_t entries[PROBE_MAX_PIDS];
  unsigned count = PROBE_MAX_PIDS;
  if (mixed_nvml.graphics(mixed_nvml.dev, &count, entries) != NVML_SUCCESS || count > PROBE_MAX_PIDS)
    return PROBE_NA;
  return probe_used(entries, count, getpid(), NULL);
}

static void *mixed_release(void *unused) {
  (void)unused;
  pthread_barrier_wait(&mixed_ready);
  mixed_vk.vkFreeMemory(mixed_vk.device, mixed_memory, NULL);
  return NULL;
}

int vgpu_test_heap_mixed_publish(void) {
  mixed_held = mixed_graphics_bytes();
  if (mixed_held == PROBE_NA || pthread_barrier_init(&mixed_ready, NULL, 2) ||
      pthread_create(&mixed_thread, NULL, mixed_release, NULL)) return 1;
  pthread_barrier_wait(&mixed_ready);
  if (timed_peer_join(mixed_thread, 200) != ETIMEDOUT || mixed_graphics_bytes() != mixed_held) return 1;
  puts("same-PID Vulkan free waited during heap publication");
  return 0;
}

static int verify_mixed_release(size_t room_before_use) {
  int joined = timed_peer_join(mixed_thread, 3000);
  if (joined || mixed_held < 514 * MIB || mixed_graphics_bytes() != mixed_held - 514 * MIB) return 1;
  pthread_barrier_destroy(&mixed_ready);
  size_t room, total;
  CHECK_DRV_API(cuMemGetInfo(&room, &total));
  if (total != 1536 * MIB || room != room_before_use + 514 * MIB) return 1;
  puts("same-PID Vulkan freed 514 MiB after heap publication");
  return 0;
}

static int verify_mixed_loss(void) {
  unsigned long long before = mixed_graphics_bytes();
  mixed_vk.vkFreeMemory(mixed_vk.device, mixed_memory, NULL);
  if (before == PROBE_NA || before < 514 * MIB || mixed_graphics_bytes() != before - 514 * MIB) return 1;
  CHECK_DRV_API(cuCtxSynchronize());
  size_t room, total;
  CHECK_DRV_API(cuMemGetInfo(&room, &total));
  if (room != 0 || total != 1536 * MIB) return 1;
  puts("same-PID Vulkan release left lost backing unresolved");
  return 0;
}
#endif

/* Resolved from the executable only in the test build of the actual hooks. */
static peer_lock_operation_t token_peer;
static pthread_t token_thread;
static size_t token_held_sample;
static nvmlDevice_t token_gpu;
static bool token_worker_started;

int vgpu_test_heap_before_publish(void) {
  int ready[2];
  if (pipe2(ready, O_CLOEXEC) != 0) return 1;
  token_peer.ready = ready[1];
  if (pthread_create(&token_thread, NULL, run_peer_lock_operation, &token_peer) != 0) {
    close(ready[0]);
    close(ready[1]);
    return 1;
  }
  struct pollfd signal = {.fd = ready[0], .events = POLLIN};
  char started = 0;
  bool ready_to_free = poll(&signal, 1, 3000) == 1 &&
                       read(ready[0], &started, 1) == 1 && started == '+';
  if (!ready_to_free) _Exit(1);
  close(ready[0]);
  close(ready[1]);
  int result = timed_peer_join(token_thread, 200);
  printf("token publish boundary: peer waiting=%d\n", result == ETIMEDOUT);
  if (result != ETIMEDOUT) return 1;
  token_worker_started = true;
  return sample(token_gpu, "token locked before publication", &token_held_sample);
}

static int verify_token_release(const char *path) {
  if (!token_worker_started || timed_peer_join(token_thread, 3000) != 0 ||
      token_peer.result != CUDA_SUCCESS) _Exit(1);
  size_t after;
  uint64_t pending;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 1;
  ssize_t got = read(fd, &pending, sizeof(pending));
  close(fd);
  if (got != sizeof(pending) || pending != 0 ||
      sample(token_gpu, "token released after publication", &after) ||
      token_held_sample < token_peer.bytes || after != token_held_sample - token_peer.bytes)
    return 1;
  puts("token fixture reservation published and peer released");
  return 0;
}

static int open_device_sample_lock(const char *path) {
  int fd = open(path, O_RDWR | O_CLOEXEC);
  struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  if (fd < 0 || fcntl(fd, F_OFD_SETLK, &lock) != 0) {
    perror("holding library device lock");
    if (fd >= 0) close(fd);
    return -1;
  }
  return fd;
}

static int report_locked_call(int fd, struct timespec start, CUresult result) {
  if (fd < 0) return 0;
  close(fd);
  struct timespec end;
  if (clock_gettime(CLOCK_MONOTONIC, &end) != 0) return 1;
  long long elapsed = (end.tv_sec - start.tv_sec) * 1000000000LL + end.tv_nsec - start.tv_nsec;
  printf("first use with outer OFD: duration_ns=%lld cuda_result=%d\n", elapsed, result);
  return 0;
}

static int interleave_under_device_lock(nvmlDevice_t gpu, const char *path, CUcontext peer,
                                        const char *operation, size_t peer_bytes,
                                        CUdeviceptr *peer_alloc, CUdeviceptr *peer_extra) {
  bool destroy = !strcmp(operation, "destroy");
  bool release = destroy || !strcmp(operation, "free");
  bool wait_for_unlock = !release ||
                         getenv(destroy ? "VGPU_PROBE_HEAP_SERIALIZE_DESTROY" :
                                         "VGPU_PROBE_HEAP_SERIALIZE_FREE") != NULL;
  int fd = open_device_sample_lock(path);
  if (fd < 0) return 1;
  size_t before = 0, while_locked = 0, after = 0;
  int ready[2];
  if (sample(gpu, "device lock before peer call", &before) || pipe2(ready, O_CLOEXEC) != 0) {
    close(fd);
    return 1;
  }
  peer_lock_operation_t op = {
      .context = peer, .ready = ready[1], .release = release, .destroy = destroy, .bytes = peer_bytes,
      .allocation = release ? peer_alloc : peer_extra,
  };
  pthread_t thread;
  if (pthread_create(&thread, NULL, run_peer_lock_operation, &op) != 0) {
    close(ready[0]);
    close(ready[1]);
    close(fd);
    return 1;
  }
  struct pollfd signal = {.fd = ready[0], .events = POLLIN};
  char started = 0;
  bool worker_started = poll(&signal, 1, 3000) == 1 && read(ready[0], &started, 1) == 1 && started == '+';
  int held_result = worker_started ? timed_peer_join(thread, 200) : ETIMEDOUT;
  int missing_sample = sample(gpu, "device lock held after peer starts", &while_locked);
  close(fd);
  if (held_result != 0 && timed_peer_join(thread, 3000) != 0) {
    fprintf(stderr, "peer did not finish after releasing device lock\n");
    _Exit(1);
  }
  close(ready[0]);
  close(ready[1]);
  if (sample(gpu, "device lock released", &after)) return 1;
  printf("peer %s under device lock: joined=%d cuda_result=%d\n", operation, held_result == 0, op.result);
  size_t expected_after = release ? before - peer_bytes : before + peer_bytes;
  if (!worker_started || missing_sample || op.result != CUDA_SUCCESS ||
      (release && before < peer_bytes) ||
      (wait_for_unlock ? held_result != ETIMEDOUT || while_locked != before
                       : held_result != 0 || while_locked != expected_after) ||
      after != expected_after) {
    fprintf(stderr, "unexpected peer completion or residency at the device lock boundary\n");
    return 1;
  }
  return 0;
}

static CUresult sample_heap_setter(const char *stage, size_t limit) {
  CUresult rc = cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, limit);
  printf("%s: same_limit_rc=%d\n", stage, rc);
  return rc;
}

static int sample_view(nvmlDevice_t gpu, const char *stage, size_t *used, size_t *room) {
  if (sample(gpu, stage, used)) return 1;
  size_t quota;
  CHECK_DRV_API(cuMemGetInfo(room, &quota));
  printf("%s: room=%zu quota=%zu\n", stage, *room, quota);
  return 0;
}

static int check_first_use(bool uses_heap, size_t before, size_t after,
                           size_t room_before, size_t room_after) {
  if (after < before || room_after > room_before ||
      (after > before) != uses_heap || after - before != room_before - room_after) {
    fprintf(stderr, "unexpected first-use samples: heap=%d PID %zu -> %zu room %zu -> %zu\n",
            uses_heap, before, after, room_before, room_after);
    return 1;
  }
  return 0;
}

static int interleave_peer(nvmlDevice_t gpu, CUcontext target, CUcontext peer, const char *operation,
                           size_t peer_bytes, CUdeviceptr *peer_alloc, CUdeviceptr *peer_extra) {
  const char *token_path = getenv("VGPU_TEST_HEAP_TOKEN_FILE");
  if (token_path != NULL) return verify_token_release(token_path);
  const char *lock_path = getenv("VGPU_PROBE_HEAP_DEVICE_LOCK");
  if (lock_path != NULL) {
    return interleave_under_device_lock(gpu, lock_path, peer, operation, peer_bytes, peer_alloc, peer_extra);
  }
  CHECK_DRV_API(cuCtxSetCurrent(peer));
  if (!strcmp(operation, "free")) {
    CHECK_DRV_API(cuMemFree(*peer_alloc));
    *peer_alloc = 0;
  } else {
    CHECK_DRV_API(cuMemAlloc(peer_extra, peer_bytes));
  }
  CHECK_DRV_API(cuCtxSetCurrent(target));
  return 0;
}

static int check_interleaved_use(bool uses_heap, const char *operation, size_t before, size_t after,
                                 size_t room_before, size_t room_after, size_t peer_bytes) {
  long long change = (long long)after - (long long)before;
  long long room_change = (long long)room_before - (long long)room_after;
  long long peer_change = (long long)peer_bytes;
  long long expected = (uses_heap ? 514LL * (long long)MIB : 0) +
                       (!strcmp(operation, "alloc") ? peer_change : -peer_change);
  printf("interleaved sample: pid_delta=%lld room_delta=%lld expected=%lld\n",
         change, room_change, expected);
  if (change != expected || room_change != change) {
    fprintf(stderr, "peer interleaving did not produce the expected isolated fixture delta\n");
    return 1;
  }
  return 0;
}

static int check_context_window(nvmlDevice_t gpu, CUcontext target, CUcontext peer,
                                bool uses_heap, size_t before, size_t room_before,
                                size_t target_limit, size_t peer_limit) {
#if CUDA_VERSION >= 12000
  unsigned long long target_id, peer_id;
  CHECK_DRV_API(cuCtxGetId(target, &target_id));
  CHECK_DRV_API(cuCtxGetId(peer, &peer_id));
  printf("window context IDs: target=%llu peer=%llu\n", target_id, peer_id);
  if (target_id == peer_id) return 1;
#endif
  const size_t growth = uses_heap ? 514 * MIB : 0;
  if (room_before < growth) return 1;
  struct timespec start, now;
  if (clock_gettime(CLOCK_MONOTONIC, &start) != 0) return 1;
  for (;;) {
    size_t used = 0, room = 0;
    if (!sample_view(gpu, "isolated target sample", &used, &room) &&
        used == before + growth && room == room_before - growth) {
      size_t peer_room, peer_total;
      CHECK_DRV_API(cuCtxSetCurrent(peer));
      CHECK_DRV_API(cuMemGetInfo(&peer_room, &peer_total));
      printf("isolated peer view: room=%zu total=%zu\n", peer_room, peer_total);
      if (sample_heap_setter("isolated peer", peer_limit) != CUDA_SUCCESS) return 1;
      CHECK_DRV_API(cuCtxSetCurrent(target));
      CUresult expected = uses_heap ? CUDA_ERROR_INVALID_VALUE : CUDA_SUCCESS;
      if (peer_room == room && sample_heap_setter("isolated target", target_limit) == expected) return 0;
      return 1;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 1;
    long long elapsed_ns = (now.tv_sec - start.tv_sec) * 1000000000LL + now.tv_nsec - start.tv_nsec;
    if (elapsed_ns >= 250000000LL) {
      fprintf(stderr, "no matching isolated PID and quota sample within 250 ms\n");
      return 1;
    }
    const struct timespec interval = {.tv_nsec = 1000000};
    nanosleep(&interval, NULL);
  }
}

/* A controller may hold the process at defined boundaries and query its view. */
static int checkpoint(const char *stage, nvmlDevice_t gpu) {
  if (!getenv("VGPU_PROBE_HEAP_CHECKPOINTS")) return 0;
  printf("checkpoint: %s\n", stage);
  fflush(stdout);
  char command[64];
  while (fgets(command, sizeof(command), stdin)) {
    if (!strcmp(command, "next\n")) return 0;
    if (!strcmp(command, "retry sample\n")) {
      CHECK_DRV_API(cuCtxSynchronize());
      puts("retry complete");
      fflush(stdout);
      continue;
    }
    if (!strncmp(command, "alloc ", 6)) {
      char *end;
      errno = 0;
      unsigned long long bytes = strtoull(command + 6, &end, 10);
      if (errno || end == command + 6 || strcmp(end, "\n") || !bytes || bytes > (size_t)-1)
        break;
      CUdeviceptr ptr;
      puts("admission: entering");
      fflush(stdout);
      CUresult rc = cuMemAlloc(&ptr, (size_t)bytes);
      printf("allocation: bytes=%llu rc=%d\n", bytes, rc);
      if (rc == CUDA_SUCCESS) {
        CHECK_DRV_API(cuMemFree(ptr));
      }
      puts("allocation complete");
      fflush(stdout);
      continue;
    }
    if (strcmp(command, "view\n")) break;
    size_t used, room;
    if (sample_view(gpu, stage, &used, &room)) return 1;
    puts("view complete");
    fflush(stdout);
  }
  fprintf(stderr, "unexpected checkpoint command at %s\n", stage);
  return 1;
}

static int verify_setter_refusal(nvmlDevice_t gpu, size_t original, size_t requested) {
  CUdeviceptr filler;
  CHECK_DRV_API(cuMemAlloc(&filler, 320 * MIB));
  size_t used, room, after_used, after_room, after_limit;
  if (sample_view(gpu, "before expected setter refusal", &used, &room)) return 1;
  CUresult rc = cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, requested);
  printf("tight setter: rc=%d\n", rc);
  CHECK_DRV_API(cuCtxGetLimit(&after_limit, CU_LIMIT_MALLOC_HEAP_SIZE));
  if (sample_view(gpu, "after expected setter refusal", &after_used, &after_room)) return 1;
  CHECK_DRV_API(cuMemFree(filler));
  if (rc != CUDA_ERROR_OUT_OF_MEMORY || after_limit != original ||
      used != after_used || room != after_room) {
    fprintf(stderr, "expected setter OOM with unchanged limit, residency and headroom\n");
    return 1;
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 4 || argc > 5 ||
      (strcmp(argv[2], "used") && strcmp(argv[2], "used64") && strcmp(argv[2], "unused")) ||
      (argc == 5 && strcmp(argv[4], "within") && strcmp(argv[4], "over"))) {
    fprintf(stderr, "usage: %s cubin used|used64|unused GPU-uuid [within|over]\n", argv[0]);
    return 2;
  }
  bool uses_heap = strcmp(argv[2], "unused") != 0;
  bool sample_setter = getenv("VGPU_PROBE_HEAP_SAME_LIMIT") != NULL;
  bool use_graph = getenv("VGPU_PROBE_HEAP_GRAPH") != NULL;
  bool use_peer = getenv("VGPU_PROBE_HEAP_PEER") != NULL;
  const char *token_path = getenv("VGPU_TEST_HEAP_TOKEN_FILE");
  bool outer_lock = getenv("VGPU_PROBE_HEAP_OUTER_LOCK") != NULL;
  const char *lock_path = getenv("VGPU_PROBE_HEAP_DEVICE_LOCK");
  if (outer_lock && (!lock_path || use_peer)) {
    fprintf(stderr, "outer-lock probe requires a lock path and no peer\n");
    return 2;
  }
  const char *peer_operation = getenv("VGPU_PROBE_HEAP_PEER_INTERLEAVE");
  bool isolate_sample = getenv("VGPU_PROBE_HEAP_ISOLATED_SAMPLE") != NULL;
  size_t peer_bytes = (peer_operation && getenv("VGPU_PROBE_HEAP_PEER_MATCH") ? 514 : 64) * MIB;
  bool destroy_peer = peer_operation && !strcmp(peer_operation, "destroy");
  if (peer_operation != NULL &&
      (!use_peer || (strcmp(peer_operation, "alloc") && strcmp(peer_operation, "free") &&
                     !(destroy_peer && getenv("VGPU_PROBE_HEAP_DEVICE_LOCK"))))) {
    fprintf(stderr, "peer interleaving requires alloc, free, or destroy with the device-lock probe\n");
    return 2;
  }
  if (isolate_sample && peer_operation == NULL) {
    fprintf(stderr, "isolated sampling requires a deferred peer operation\n");
    return 2;
  }
  if (token_path && (!uses_heap || !peer_operation || strcmp(peer_operation, "free") ||
                     peer_bytes != 514 * MIB || isolate_sample || outer_lock)) {
    fprintf(stderr, "token fixture requires a heap-using target and a matching peer free\n");
    return 2;
  }
  const char *limit_arg = getenv("VGPU_PROBE_HEAP_BYTES");
  size_t requested_limit = 512 * MIB;
  if (limit_arg != NULL) {
    char *end;
    errno = 0;
    unsigned long long bytes = strtoull(limit_arg, &end, 10);
    if (limit_arg[0] < '0' || limit_arg[0] > '9' || *end || errno || !bytes ||
        bytes > (size_t)-1) {
      fprintf(stderr, "invalid VGPU_PROBE_HEAP_BYTES\n");
      return 2;
    }
    requested_limit = (size_t)bytes;
  }
  CHECK_DRV_API(cuInit(0));
#ifdef VGPU_PROBE_HEAP_VULKAN
  bool mixed = getenv("VGPU_TEST_HEAP_MIXED") != NULL;
  bool mixed_loss = mixed && getenv("VGPU_TEST_HEAP_HANDOFF_SAMPLE_LOSS") != NULL;
  if (mixed) {
    probe_vk_load(&mixed_vk);
    probe_vk_instance(&mixed_vk);
    probe_vk_device(&mixed_vk, 0, NULL, 0);
    probe_nvml_open(&mixed_nvml, mixed_vk.gpu_uuid);
    int type = probe_vk_vram_type(&mixed_vk);
    uint32_t heap = mixed_vk.mem.memoryTypes[type].heapIndex;
    if (mixed_vk.mem.memoryHeaps[heap].size != 1536 * MIB) return 1;
    VKCHECK(probe_vk_alloc(&mixed_vk, type, 514 * MIB, NULL, &mixed_memory));
  }
#endif
#ifdef VGPU_PROBE_HEAP_CUPTI
  if (activity_start()) return 1;
#endif
  int count;
  CHECK_DRV_API(cuDeviceGetCount(&count));
  if (count != 1) return VGPU_TEST_RC_SKIP;
  nvmlDevice_t gpu;
  if (nvmlInit() != NVML_SUCCESS || nvmlDeviceGetHandleByUUID(argv[3], &gpu) != NVML_SUCCESS) return 1;
  CUcontext ctx;
  CHECK_DRV_API(CUCTX_CREATE(&ctx, 0, 0));
#ifdef VGPU_PROBE_HEAP_CUPTI
  if (activity_context("target", ctx)) return 1;
#endif
  CUdeviceptr out;
  CHECK_DRV_API(cuMemAlloc(&out, sizeof(unsigned)));
  if (getenv("VGPU_PROBE_HEAP_CHECK_INVALID_FREE") && cuMemFree(1) != CUDA_ERROR_INVALID_VALUE) {
    fprintf(stderr, "invalid cuMemFree did not propagate the driver result\n");
    return 1;
  }
  if (getenv("VGPU_PROBE_HEAP_CHECK_INVALID_DESTROY")) {
    CUresult rc = cuCtxDestroy(NULL);
    printf("invalid cuCtxDestroy: rc=%d\n", rc);
    if (rc != CUDA_ERROR_INVALID_CONTEXT && rc != CUDA_ERROR_INVALID_VALUE) return 1;
  }
  size_t base, set, loaded, resolved, launched, synced, unloaded, destroyed, room, quota;
  if (sample(gpu, "before setter", &base)) return 1;
  if (checkpoint("before setter", gpu)) return 1;
  size_t original_limit, effective_limit;
  CHECK_DRV_API(cuCtxGetLimit(&original_limit, CU_LIMIT_MALLOC_HEAP_SIZE));
  if (getenv("VGPU_PROBE_HEAP_TIGHT_SETTER") &&
      verify_setter_refusal(gpu, original_limit, requested_limit)) return 1;
  if (limit_arg != NULL || !getenv("VGPU_PROBE_HEAP_DEFAULT")) {
    CHECK_DRV_API(cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, requested_limit));
  } else {
    requested_limit = original_limit;
  }
  CHECK_DRV_API(cuCtxGetLimit(&effective_limit, CU_LIMIT_MALLOC_HEAP_SIZE));
  if (peer_operation != NULL && effective_limit != 512 * MIB) {
    fprintf(stderr, "peer interleaving requires the 512 MiB fixture limit\n");
    return 2;
  }
  printf("heap limit: original=%zu requested=%zu effective=%zu\n",
         original_limit, requested_limit, effective_limit);
  if (sample(gpu, "after setter", &set)) return 1;
  if (checkpoint("after setter", gpu)) return 1;
  CUmodule module;
  CHECK_DRV_API(cuModuleLoad(&module, argv[1]));
  if (sample(gpu, "after load", &loaded)) return 1;
  CUfunction fn;
  CHECK_DRV_API(cuModuleGetFunction(&fn, module, uses_heap ? "heap_used" : "heap_unused"));
  if (sample_view(gpu, "after get function", &resolved, &room)) return 1;
  size_t before_use = resolved, room_before_use = room;
  CUcontext peer = NULL;
  CUdeviceptr peer_alloc = 0, peer_extra = 0;
  size_t peer_limit;
  size_t peer_change = peer_bytes;
  if (use_peer) {
    CHECK_DRV_API(CUCTX_CREATE(&peer, 0, 0));
#ifdef VGPU_PROBE_HEAP_CUPTI
    if (activity_context("peer", peer)) return 1;
#endif
    CHECK_DRV_API(cuCtxGetLimit(&peer_limit, CU_LIMIT_MALLOC_HEAP_SIZE));
    CHECK_DRV_API(cuMemAlloc(&peer_alloc, peer_bytes));
    if (sample_view(gpu, "after peer allocation", &before_use, &room_before_use) ||
        before_use <= resolved) return 1;
    if (destroy_peer) peer_change = before_use - resolved;
    CHECK_DRV_API(cuCtxSetCurrent(ctx));
    if (sample_heap_setter("target after peer allocation", effective_limit) != CUDA_SUCCESS) return 1;
    if (token_path) {
      token_gpu = gpu;
      token_peer = (peer_lock_operation_t){
          .context = peer, .release = true, .bytes = peer_bytes, .allocation = &peer_alloc,
      };
    }
  }
  if (sample_setter) sample_heap_setter("before launch", effective_limit);
  size_t bytes = strcmp(argv[2], "used64") == 0 ? 64 : 4 * MIB;
  void *params[] = {&out, &bytes};
  CUstream stream = NULL;
  CUgraph graph = NULL;
  CUgraphExec exec = NULL;
  struct timespec lock_start = {0};
  int call_lock = -1;
  if (use_graph) {
    size_t stage_bytes, stage_room;
    CHECK_DRV_API(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
    CHECK_DRV_API(cuStreamBeginCapture(stream, CU_STREAM_CAPTURE_MODE_THREAD_LOCAL));
    CHECK_DRV_API(cuLaunchKernel(fn, 1, 1, 1, 1, 1, 1, 0, stream, params, NULL));
    CHECK_DRV_API(cuStreamEndCapture(stream, &graph));
    if (sample_view(gpu, "after capture", &before_use, &room_before_use)) return 1;
    if (sample_setter) sample_heap_setter("after capture", effective_limit);
    if (checkpoint("before first use", gpu)) return 1;
#ifdef VGPU_PROBE_HEAP_CUPTI
    if (activity_stage("before instantiate")) return 1;
#endif
    if (outer_lock && ((call_lock = open_device_sample_lock(lock_path)) < 0 ||
                       clock_gettime(CLOCK_MONOTONIC, &lock_start) != 0)) return 1;
    CUresult instantiated = cuGraphInstantiateWithFlags(&exec, graph, 0);
    if (report_locked_call(call_lock, lock_start, instantiated)) return 1;
    CHECK_DRV_API(instantiated);
#ifdef VGPU_PROBE_HEAP_VULKAN
    if (mixed && (mixed_loss ? verify_mixed_loss() : verify_mixed_release(room_before_use))) return 1;
#endif
#ifdef VGPU_PROBE_HEAP_CUPTI
    if (activity_stage("after instantiate")) return 1;
#endif
    if (checkpoint("after first use", gpu)) return 1;
    if (isolate_sample && check_context_window(gpu, ctx, peer, uses_heap, before_use, room_before_use,
                                               effective_limit, peer_limit)) return 1;
    if (peer_operation && interleave_peer(gpu, ctx, peer, peer_operation, peer_change, &peer_alloc, &peer_extra))
      return 1;
    if (sample_view(gpu, "after instantiate", &stage_bytes, &stage_room)) return 1;
    if (peer_operation && check_interleaved_use(uses_heap, peer_operation, before_use, stage_bytes,
                                               room_before_use, stage_room, peer_change))
      return 1;
    if (use_peer && !peer_operation &&
        check_first_use(uses_heap, before_use, stage_bytes, room_before_use, stage_room))
      return 1;
    if (sample_setter) sample_heap_setter("after instantiate", effective_limit);
    CHECK_DRV_API(cuGraphUpload(exec, stream));
    CHECK_DRV_API(cuStreamSynchronize(stream));
    if (sample(gpu, "after upload sync", &stage_bytes)) return 1;
    if (sample_setter) sample_heap_setter("after upload sync", effective_limit);
    CHECK_DRV_API(cuGraphLaunch(exec, stream));
  } else {
    if (checkpoint("before first use", gpu)) return 1;
#ifdef VGPU_PROBE_HEAP_CUPTI
    if (activity_stage("before launch")) return 1;
#endif
    if (outer_lock && ((call_lock = open_device_sample_lock(lock_path)) < 0 ||
                       clock_gettime(CLOCK_MONOTONIC, &lock_start) != 0)) return 1;
    CUresult launched_rc = cuLaunchKernel(fn, 1, 1, 1, 1, 1, 1, 0, NULL, params, NULL);
    if (report_locked_call(call_lock, lock_start, launched_rc)) return 1;
    CHECK_DRV_API(launched_rc);
#ifdef VGPU_PROBE_HEAP_VULKAN
    if (mixed && (mixed_loss ? verify_mixed_loss() : verify_mixed_release(room_before_use))) return 1;
#endif
#ifdef VGPU_PROBE_HEAP_CUPTI
    if (activity_stage("after launch")) return 1;
#endif
    if (checkpoint("after first use", gpu)) return 1;
    if (isolate_sample && check_context_window(gpu, ctx, peer, uses_heap, before_use, room_before_use,
                                               effective_limit, peer_limit)) return 1;
    if (peer_operation && interleave_peer(gpu, ctx, peer, peer_operation, peer_change, &peer_alloc, &peer_extra))
      return 1;
  }
  if (sample_view(gpu, "after launch", &launched, &room)) return 1;
  if (peer_operation && !use_graph &&
      check_interleaved_use(uses_heap, peer_operation, before_use, launched, room_before_use, room, peer_change))
    return 1;
  if (use_peer && !peer_operation && !use_graph &&
      check_first_use(uses_heap, before_use, launched, room_before_use, room))
    return 1;
  if (sample_setter) sample_heap_setter("after launch", effective_limit);
  CHECK_DRV_API(cuCtxSynchronize());
#ifdef VGPU_PROBE_HEAP_CUPTI
  if (activity_stage("after sync")) return 1;
#endif
  if (sample(gpu, "after sync", &synced)) return 1;
  if (sample_setter) sample_heap_setter("after sync", effective_limit);
  unsigned value;
  CHECK_DRV_API(cuMemcpyDtoH(&value, out, sizeof(value)));
  CHECK_DRV_API(cuMemGetInfo(&room, &quota));
  bool exceeded = synced > quota;
  printf("result: value=%u room=%zu total=%zu exceeded=%d\n", value, room, quota, exceeded);
  if (use_peer) {
    CUresult expected = uses_heap ? CUDA_ERROR_INVALID_VALUE : CUDA_SUCCESS;
    if (sample_heap_setter("target after execution", effective_limit) != expected) return 1;
  }
  if (use_peer && !destroy_peer) {
    CUresult expected = uses_heap ? CUDA_ERROR_INVALID_VALUE : CUDA_SUCCESS;
    CHECK_DRV_API(cuCtxSetCurrent(peer));
    if (sample_heap_setter("peer after target execution", peer_limit) != CUDA_SUCCESS) return 1;
    if (peer_extra) CHECK_DRV_API(cuMemFree(peer_extra));
    if (peer_alloc) CHECK_DRV_API(cuMemFree(peer_alloc));
    CHECK_DRV_API(cuCtxDestroy(peer));
    size_t after_peer_destroy;
    if (sample(gpu, "after peer destroy", &after_peer_destroy) || after_peer_destroy >= synced) return 1;
    CHECK_DRV_API(cuCtxSetCurrent(ctx));
    if (sample_heap_setter("target after peer destroy", effective_limit) != expected) return 1;
  }
  if (use_graph) {
    CHECK_DRV_API(cuGraphExecDestroy(exec));
    CHECK_DRV_API(cuGraphDestroy(graph));
    CHECK_DRV_API(cuStreamDestroy(stream));
  }
  CHECK_DRV_API(cuModuleUnload(module));
  if (sample(gpu, "after unload", &unloaded)) return 1;
  CHECK_DRV_API(cuCtxDestroy(ctx));
#ifdef VGPU_PROBE_HEAP_CUPTI
  if (activity_stage("after destroy")) return 1;
#endif
  if (checkpoint("after context destroy", gpu)) return 1;
#ifdef VGPU_PROBE_HEAP_VULKAN
  if (mixed) probe_vk_close(&mixed_vk);
#endif
  if (sample(gpu, "after destroy", &destroyed) || nvmlShutdown() != NVML_SUCCESS) return 1;
  if (argc == 5 && exceeded != (strcmp(argv[4], "over") == 0)) {
    fprintf(stderr, "expected residency %s quota, observed %zu bytes against %zu bytes\n",
            argv[4], synced, quota);
    return 1;
  }
  return value != 73 || base == 0 || destroyed != 0;
}
