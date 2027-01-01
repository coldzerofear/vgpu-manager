/* One process per case. The callback is only present in the test build. */
#include <cuda.h>
#include <errno.h>
#include <semaphore.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MIB (1024ULL * 1024ULL)
#define SIZE (128 * MIB)
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define CHECK(x) do { CUresult r_ = (x); if (r_) { fprintf(stderr, "%s: %d\n", #x, r_); exit(1); } } while (0)

static const char image[] =
    ".version 7.0\n.target sm_60\n.address_size 64\n"
    ".visible .global .align 16 .b8 payload[134217728];\n"
    ".visible .entry touch() { .reg .b64 %rd; .reg .b32 %r; "
    "mov.u64 %rd, payload; mov.u32 %r, 42; st.global.u32 [%rd], %r; ret; }\n";

static CUcontext peer, first;
static int delayed_async;
static int late_pool;
static CUevent late_event;
static CUcontext retire_ctx, resume_ctx;
static CUstream retire_stream;
static int retire_window;

static void *retire_after_submit(void *unused) {
  (void)unused;
  if (retire_stream) {
    CHECK(cuCtxSetCurrent(retire_ctx));
    CHECK(cuStreamDestroy(retire_stream));
    CHECK(cuCtxSetCurrent(NULL));
  } else {
    CHECK(cuCtxDestroy(retire_ctx));
  }
  return NULL;
}

/* The driver has accepted the free but the wrapper has not published it. */
void probe_async_free_returned(void) {
  if (!retire_window) return;
  retire_window = 0;
  pthread_t thread;
  REQUIRE(!pthread_create(&thread, NULL, retire_after_submit, NULL));
  REQUIRE(!pthread_join(thread, NULL));
  CHECK(cuCtxSetCurrent(resume_ctx));
}
static CUdeviceptr external;
static CUmemoryPool pool, other_pool;
static int dual, destroy_peer, retire_empty, missing, unstable, reads, recorded;
static size_t learned;
static unsigned generation;
static int armed, hits;
static size_t release_bytes;
static pthread_mutex_t sample = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t state = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t entered = PTHREAD_COND_INITIALIZER;
static pthread_t worker;
static int deferred, waiting, finished;

/* Test only: one armed lookup and one ordinary peer release per process. */
void probe_sample_begin(void) {
  if (!armed || pool) return;
  REQUIRE(pthread_mutex_lock(&sample) == 0);
  deferred = 1;
}

/* Called inside cuMemFree_v2, before forwarding to the driver. */
void probe_free_enter(CUdeviceptr ptr) {
  if (ptr != external || !deferred) return;
  REQUIRE(pthread_mutex_trylock(&sample) == EBUSY);
  REQUIRE(pthread_mutex_lock(&state) == 0);
  waiting = 1;
  REQUIRE(pthread_cond_signal(&entered) == 0);
  REQUIRE(pthread_mutex_unlock(&state) == 0);
  REQUIRE(pthread_mutex_lock(&sample) == 0);
  REQUIRE(finished);
  REQUIRE(pthread_mutex_unlock(&sample) == 0);
}

/* Never join a blocked release while the sampling lock is held. */
void probe_sample_end(void) {
  if (!deferred) return;
  REQUIRE(waiting && !finished);
  finished = 1;
  REQUIRE(pthread_mutex_unlock(&sample) == 0);
  REQUIRE(pthread_join(worker, NULL) == 0);
  deferred = 0;
  puts("free-window waited=1 resumed=1");
}

static uint64_t reserved(void) {
  uint64_t value;
  CHECK(cuMemPoolGetAttribute(pool, CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &value));
  return value;
}

/* Only the fixture owns this pool. Do not use this as a process-wide snapshot. */
size_t probe_pool_reserved(void) {
  return pool ? reserved() : 0;
}

/* The fixture joins the only mutator before post-sampling. Never query a
 * destroyed handle. Faults affect only the second pool after the trim. */
int probe_pool_snapshot(size_t values[2], unsigned *epoch) {
  ++reads;
  *epoch = generation;
  values[0] = reserved();
  if (hits && missing) {
    --missing;
    return 0;
  }
  uint64_t value = 0;
  if (other_pool)
    CHECK(cuMemPoolGetAttribute(other_pool, CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &value));
  values[1] = value;
  if (hits && unstable) {
    --unstable;
    values[1] += MIB;
  }
  return 1;
}

static int race, blocked, joined, retire_miss, live;
static CUdeviceptr outstanding;
static int early, pending;
static size_t retired_bytes;
static int retire_events;
static int tail, busy, fault, capture, wrong, resolved, retry_event;
static CUstream held_stream;
static int queries, calibrated, already, shift, sample_miss;
static size_t confirmed, raw_budget;
static int keep_idle, usage_missing, failures, trim_reads;
static size_t trimmed;

int probe_usage_missing(void) {
  if (trim_reads && ++trim_reads == 3) return 1;
  if (!usage_missing || !hits) return 0;
  ++failures;
  return 1;
}

void probe_trimmed(size_t bytes) {
  REQUIRE(!trimmed);
  trimmed = bytes;
  printf("trimmed budget=%zu\n", bytes);
}

void probe_raw_budget(size_t bytes) {
  REQUIRE(!raw_budget);
  raw_budget = bytes;
  printf("fallback bytes=%zu\n", bytes);
}
static int equal_free, released_equal, equal_active;
static pthread_t equal_worker;
static sem_t native_done, publish_free;
static CUdeviceptr unrelated;

void probe_free_returned(CUdeviceptr ptr) {
  if (!equal_active || ptr != unrelated) return;
  REQUIRE(!sem_post(&native_done));
  REQUIRE(!sem_wait(&publish_free));
}

static void *free_unrelated(void *unused) {
  (void)unused;
  CHECK(cuCtxSetCurrent(first));
  CHECK(cuMemFree(unrelated));
  CHECK(cuCtxSetCurrent(NULL));
  return NULL;
}

void probe_sync_window(void) {
  if (!equal_free) return;
  REQUIRE(!released_equal && unrelated);
  if (equal_active) REQUIRE(!sem_init(&native_done, 0, 0) && !sem_init(&publish_free, 0, 0));
  REQUIRE(!pthread_create(&equal_worker, NULL, free_unrelated, NULL));
  if (equal_active) REQUIRE(!sem_wait(&native_done));
  else REQUIRE(!pthread_join(equal_worker, NULL));
  released_equal = 1;
}

void probe_calibrated(size_t bytes) {
  REQUIRE(++calibrated == 1);
  confirmed = bytes;
  printf("calibration estimate=%zu confirmed=%zu\n", learned, bytes);
}
int probe_query_fault(void) {
  ++queries;
  return fault;
}
static sem_t started, resume;
static CUresult (*recheck)(int);

void probe_register_check(CUresult (*check)(int)) {
  REQUIRE(!recheck);
  recheck = check;
}

static void CUDA_CB hold(void *unused) {
  (void)unused;
  if (sem_post(&started) || sem_wait(&resume)) abort();
}

static void block_stream(void) {
  CHECK(cuLaunchHostFunc(held_stream, hold, NULL));
  REQUIRE(!sem_wait(&started));
}

static void check_release(void) {
  REQUIRE(recheck && retire_events == 1 && retired_bytes == SIZE / 2);
  CUstream stream = NULL;
  if (capture) {
    CHECK(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
    CHECK(cuStreamBeginCapture(stream, CU_STREAM_CAPTURE_MODE_GLOBAL));
  }
  if (wrong) CHECK(cuCtxSetCurrent(first));
  CUresult r = recheck(fault);
  if (wrong) CHECK(cuCtxSetCurrent(peer));
  if (capture) {
    CUgraph graph;
    CHECK(cuStreamEndCapture(stream, &graph));
    CHECK(cuGraphDestroy(graph));
    CHECK(cuStreamDestroy(stream));
  }
  if (tail || busy) {
    REQUIRE(cuStreamQuery(held_stream) == CUDA_ERROR_NOT_READY);
    REQUIRE(!sem_post(&resume));
  }
  printf("events result=%d tail=%d busy=%d fault=%d capture=%d wrong=%d\n",
         r, tail, busy, fault, capture, wrong);
  if (wrong) REQUIRE(r == CUDA_ERROR_INVALID_CONTEXT);
  else if (capture) REQUIRE(r == CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED);
  else if (fault) REQUIRE(r == CUDA_ERROR_UNKNOWN);
  else if (busy) REQUIRE(r == CUDA_ERROR_NOT_READY);
  else if (tail) REQUIRE(r == CUDA_SUCCESS);
  else REQUIRE(r == CUDA_SUCCESS || r == CUDA_ERROR_NOT_READY);
  if (r != CUDA_SUCCESS) REQUIRE(retire_events == 1 && retired_bytes == SIZE / 2);
  if (retry_event) {
    /* Controlled recovery only. Poll readiness without synchronizing the stream. */
    for (int i = 0; i < 1000; ++i) {
      r = recheck(0);
      if (r != CUDA_ERROR_NOT_READY) break;
      usleep(100);
    }
    REQUIRE(r == CUDA_SUCCESS);
  }
  resolved = r == CUDA_SUCCESS;
  if (resolved) REQUIRE(recheck(0) == CUDA_ERROR_NOT_FOUND);
}

void probe_retired_state(size_t bytes) {
  ++retire_events;
  retired_bytes = bytes;
}

int probe_retire_fault(void) {
  return retire_miss;
}
static pthread_t destroyer;

static void *destroy_during_read(void *unused) {
  (void)unused;
  CHECK(cuCtxSetCurrent(peer));
  CHECK(cuMemPoolDestroy(other_pool));
  CHECK(cuCtxSetCurrent(NULL));
  return NULL;
}

/* Start after handle enumeration, before the first attribute query. */
void probe_pool_event(int event) {
  if (!race || !hits || joined) return;
  if (event == 0) {
    REQUIRE(pthread_create(&destroyer, NULL, destroy_during_read, NULL) == 0);
    REQUIRE(pthread_mutex_lock(&state) == 0);
    while (!blocked) REQUIRE(pthread_cond_wait(&entered, &state) == 0);
    REQUIRE(pthread_mutex_unlock(&state) == 0);
  } else if (event == 1) {
    REQUIRE(pthread_mutex_lock(&state) == 0);
    blocked = 1;
    REQUIRE(pthread_cond_signal(&entered) == 0);
    REQUIRE(pthread_mutex_unlock(&state) == 0);
  } else {
    REQUIRE(pthread_join(destroyer, NULL) == 0);
    other_pool = NULL;
    joined = 1;
  }
}

/* Observe the hook's own enumeration. No handles are supplied here. */
int probe_pool_fault(size_t values[2]) {
  ++reads;
  if (!hits) REQUIRE(values[0] == SIZE / 2 && values[1] == SIZE / 2);
  else if (keep_idle) REQUIRE(values[0] + values[1] == SIZE / 2);
  else REQUIRE(!values[0] && !values[1]);
  if (hits && missing) {
    --missing;
    return 0;
  }
  if (hits && unstable) {
    --unstable;
    values[1] += MIB;
  }
  return 1;
}

void probe_learned(size_t bytes) {
  ++recorded;
  learned = bytes;
}

static size_t peer_request;
static CUresult peer_result;

static void *release_peer(void *unused) {
  (void)unused;
  CHECK(cuCtxSetCurrent(peer));
  if (peer_request) {
    peer_result = cuMemAlloc(&external, peer_request);
    CHECK(cuCtxSetCurrent(NULL));
    return NULL;
  }
  if (delayed_async) {
    REQUIRE(cuStreamQuery(held_stream) == CUDA_ERROR_NOT_READY);
    REQUIRE(!sem_post(&resume));
    CHECK(cuStreamSynchronize(held_stream));
    REQUIRE(reserved() == 0);
    CHECK(cuStreamDestroy(held_stream));
    REQUIRE(!sem_destroy(&started) && !sem_destroy(&resume));
    held_stream = NULL;
  } else if (late_pool) {
    REQUIRE(reserved() == release_bytes);
    if (late_pool > 1) {
      CUresult ready;
      do {
        ready = late_event ? cuEventQuery(late_event) : cuStreamQuery(NULL);
      } while (ready == CUDA_ERROR_NOT_READY);
      REQUIRE(ready == CUDA_SUCCESS);
      REQUIRE(reserved() == release_bytes);
    }
    printf("threshold before_sync=%zu\n", reserved());
    if (late_pool == 2) CHECK(cuStreamSynchronize(NULL));
    else if (late_pool == 3) CHECK(cuEventSynchronize(late_event));
    else CHECK(cuCtxSynchronize());
    printf("threshold after_sync=%zu\n", reserved());
    REQUIRE(reserved() == 0);
    if (late_event) CHECK(cuEventDestroy(late_event));
  } else if (pool) {
    REQUIRE(reserved() == (dual ? SIZE / 2 : release_bytes));
    if (dual) {
      uint64_t value;
      CHECK(cuMemPoolGetAttribute(other_pool, CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &value));
      REQUIRE(value == SIZE / 2);
      if (live) {
        CHECK(cuMemPoolGetAttribute(other_pool, CU_MEMPOOL_ATTR_USED_MEM_CURRENT, &value));
        REQUIRE(value == SIZE / 2);
      }
      if (!destroy_peer && !keep_idle) {
        CHECK(cuMemPoolTrimTo(other_pool, 0));
        CHECK(cuMemPoolGetAttribute(other_pool, CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &value));
        REQUIRE(value == 0);
      }
      if (destroy_peer || retire_empty) {
        CHECK(cuMemPoolDestroy(other_pool));
        other_pool = NULL;
        if (early || pending) {
          CHECK(cuMemsetD8(outstanding, 9, SIZE / 2));
          if (busy || tail) {
            CHECK(cuCtxSynchronize());
            CHECK(cuStreamCreate(&held_stream, CU_STREAM_NON_BLOCKING));
            REQUIRE(!sem_init(&started, 0, 0) && !sem_init(&resume, 0, 0));
            if (busy) block_stream();
          }
          CHECK(cuMemFreeAsync(outstanding, held_stream));
          if (already) CHECK(cuStreamSynchronize(NULL));
          if (tail) block_stream();
          if (early) CHECK(cuCtxSynchronize());
        }
        /* Only the exclusive fixture can prove an empty pool stayed empty. */
        if (destroy_peer) ++generation;
      }
    }
    CHECK(cuMemPoolTrimTo(pool, 0));
    REQUIRE(reserved() == 0);
    if (pending && getenv("PROBE_EVENTS")) check_release();
  } else {
    CHECK(cuMemFree(external));
  }
  CHECK(cuCtxSetCurrent(NULL));
  return NULL;
}

/* Reverse order: the releasing thread owns the gate before the lookup.
 * Invalid interior pointers exercise native errors without freeing the owner. */
static int reverse, owner_ready, lookup_waiting, release_done;
static CUresult invalid_result;
static _Thread_local int gate_owner;
static int nested_calls;

int probe_reverse_free_begin(CUdeviceptr ptr) {
  if (!reverse || (ptr != external && ptr != external + 1)) return 0;
  if (gate_owner) {
    ++nested_calls;
    return 0;
  }
  REQUIRE(pthread_mutex_lock(&sample) == 0);
  gate_owner = 1;
  if (ptr == external) {
    REQUIRE(pthread_mutex_lock(&state) == 0);
    owner_ready = 1;
    REQUIRE(pthread_cond_signal(&entered) == 0);
    while (!lookup_waiting) REQUIRE(pthread_cond_wait(&entered, &state) == 0);
    REQUIRE(pthread_mutex_unlock(&state) == 0);
    REQUIRE(cuMemFree(external + 1) == invalid_result);
    REQUIRE(nested_calls == 1);
  }
  return 1;
}

void probe_reverse_free_end(CUdeviceptr ptr, CUresult ret) {
  REQUIRE(gate_owner);
  if (ptr == external) {
    REQUIRE(ret == CUDA_SUCCESS);
    release_done = 1;
  } else {
    REQUIRE(ret == invalid_result);
  }
  gate_owner = 0;
  REQUIRE(pthread_mutex_unlock(&sample) == 0);
}

void probe_reverse_before_sample(void) {
  if (!reverse || !armed) return;
  armed = 0;
  REQUIRE(pthread_create(&worker, NULL, release_peer, NULL) == 0);
  REQUIRE(pthread_mutex_lock(&state) == 0);
  while (!owner_ready) REQUIRE(pthread_cond_wait(&entered, &state) == 0);
  REQUIRE(pthread_mutex_trylock(&sample) == EBUSY);
  lookup_waiting = 1;
  REQUIRE(pthread_cond_signal(&entered) == 0);
  REQUIRE(pthread_mutex_unlock(&state) == 0);
  REQUIRE(pthread_mutex_lock(&sample) == 0);
  REQUIRE(release_done);
  REQUIRE(pthread_mutex_unlock(&sample) == 0);
  REQUIRE(pthread_join(worker, NULL) == 0);
  ++hits;
  printf("reverse waited=1 released=1 nested=%d invalid=%d\n", nested_calls, invalid_result);
}

/* The candidate reports contention (1), ownership (2), nesting (3),
 * and completion (4). Only the hook may change the candidate lock. */
static int full_window, free_first, tracking, sampled, freed, nested;

void probe_gate_event(int sampling, int event) {
  if (!tracking) return;
  if (event == 3) {
    REQUIRE(!sampling && free_first);
    ++nested;
    return;
  }
  REQUIRE(pthread_mutex_lock(&state) == 0);
  if (event == 1) {
    REQUIRE(sampling == free_first && !waiting);
    waiting = 1;
    REQUIRE(pthread_cond_signal(&entered) == 0);
  } else if (event == 2 && !sampling && free_first) {
    owner_ready = 1;
    REQUIRE(pthread_cond_signal(&entered) == 0);
    while (!waiting) REQUIRE(pthread_cond_wait(&entered, &state) == 0);
  } else if (event == 2 && sampling == free_first) {
    REQUIRE(waiting && (sampling ? freed : sampled));
  } else if (event == 4) {
    if (sampling) sampled = 1;
    else freed = 1;
  }
  REQUIRE(pthread_mutex_unlock(&state) == 0);
  if (event == 2 && !sampling && free_first) {
    REQUIRE(cuMemFree(external + 1) == CUDA_ERROR_INVALID_VALUE);
    REQUIRE(nested == 1);
  }
}

static void start_gate_peer(void) {
  armed = 0;
  REQUIRE(pthread_create(&worker, NULL, release_peer, NULL) == 0);
  REQUIRE(pthread_mutex_lock(&state) == 0);
  while (!(free_first ? owner_ready : waiting))
    REQUIRE(pthread_cond_wait(&entered, &state) == 0);
  REQUIRE(pthread_mutex_unlock(&state) == 0);
  ++hits;
}

static size_t lag_bytes;
static int both_lag, device_lag_reads;
static int blocked_lookup, gate_hits;

void probe_before_lookup(void) {
  if (lag_bytes && blocked_lookup == 1) {
    REQUIRE(cuStreamQuery(held_stream) == CUDA_ERROR_NOT_READY);
    REQUIRE(!sem_post(&resume));
    ++gate_hits;
  }
}

void probe_device_lag(uint64_t *used) {
  if (!both_lag || !lag_bytes) return;
  ++device_lag_reads;
  REQUIRE(*used >= lag_bytes);
  *used -= lag_bytes;
}
static int lag_reads, lag_once;

void probe_lag(size_t *used) {
  if (!lag_bytes) return;
  ++lag_reads;
  if (lag_once && lag_reads > 1) return;
  REQUIRE(*used >= lag_bytes);
  *used -= lag_bytes;
}

/* Called after the native lookup, before library_call_finish samples usage. */
void probe_global_window(void) {
  if (lag_bytes && blocked_lookup == 2) {
    block_stream();
    ++gate_hits;
  }
  if (tracking && armed) {
    start_gate_peer();
    return;
  }
  if (!armed) return;
  armed = 0;
  REQUIRE(pthread_create(&worker, NULL, release_peer, NULL) == 0);
  if (deferred) {
    REQUIRE(pthread_mutex_lock(&state) == 0);
    while (!waiting) REQUIRE(pthread_cond_wait(&entered, &state) == 0);
    REQUIRE(pthread_mutex_unlock(&state) == 0);
  } else {
    REQUIRE(pthread_join(worker, NULL) == 0);
  }
  ++hits;
}

static size_t available(void) {
  size_t free_bytes, total;
  CHECK(cuMemGetInfo(&free_bytes, &total));
  REQUIRE(total == 1024 * MIB);
  return free_bytes;
}

/* Exported to the optional experiment in the disposable hook build. */
int probe_lazy_loading(void) {
  CUmoduleLoadingMode mode;
  return cuModuleGetLoadingMode(&mode) == CUDA_SUCCESS &&
         mode == CU_MODULE_LAZY_LOADING;
}

/* In EAGER mode the library backs both contexts, a module only its
 * current one. Trim the peer pool after CUDA returns, before admission. */
static int eager_overlap(int library, int partial, int allocate) {
  CUdevice dev;
  CHECK(cuInit(0));
  CHECK(cuDeviceGet(&dev, 0));
  CHECK(cuCtxCreate_v2(&first, 0, dev));
  CHECK(cuCtxCreate_v2(&peer, 0, dev));
  CUmoduleLoadingMode mode;
  CHECK(cuModuleGetLoadingMode(&mode));
  REQUIRE(mode == CU_MODULE_EAGER_LOADING);
  if (allocate) {
    size_t growth = library ? 2 * SIZE : SIZE;
    CHECK(cuCtxSetCurrent(first));
    size_t initial = available();
    size_t target = growth + (partial ? 64 : 160) * MIB;
    REQUIRE(initial > target);
    CUdeviceptr filler;
    const size_t grain = 2 * MIB;
    size_t fill = (initial - target) / grain * grain;
    CHECK(cuMemAlloc(&filler, fill));
    size_t room = available();
    REQUIRE(room == initial - fill);
    CUmodule mod = NULL;
    CUlibrary lib = NULL;
    peer_request = SIZE;
    peer_result = CUDA_ERROR_UNKNOWN;
    armed = 1;
    if (library) CHECK(cuLibraryLoadData(&lib, image, NULL, NULL, 0, NULL, NULL, 0));
    else CHECK(cuModuleLoadData(&mod, image));
    CUcontext current;
    CHECK(cuCtxGetCurrent(&current));
    REQUIRE(current == first && hits == 1 && !armed);
    REQUIRE(peer_result == (partial ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS));
    size_t charged = partial ? 0 : peer_request;
    REQUIRE(available() == room - growth - charged);
    if (library) CHECK(cuLibraryUnload(lib));
    else CHECK(cuModuleUnload(mod));
    REQUIRE(available() == room - charged);
    CHECK(cuCtxSetCurrent(peer));
    if (partial) CHECK(cuMemAlloc(&external, peer_request));
    REQUIRE(available() == room - peer_request);
    CHECK(cuMemFree(external));
    CHECK(cuCtxSetCurrent(first));
    CHECK(cuMemFree(filler));
    REQUIRE(available() == initial);
    CHECK(cuCtxDestroy(peer));
    CHECK(cuCtxDestroy(first));
    return 0;
  }
  CUmemPoolProps props = {0};
  props.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
  props.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  props.location.id = dev;
  CHECK(cuMemPoolCreate(&pool, &props));
  uint64_t threshold = UINT64_MAX;
  CHECK(cuMemPoolSetAttribute(pool, CU_MEMPOOL_ATTR_RELEASE_THRESHOLD, &threshold));
  size_t growth = library ? 2 * SIZE : SIZE;
  release_bytes = partial ? growth - 96 * MIB : growth;
  CHECK(cuMemAllocFromPoolAsync(&external, release_bytes, pool, NULL));
  CHECK(cuMemFreeAsync(external, NULL));
  CHECK(cuCtxSynchronize());
  REQUIRE(reserved() == release_bytes);
  CHECK(cuCtxSetCurrent(first));
  CUdeviceptr filler;
  size_t initial = available();
  REQUIRE(initial > 64 * MIB);
  CHECK(cuMemAlloc(&filler, initial - 64 * MIB));
  size_t room = available();
  REQUIRE(room > 48 * MIB && room < 80 * MIB);
  CUmodule mod = NULL;
  CUlibrary lib = NULL;
  armed = 1;
  CUresult ret = library ? cuLibraryLoadData(&lib, image, NULL, NULL, 0, NULL, NULL, 0) :
                           cuModuleLoadData(&mod, image);
  CUcontext current;
  CHECK(cuCtxGetCurrent(&current));
  size_t after = available();
  printf("eager library=%d partial=%d room=%zu after=%zu result=%d hits=%d\n",
         library, partial, room, after, ret, hits);
  REQUIRE(current == first && hits == 1 && !armed);
  REQUIRE(ret == (partial ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS));
  if (partial) {
    REQUIRE(!lib && !mod && after == room + release_bytes);
    CHECK(cuMemFree(filler));
    if (library) CHECK(cuLibraryLoadData(&lib, image, NULL, NULL, 0, NULL, NULL, 0));
    else CHECK(cuModuleLoadData(&mod, image));
  } else REQUIRE(after == room);
  if (library) CHECK(cuLibraryUnload(lib));
  else CHECK(cuModuleUnload(mod));
  if (!partial) CHECK(cuMemFree(filler));
  REQUIRE(available() == initial + release_bytes);
  CHECK(cuCtxSetCurrent(peer));
  CHECK(cuMemPoolDestroy(pool));
  CHECK(cuCtxDestroy(peer));
  CHECK(cuCtxDestroy(first));
  return 0;
}

int main(int argc, char **argv) {
  REQUIRE(argc == 2);
  setbuf(stdout, NULL);
  alarm(45);
  if (!strncmp(argv[1], "load-", 5))
    return eager_overlap(strstr(argv[1], "library") != NULL, strstr(argv[1], "partial") != NULL,
                         strstr(argv[1], "alloc") != NULL);
  int eager = !strcmp(argv[1], "eager");
  int inspect = !strcmp(argv[1], "inspect");
  early = !strcmp(argv[1], "dual-early");
  retry_event = strstr(argv[1], "-retry") && strcmp(argv[1], "dual-retry");
  tail = !strcmp(argv[1], "dual-tail");
  int automatic = getenv("PROBE_AUTO") != NULL;
  int transition = !strcmp(argv[1], "dual-transition");
  int roomy = transition || !strcmp(argv[1], "dual-headroom") || !strcmp(argv[1], "dual-busy-room");
  equal_active = !strcmp(argv[1], "dual-equal-active");
  equal_free = equal_active || !strcmp(argv[1], "dual-equal-free");
  already = equal_free || !strcmp(argv[1], "dual-already");
  shift = !strcmp(argv[1], "dual-shift");
  sample_miss = !strcmp(argv[1], "dual-sample-miss");
  busy = transition || shift || sample_miss || !strcmp(argv[1], "dual-busy-room") || !strcmp(argv[1], "dual-busy") || !strcmp(argv[1], "dual-busy-retry");
  fault = already || !strcmp(argv[1], "dual-error") || !strcmp(argv[1], "dual-error-retry");
  capture = !strcmp(argv[1], "dual-capture") || !strcmp(argv[1], "dual-capture-retry");
  wrong = !strcmp(argv[1], "dual-wrong") || !strcmp(argv[1], "dual-wrong-retry");
  pending = roomy || tail || busy || fault || capture || wrong || !strcmp(argv[1], "dual-pending");
  int rechecking = getenv("PROBE_RECHECK") != NULL;
  usage_missing = !strcmp(argv[1], "dual-usage-miss");
  int raw = getenv("PROBE_RAW") != NULL;
  int trim_miss = !strcmp(argv[1], "dual-trim-miss");
  int offline = trim_miss || !strcmp(argv[1], "dual-held-offline") || !strcmp(argv[1], "dual-tight-offline");
  keep_idle = offline || !strcmp(argv[1], "dual-held-room") || !strcmp(argv[1], "dual-held-tight");
  roomy |= !strcmp(argv[1], "dual-held-offline") || !strcmp(argv[1], "dual-held-room") || !strcmp(argv[1], "dual-miss-room") ||
           !strcmp(argv[1], "dual-destroy-room") || !strcmp(argv[1], "dual-persistent-room");
  live = early || pending || !strcmp(argv[1], "dual-live");
  destroy_peer = live || !strcmp(argv[1], "dual-destroy-room") || !strcmp(argv[1], "dual-destroy");
  retire_miss = !strcmp(argv[1], "dual-miss-room") || !strcmp(argv[1], "dual-retire-miss");
  retire_empty = retire_miss || !strcmp(argv[1], "dual-empty");
  int persistent = keep_idle || !strcmp(argv[1], "dual-persistent-room") || !strcmp(argv[1], "dual-persistent");
  int lost = !strcmp(argv[1], "dual-lost");
  int retry_read = !strcmp(argv[1], "dual-retry");
  int drift = !strcmp(argv[1], "dual-drift");
  race = !strcmp(argv[1], "dual-race");
  dual = usage_missing || persistent || race || retire_empty || destroy_peer || lost || retry_read || drift || !strcmp(argv[1], "dual-trim");
  missing = offline ? 100 : persistent ? 4 : lost ? 3 : retry_read;
  unstable = drift;
  int event_query = !strcmp(argv[1], "event-query");
  int event_sync = !strcmp(argv[1], "event-sync");
  int retire_named = !strcmp(argv[1], "retire-stream");
  int retire_default = !strcmp(argv[1], "retire-context");
  int query_only = !strcmp(argv[1], "query-only") || event_query || event_sync ||
                   retire_named || retire_default;
  delayed_async = !strcmp(argv[1], "async") || !strcmp(argv[1], "multi-async");
  late_pool = !strcmp(argv[1], "late-pool") || !strcmp(argv[1], "multi-late-pool");
  if (!strcmp(argv[1], "late-stream")) late_pool = 2;
  if (!strcmp(argv[1], "late-event")) late_pool = 3;
  both_lag = !strncmp(argv[1], "both-lag-", 9);
  blocked_lookup = !strcmp(argv[1], "both-lag-blocked");
  if (!strcmp(argv[1], "both-lag-tail")) blocked_lookup = 2;
  int combined = dual || !strcmp(argv[1], "both-lag-multi") ||
                 !strcmp(argv[1], "multi-async") || !strcmp(argv[1], "multi-late-pool") ||
                 !strcmp(argv[1], "multi-control") || !strcmp(argv[1], "multi-release") ||
                 !strcmp(argv[1], "multi-trim") || !strcmp(argv[1], "multi-partial");
  int multi = combined || !strcmp(argv[1], "multi");
  int size_only = !strcmp(argv[1], "size-only");
  int pointer_only = !strcmp(argv[1], "pointer-only");
  int fresh = !strcmp(argv[1], "fresh") || size_only;
  int partial = !strcmp(argv[1], "partial") || !strcmp(argv[1], "multi-partial");
  int trim = late_pool || delayed_async || dual || !strcmp(argv[1], "trim") || !strcmp(argv[1], "multi-trim") || partial || pointer_only;
  release_bytes = partial ? 96 * MIB : SIZE;
  int release = !strcmp(argv[1], "release") || !strcmp(argv[1], "multi-release");
  lag_once = !strcmp(argv[1], "lag-once");
  int lag_partial = !strcmp(argv[1], "lag-partial");
  int lag = both_lag || lag_once || lag_partial || !strcmp(argv[1], "lag-zero");
  REQUIRE(inspect || eager || multi || fresh || trim || release || query_only || lag || !strcmp(argv[1], "learned"));
  CUdevice dev;
  CUcontext second;
  CUmoduleLoadingMode mode;
  CHECK(cuInit(0));
  CHECK(cuDeviceGet(&dev, 0));
  CHECK(cuCtxCreate_v2(&first, 0, dev));
  CHECK(cuCtxCreate_v2(&second, 0, dev));
  CHECK(cuModuleGetLoadingMode(&mode));
  if (!inspect) REQUIRE(mode == (eager ? CU_MODULE_EAGER_LOADING : CU_MODULE_LAZY_LOADING));
  if (retire_named || retire_default) {
    resume_ctx = retire_ctx = second;
    if (retire_named) CHECK(cuStreamCreate(&retire_stream, CU_STREAM_NON_BLOCKING));
    else CHECK(cuCtxCreate_v2(&retire_ctx, 0, dev));
    CHECK(cuMemAllocAsync(&external, SIZE / 2, retire_stream));
    retire_window = 1;
    CHECK(cuMemFreeAsync(external, retire_stream));
    REQUIRE(!retire_window);
    if (retire_named) CHECK(cuCtxSynchronize());
    roomy = 1;
  } else if (query_only) {
    CUstream stream;
    CHECK(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
    CHECK(cuMemAllocAsync(&external, SIZE / 2, stream));
    CHECK(cuMemFreeAsync(external, stream));
    CUevent event = NULL;
    if (event_query || event_sync) {
      CHECK(cuEventCreate(&event, CU_EVENT_DISABLE_TIMING));
      CHECK(cuEventRecord(event, stream));
    }
    CUresult status;
    do {
      status = event_sync ? cuEventSynchronize(event) :
               event_query ? cuEventQuery(event) : cuStreamQuery(stream);
      if (status == CUDA_ERROR_NOT_READY) usleep(100);
    } while (status == CUDA_ERROR_NOT_READY);
    REQUIRE(status == CUDA_SUCCESS);
    if (event) CHECK(cuEventDestroy(event));
    CHECK(cuStreamDestroy(stream));
    roomy = 1;
  }
  if (trim || release) {
    CHECK(cuCtxCreate_v2(&peer, 0, dev));
    if (trim) {
      CUmemPoolProps props = {0};
      props.allocType = CU_MEM_ALLOCATION_TYPE_PINNED;
      props.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
      props.location.id = dev;
      CHECK(cuMemPoolCreate(&pool, &props));
      uint64_t threshold = UINT64_MAX;
      CHECK(cuMemPoolSetAttribute(pool, CU_MEMPOOL_ATTR_RELEASE_THRESHOLD, &threshold));
      if (dual) {
        CHECK(cuMemPoolCreate(&other_pool, &props));
        CHECK(cuMemPoolSetAttribute(other_pool, CU_MEMPOOL_ATTR_RELEASE_THRESHOLD, &threshold));
        CHECK(cuMemAllocFromPoolAsync(&external, SIZE / 2, other_pool, NULL));
        if (live) outstanding = external;
        else CHECK(cuMemFreeAsync(external, NULL));
      }
      CHECK(cuMemAllocFromPoolAsync(&external, dual ? SIZE / 2 : release_bytes, pool, NULL));
      if (delayed_async) {
        CHECK(cuCtxSynchronize());
        threshold = 0;
        CHECK(cuMemPoolSetAttribute(pool, CU_MEMPOOL_ATTR_RELEASE_THRESHOLD, &threshold));
        CHECK(cuStreamCreate(&held_stream, CU_STREAM_NON_BLOCKING));
        REQUIRE(!sem_init(&started, 0, 0) && !sem_init(&resume, 0, 0));
        block_stream();
        CHECK(cuMemFreeAsync(external, held_stream));
      } else {
        CHECK(cuMemFreeAsync(external, NULL));
        CHECK(cuCtxSynchronize());
      }
      REQUIRE(reserved() == (dual ? SIZE / 2 : release_bytes));
      if (late_pool) {
        threshold = 0;
        CHECK(cuMemPoolSetAttribute(pool, CU_MEMPOOL_ATTR_RELEASE_THRESHOLD, &threshold));
        if (late_pool == 3) {
          CHECK(cuEventCreate(&late_event, CU_EVENT_DISABLE_TIMING));
          CHECK(cuEventRecord(late_event, NULL));
        }
        REQUIRE(reserved() == release_bytes);
      }
    } else CHECK(cuMemAlloc(&external, SIZE));
  }
  if (release && getenv("PROBE_RELEASE_FIRST")) {
    invalid_result = cuMemFree(external + 1);
    REQUIRE(invalid_result == CUDA_ERROR_INVALID_VALUE);
    reverse = 1;
    REQUIRE(cuMemFree(external + 1) == invalid_result);
    REQUIRE(pthread_mutex_trylock(&sample) == 0);
    REQUIRE(pthread_mutex_unlock(&sample) == 0);
    CHECK(cuMemsetD8(external, 7, SIZE));
    CHECK(cuCtxSynchronize());
  }
  full_window = release && getenv("PROBE_FULL_WINDOW") != NULL;
  free_first = full_window && getenv("PROBE_FREE_FIRST") != NULL;
  if (full_window) {
    REQUIRE(cuMemFree(external + 1) == CUDA_ERROR_INVALID_VALUE);
    CHECK(cuMemsetD8(external, 7, SIZE));
    CHECK(cuCtxSynchronize());
  }
  CHECK(cuCtxSetCurrent(first));
  if (equal_free) CHECK(cuMemAlloc(&unrelated, SIZE / 2));
  CUlibrary lib;
  char multi_image[sizeof(image) + 96];
  int count = snprintf(multi_image, sizeof(multi_image),
                       "%s.visible .global .align 16 .b8 second_payload[67108864];\n", image);
  REQUIRE(count > 0 && (size_t)count < sizeof(multi_image));
  size_t before_load = available();
  CHECK(cuLibraryLoadData(&lib, multi ? multi_image : image, NULL, NULL, 0, NULL, NULL, 0));
  if (inspect) {
    size_t loaded = available();
    CUdeviceptr ptr;
    size_t length = 0;
    CHECK(cuLibraryGetGlobal(&ptr, &length, lib, "payload"));
    REQUIRE(ptr && length == SIZE);
    CHECK(cuMemsetD8(ptr, 17, SIZE));
    CHECK(cuCtxSynchronize());
    size_t first_used = available();
    CHECK(cuCtxSetCurrent(second));
    CHECK(cuLibraryGetGlobal(&ptr, &length, lib, "payload"));
    REQUIRE(ptr && length == SIZE);
    CHECK(cuMemsetD8(ptr, 29, SIZE));
    CHECK(cuCtxSynchronize());
    size_t second_used = available();
    CHECK(cuLibraryUnload(lib));
    CHECK(cuCtxSynchronize());
    size_t restored = available();
    printf("residency mode=%d load=%lld first=%lld second=%lld restored=%lld\n",
           (int)mode, (long long)before_load - (long long)loaded,
           (long long)loaded - (long long)first_used,
           (long long)first_used - (long long)second_used,
           (long long)before_load - (long long)restored);
    REQUIRE(restored + 8 * MIB >= before_load);
    CHECK(cuCtxDestroy(second));
    CHECK(cuCtxDestroy(first));
    return 0;
  }
  CUdeviceptr a = 0, b = 0, filler;
  size_t bytes = 0;
  size_t initial = 0;
  if (!fresh) {
    initial = available();
    armed = trim || release;
    tracking = full_window;
    if (free_first) start_gate_peer();
    if (lag) lag_bytes = lag_partial ? 96 * MIB : SIZE;
    if (both_lag && combined) lag_bytes = 64 * MIB;
    if (!strcmp(argv[1], "both-lag-partial")) lag_bytes = 96 * MIB;
    if (blocked_lookup) {
      CHECK(cuStreamCreate(&held_stream, CU_STREAM_NON_BLOCKING));
      REQUIRE(!sem_init(&started, 0, 0) && !sem_init(&resume, 0, 0));
      if (blocked_lookup == 1) block_stream();
    }
    CHECK(cuLibraryGetGlobal(&a, pointer_only ? NULL : &bytes, lib, "payload"));
    if (blocked_lookup) {
      REQUIRE(gate_hits == 1);
      if (blocked_lookup == 2) {
        REQUIRE(cuStreamQuery(held_stream) == CUDA_ERROR_NOT_READY);
        REQUIRE(!sem_post(&resume));
      }
      CHECK(cuStreamSynchronize(held_stream));
      CHECK(cuStreamDestroy(held_stream));
      REQUIRE(!sem_destroy(&started) && !sem_destroy(&resume));
      held_stream = NULL;
    }
    if (lag) {
      lag_bytes = 0;
      REQUIRE(lag_reads > 0);
      if (both_lag) REQUIRE(device_lag_reads == 1);
      printf("lag case=%s reads=%d\n", argv[1], lag_reads);
    }
    if (automatic && pending) {
      CUcontext current;
      CHECK(cuCtxGetCurrent(&current));
      REQUIRE(current == first && queries == 1 && !recheck);
      resolved = retire_events == 2;
      if (busy || fault) REQUIRE(!resolved);
      if (tail) REQUIRE(resolved);
      if (held_stream) {
        REQUIRE(cuStreamQuery(held_stream) == CUDA_ERROR_NOT_READY);
        REQUIRE(!sem_post(&resume));
      }
    }
    if (tracking) {
      REQUIRE(pthread_join(worker, NULL) == 0);
      REQUIRE(waiting && sampled && freed && nested == free_first);
      tracking = 0;
      printf("gate free_first=%d sampled=1 freed=1 nested=%d\n", free_first, nested);
    }
    if (dual && getenv("PROBE_POOL_PAIR")) {
      int recovery = getenv("PROBE_RECOVERY") != NULL;
      int retire = getenv("PROBE_RETIRED") != NULL;
      int valid = !persistent && !retire_miss && !destroy_peer;
      if (!recovery && (race || lost || (retire_empty && getenv("PROBE_REGISTRY")))) valid = 0;
      if (live && retire) {
        REQUIRE(retire_events == (early || resolved ? 2 : 1));
        REQUIRE(retired_bytes == (early || resolved ? 0 : SIZE / 2));
        valid = !pending || resolved || automatic;
      }
      int expected_reads = (drift || race) ? 6 : (lost || retry_read || persistent) ? 5 : 4;
      if (recovery && lost) expected_reads = 7;
      if (recovery && persistent) expected_reads = 6;
      printf("pair reads=%d records=%d cost=%zu generation=%u\n", reads, recorded, learned, generation);
      if (usage_missing) {
        REQUIRE(failures == 5 && !raw_budget);
        expected_reads = 7;
        valid = 0;
      } else if (raw && !valid) {
        expected_reads += 2;
        REQUIRE(raw_budget == (offline ? 256 : 192) * MIB);
      } else REQUIRE(!raw_budget);
      if (race) REQUIRE(blocked && joined);
      REQUIRE(reads == expected_reads);
      REQUIRE(generation == (unsigned)destroy_peer);
      if (automatic && pending && !resolved) {
        REQUIRE(recorded == 1 && (learned == 192 * MIB || learned == 256 * MIB));
        if (busy) REQUIRE(learned == 256 * MIB);
      } else REQUIRE(recorded == valid && learned == (valid ? 192 * MIB : 0));
    }
    REQUIRE(a && (pointer_only || bytes == SIZE) && hits == (trim || release));
    CHECK(cuMemsetD8(a, 17, SIZE));
    CHECK(cuCtxSynchronize());
    size_t observed = available();
    if (reverse) {
      REQUIRE(release_done && nested_calls == 1);
      reverse = 0;
    }
    if (release && !multi) REQUIRE(initial == observed);
    if (multi) {
      CUdeviceptr extra;
      size_t extra_bytes;
      CHECK(cuLibraryGetGlobal(&extra, &extra_bytes, lib, "second_payload"));
      REQUIRE(extra && extra_bytes == 64 * MIB);
      size_t released = (trim || release) ? release_bytes : 0;
      if (resolved) REQUIRE(initial - observed == 64 * MIB);
      if (keep_idle) released -= SIZE / 2;
      if (live && !early) released -= SIZE / 2;
      if (pending) {
        REQUIRE(initial >= observed);
        REQUIRE(initial - observed == 64 * MIB || initial - observed == 128 * MIB);
      } else REQUIRE(initial >= observed && initial - observed == 192 * MIB - released);
      if (!pending) REQUIRE(available() == observed);
      printf("multi first_delta=%lld second_delta=%lld\n",
             (long long)initial - (long long)observed,
             (long long)observed - (long long)available());
    }
    printf("learn before=%zu after=%zu hits=%d\n", initial, observed, hits);
  }
  if (keep_idle) {
    CHECK(cuCtxSetCurrent(peer));
    size_t before_trim = available();
    CHECK(cuMemPoolTrimTo(pool, 0));
    REQUIRE(!trimmed && available() == before_trim);
    if (trim_miss) trim_reads = 1;
    CHECK(cuMemPoolTrimTo(other_pool, 0));
    REQUIRE(available() == before_trim + SIZE / 2);
    if (trim_miss) REQUIRE(trim_reads == 3);
    trim_reads = 0;
    REQUIRE(trimmed == (offline && rechecking && !trim_miss ? 192 * MIB : 0));
    CHECK(cuMemPoolTrimTo(other_pool, 0));
    REQUIRE(available() == before_trim + SIZE / 2);
    keep_idle = 0;
  }
  size_t prior_room = 0;
  if (transition) {
    CHECK(cuCtxSetCurrent(second));
    size_t before = available();
    REQUIRE(before > 224 * MIB && !calibrated && learned == 256 * MIB);
    CHECK(cuMemAlloc(&filler, before - 224 * MIB));
    prior_room = available();
    REQUIRE(prior_room > 192 * MIB && prior_room < 256 * MIB);
    b = 1;
    bytes = 1;
    REQUIRE(cuLibraryGetGlobal(&b, &bytes, lib, "payload") == CUDA_ERROR_OUT_OF_MEMORY);
    REQUIRE(!b && !bytes && available() == prior_room);
    CHECK(cuMemFree(filler));
    REQUIRE(available() == before);
  }
  if (live && !early) {
    CHECK(cuCtxSetCurrent(peer));
    if (pending) {
      if (!resolved && getenv("PROBE_RETIRED")) REQUIRE(retire_events == 1 && retired_bytes == SIZE / 2);
      CUdeviceptr noise = 0;
      if (shift) CHECK(cuMemAlloc(&noise, 16 * MIB));
      if (sample_miss) missing = 4;
      REQUIRE(!calibrated);
      CHECK(cuCtxSynchronize());
      if (equal_active) {
        REQUIRE(!sem_post(&publish_free));
        REQUIRE(!pthread_join(equal_worker, NULL));
        REQUIRE(!sem_destroy(&native_done) && !sem_destroy(&publish_free));
        equal_active = 0;
      }
      if (noise) CHECK(cuMemFree(noise));
      if (getenv("PROBE_CALIBRATE") && !resolved) {
        REQUIRE(calibrated == 1);
        if (equal_free) {
          REQUIRE(released_equal && learned == 192 * MIB);
          REQUIRE(confirmed == (getenv("PROBE_FREE_EPOCH") ? 0 : 128 * MIB));
        } else if (already) REQUIRE(learned == 192 * MIB && !confirmed);
        if (shift || sample_miss) REQUIRE(!confirmed);
        if (confirmed && !equal_free) REQUIRE(confirmed == 192 * MIB && learned == 256 * MIB);
        if (busy && roomy) REQUIRE(confirmed == 192 * MIB);
      }
      if (held_stream) {
        CHECK(cuStreamDestroy(held_stream));
        REQUIRE(!sem_destroy(&started) && !sem_destroy(&resume));
      }
      if (recheck) REQUIRE(recheck(0) == CUDA_ERROR_NOT_FOUND);
      REQUIRE(available() + (equal_free ? 0 : SIZE / 2) == initial);
    } else {
      size_t before_free = available();
      CHECK(cuMemsetD8(outstanding, 9, SIZE / 2));
      CHECK(cuMemFreeAsync(outstanding, NULL));
      CHECK(cuCtxSynchronize());
      REQUIRE(available() == before_free + SIZE / 2);
    }
    if (getenv("PROBE_RETIRED")) REQUIRE(retire_events == 2 && !retired_bytes);
  }
  CHECK(cuCtxSetCurrent(second));
  size_t free_bytes = available();
  size_t target = (roomy ? 224 : combined ? 160 : 64) * MIB;
  REQUIRE(free_bytes > target);
  CHECK(cuMemAlloc(&filler, free_bytes - target));
  size_t room = available();
  if (transition) REQUIRE(prior_room == room);
  if (roomy) REQUIRE(room > 192 * MIB && room < 256 * MIB);
  else REQUIRE(combined ? (room > SIZE && room < 192 * MIB) : (room > 0 && room < SIZE));
  b = 1;
  bytes = 1;
  CUresult result = cuLibraryGetGlobal(size_only ? NULL : &b, &bytes, lib, "payload");
  if (size_only) b = 0;
  REQUIRE(result == CUDA_SUCCESS || result == CUDA_ERROR_OUT_OF_MEMORY);
  if (eager) REQUIRE(result == CUDA_SUCCESS);
  if (result == CUDA_SUCCESS) {
    REQUIRE(bytes == SIZE);
    if (size_only) {
      printf("size-only room=%zu after-query=%zu\n", room, available());
      CHECK(cuLibraryGetGlobal(&b, &bytes, lib, "payload"));
    }
    REQUIRE(b && bytes == SIZE);
    if (combined) {
      CUdeviceptr extra;
      size_t length;
      CHECK(cuLibraryGetGlobal(&extra, &length, lib, "second_payload"));
      REQUIRE(extra && length == 64 * MIB);
      CHECK(cuMemsetD8(extra, 31, length));
    }
    CHECK(cuMemsetD8(b, 29, SIZE));
    CHECK(cuCtxSynchronize());
  } else REQUIRE(!b && !bytes);
  printf("case=%s room=%zu result=%d after=%zu\n", argv[1], room, result, available());
  if (query_only && result == CUDA_SUCCESS) REQUIRE(available() + SIZE == room);
  if (usage_missing) REQUIRE(result == (rechecking ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS));
  size_t budget = trimmed ? trimmed : raw_budget ? raw_budget : (confirmed ? confirmed : learned);
  if (!query_only && (roomy || raw_budget)) REQUIRE(result == (budget > room ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS));
  if (equal_free) REQUIRE(result == (getenv("PROBE_FREE_EPOCH") ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS));
  else if (!roomy && ((automatic && pending) || resolved)) REQUIRE(result == CUDA_ERROR_OUT_OF_MEMORY);
  if (result == CUDA_ERROR_OUT_OF_MEMORY) REQUIRE(available() == room);
  CHECK(cuMemFree(filler));
  if (usage_missing && rechecking) {
    CHECK(cuCtxSetCurrent(first));
    CHECK(cuCtxSynchronize());
    REQUIRE(!raw_budget);
    usage_missing = 0;
    CHECK(cuCtxSynchronize());
    REQUIRE(raw_budget == 192 * MIB);
    CHECK(cuCtxSetCurrent(second));
    CHECK(cuMemAlloc(&filler, free_bytes - target));
    REQUIRE(available() == room);
    b = 1;
    bytes = 1;
    REQUIRE(cuLibraryGetGlobal(&b, &bytes, lib, "payload") == CUDA_ERROR_OUT_OF_MEMORY);
    REQUIRE(!b && !bytes && available() == room);
    CHECK(cuMemFree(filler));
  }
  CUdeviceptr retry;
  CHECK(cuLibraryGetGlobal(&retry, &bytes, lib, "payload"));
  REQUIRE(retry && bytes == SIZE && (!b || retry == b));
  if (a) {
    unsigned char marker = 0;
    CHECK(cuCtxSetCurrent(first));
    CHECK(cuMemcpyDtoH(&marker, a, 1));
    REQUIRE(marker == 17);
  }
  CHECK(cuLibraryUnload(lib));
  CHECK(cuCtxSynchronize());
  size_t recovered = available();
  printf("recovery case=%s available=%zu\n", argv[1], recovered);
  REQUIRE(recovered + 8 * MIB >= free_bytes);
  if (other_pool) CHECK(cuMemPoolDestroy(other_pool));
  if (pool) CHECK(cuMemPoolDestroy(pool));
  if (peer) CHECK(cuCtxDestroy(peer));
  CHECK(cuCtxDestroy(second));
  CHECK(cuCtxDestroy(first));
  if (roomy) return result == CUDA_SUCCESS ? 0 : 3;
  if (eager) return 0;
  return result == CUDA_ERROR_OUT_OF_MEMORY ? 0 : 2;
}
