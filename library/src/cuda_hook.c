/*
 * Tencent is pleased to support the open source community by making TKEStack
 * available.
 *
 * Copyright (C) 2012-2019 Tencent. All Rights Reserved.
 * Copyright 2024-2026 coldzerofear
 * Modifications made for the vgpu-manager project by coldzerofear.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not
 * use this file except in compliance with the License. You may obtain a copy of
 * the License at
 *
 * https://opensource.org/licenses/Apache-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OF ANY KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations under the License.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <dirent.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>

#include "include/hook.h"
#include "include/cuda-helper.h"
#include "include/metrics.h"
#include "include/nvml-helper.h"
#include "include/sm_delta.h"
#include "include/capture_charge.h"
#include "include/sm_vk_charge.h"
#include "include/array_size.h"
#include "include/cgroup_match.h"
#include "include/slot_table.h"
#include "include/graph_pool_sim.h"
#include "include/orphan.h"

#define DEVICE_BATCH_SIZE        4

extern resource_data_t* g_vgpu_config;
extern device_util_t* g_device_util;
extern device_vmemory_t* g_device_vmem;

extern entry_t cuda_library_entry[];
extern entry_t nvml_library_entry[];



extern fp_dlsym real_dlsym;
extern void *lib_control;

extern int pid_exist(int pid);
extern int status_nspid_innermost(FILE *fp, int *pid);
extern int file_exist(const char *);
extern int device_pid_in_same_container(unsigned int pid);
extern int gpu_device_fd_in_process(unsigned int pid);
extern int get_container_pids_by_filepath(const char *file_path, int *pids, int *pids_size, int sort_pids);
extern int split_str(const char *line, char *key, size_t key_size, char *value, size_t value_size, char d);
extern int read_cgroup(FILE *fp, const char *cgroup_key, char *cgroup_value, size_t value_size);
extern void self_cgroup_init(self_cgroup_t *self, int cgroup_v1);
extern void self_cgroup_ensure(self_cgroup_t *self);
extern int self_cgroup_ns_is_private(self_cgroup_t *self, unsigned slot);

/* SM limiter tunables (see util.c); each keeps its default when the env is unset. */
extern int get_sm_excl_debounce_cycles(int *out);
extern int get_sm_excl_external_util_threshold(int *out);
extern int get_usage_threshold(int *out);
extern int get_delta_increment_divisor(int *out);
extern int get_delta_ramp_floor_divisor(int *out);
extern int get_uva_advise(int *out);
extern int get_sm_shared_bucket(int *out);

/* fork() child handler implemented in loader.c -- re-inits the two
 * library-internal mutexes (g_memory_node_lock, device_index_mutex),
 * resets the driver/nvml-library-load once-guards (g_cuda_ver_init,
 * g_nvml_lib_init, g_cuda_lib_init) so a fork() that lands mid-dlopen
 * cannot leave the child's first hooked call hanging forever. Called
 * from this file's child_after_fork(). */
extern void loader_child_after_fork(void);

static void graph_cost_after_fork(void);
static void graph_cond_after_fork(void);

static void library_cache_after_fork(void);
static void library_resident_forget_ctx(CUcontext ctx);

static pthread_once_t g_init_set = PTHREAD_ONCE_INIT;

/* Per-device state written on every kernel launch while SM limiting is on:
 * rate_limiter() CASes cur_cuda_cores, gap_begin() stamps last_launch_ns.
 * Cache-line-aligned per device to avoid false sharing -- as plain arrays,
 * an atomic RMW on GPU 0's counter needed exclusive ownership of a line that
 * GPU 3's counter also lived on, so unrelated devices ping-ponged the same
 * line between cores on every launch. Padded to 128B rather than 64B
 * because some prefetchers/ARM64 parts work in 128B granules. This does not
 * address contention between threads on the SAME device, which is inherent
 * to a shared token bucket. */

typedef struct {
  volatile int64_t cur_cuda_cores;  /* token bucket, CAS'd per launch    */
  volatile int64_t last_launch_ns;  /* gap detector, stamped per launch  */
} __attribute__((aligned(CACHELINE_SIZE))) dev_hot_t;

/* Zero-initialized as a static, matching the old `= {0}` arrays. */
static dev_hot_t g_dev_hot[MAX_DEVICE_COUNT];

_Static_assert(sizeof(dev_hot_t) == CACHELINE_SIZE,
               "dev_hot_t must occupy exactly one padded cache line");
_Static_assert(_Alignof(dev_hot_t) == CACHELINE_SIZE,
               "dev_hot_t must be cache-line aligned or false sharing returns");

/* `= {0}` relies on C's rule that any explicit initializer zero-fills the
 * remainder, so these scale automatically with MAX_DEVICE_COUNT. */
static volatile int64_t g_total_cuda_cores[MAX_DEVICE_COUNT] = {0};

/* Set by rate_limiter() whenever it actually throttles a launch, read and
 * cleared once per cycle by the watcher. Lets the watcher tell "util is low
 * because idle" from "util is low because the clamp is starving demand" --
 * otherwise a small-SM GPU would stay pinned near 0% forever. Cross-thread,
 * accessed with __atomic RELAXED (a plain demand flag, no ordering needed). */
static int32_t g_throttled_since_watch[MAX_DEVICE_COUNT] = {0};

/* ---- Shared token bucket (CUDA_SM_SHARED_BUCKET) ---- *
 * NULL means "use the per-process state above" -- feature off, or the region
 * couldn't be mapped. Every failure degrades to the historical per-process
 * behaviour, since this is an optimisation and must never block a container
 * from running. Set once under pthread_once before any watcher thread exists,
 * then only ever read. MAP_SHARED survives fork, so a child joins the same
 * bucket -- which is why fork handlers must never reset it. */
static sm_node_region_t *g_sm_node = NULL;

/* Sampling-ownership lock descriptor, held for the process lifetime and
 * never closed. -1 means unavailable, degrading to every process sampling
 * for itself. Declared here (not beside its helpers) so child_after_fork
 * can close it. */
static int g_sm_lock_fd = -1;
/* Per-device: does this process own sampling? Each watcher thread owns a
 * disjoint device slice, so plain ints suffice -- same convention as the
 * exclusivity FSM state. */
static int g_sm_sampling_mine[MAX_DEVICE_COUNT] = {0};
/* This process's previous publish time per device, used only to measure the
 * cadence it publishes. Per-process and reset on fork with the ownership flags,
 * so a child never reports an interval spanning the fork. */
static int64_t g_sm_last_publish_ns[MAX_DEVICE_COUNT] = {0};

/* Identity of the region file we mapped, so we can notice it being replaced.
 * Not hypothetical: a root container can unlink what it can write (e.g. a
 * recursive /tmp sweep), and `rm -rf` empties the directory without
 * touching the mount point, so this goes unnoticed otherwise. A process
 * already mapped keeps working (mmap holds the inode alive), but the next
 * process to start gets a NEW inode and a DIFFERENT region -- the container
 * silently ends up with two independent buckets and a looser aggregate
 * limit. Worth a log line. */
static ino_t g_sm_node_ino;
static dev_t g_sm_node_dev;
/* CAS'd, not plain-written: this check is global rather than per-device, so
 * several watcher threads can reach it concurrently. The CAS doubles as the
 * claim -- whoever wins it does the check, keeping ino/dev below
 * single-writer. */
static int64_t g_sm_ident_checked_ns;
/* Suppresses repeats of the SAME complaint. Written only by the thread that won
 * the stamp CAS. */
static int g_sm_ident_warned;

/* Per host device: does a watcher of this process watch it? Claimed by CAS
 * when a watcher starts, so CUDA (initialization) and the Vulkan layer
 * (vgpu_sm_attach_host) never both run a controller for one device. Cleared
 * in a forked child, which has no watcher threads. */
static int32_t g_sm_watched[MAX_DEVICE_COUNT] = {0};

/* 1 when the caller now watches host_index. An invalid index is left to the
 * caller as before (initialization FATALs on it first). */
static int sm_watch_claim(int host_index) {
  if (host_index < 0 || host_index >= MAX_DEVICE_COUNT) {
    return 1;
  }
  int32_t unset = 0;
  return __atomic_compare_exchange_n(&g_sm_watched[host_index], &unset, 1, 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE);
}

/* The process-wide part of SM limiting -- controller tunables, the shared
 * bucket, the sampling lock -- set up once, before any watcher starts,
 * whichever of CUDA and the Vulkan layer gets there first. Reset in a forked
 * child, which sets it up again on its next entry, as initialization() always
 * did. */
static pthread_mutex_t g_sm_setup_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_sm_setup_done = 0;

/* ---- Vulkan submits on the SM token bucket (docs/vulkan_sm_limit_design.md 6.1) ----
 * Per host device, in this process. g_vk_active: vgpu_sm_attach_host succeeded,
 * so the watcher keeps the price below current. g_vk_submits: submits made, for
 * the cost estimate. g_vk_tokens: what one submit is charged now. The cost
 * state is the watcher thread's own (each watcher owns its devices). */
#define SM_VK_CYCLE_MS 100            /* one refill per device per watcher cycle */
#define SM_VK_SELF_QUERY_NS (500LL * 1000000LL) /* half the slowest sample period */
static int32_t g_vk_active[MAX_DEVICE_COUNT] = {0};
/* CUDA launches by this process, per host device, for sm_vk_cuda_covers()
 * (design 9). g_cuda_launched: set by the launch hooks, cleared by the Vulkan
 * submit that reads it -- on a line of its own, stored only while clear,
 * nothing the launch waits on. g_vk_cuda: the submit side's view of it. */
typedef struct {
  int32_t launched;
  char pad[60];
} __attribute__((aligned(64))) cuda_launch_flag_t;
static cuda_launch_flag_t g_cuda_launched[MAX_DEVICE_COUNT];
static sm_vk_cuda_t g_vk_cuda[MAX_DEVICE_COUNT];
static uint64_t g_vk_submits[MAX_DEVICE_COUNT] = {0};
static int64_t g_vk_tokens[MAX_DEVICE_COUNT] = {0};
static sm_vk_cost_t g_vk_cost[MAX_DEVICE_COUNT];
static int64_t g_vk_self_query_ns[MAX_DEVICE_COUNT] = {0};
static int g_vk_self_missing[MAX_DEVICE_COUNT] = {0};


static inline int64_t monotonic_ns(void);

/* Hot path. One predictable branch, no validation: the region was checked once
 * at map time and is immutable thereafter. Nothing else may be added here --
 * this runs on every kernel launch. */
static inline volatile int64_t *sm_bucket_of(int host_index) {
  return g_sm_node ? (volatile int64_t *)&g_sm_node->devices[host_index].cur_cuda_cores
                   : &g_dev_hot[host_index].cur_cuda_cores;
}

/* Shared, this widens from "did THIS process throttle" to "did anyone in the
 * container throttle" -- the actual question once one bucket serves every
 * process. Left per-process, one process could throttle while another reads
 * its own zero flag and wrongly clamps the bucket the first is starving on. */
static inline int32_t *sm_throttled_of(int host_index) {
  return g_sm_node ? &g_sm_node->devices[host_index].throttled_since_watch
                   : &g_throttled_since_watch[host_index];
}

/* No NVML sample has ever been valid for this device, yet launches wait on
 * the bucket. The watcher used to skip the controller until a first sample
 * arrived, but the first launch is let through on an empty bucket and can
 * overdraw it, and if that launch never ran on the GPU -- a CUDA graph's
 * kernels during stream capture -- the driver never produces a sample for
 * the process: no sample, no refill, no kernel, for good (RTX 3090, a graph
 * workload under a hard 95 hung 36 minutes). Run the controller on a zero
 * reading instead: the estimate has no sample to act on and falls back to
 * the cold-start ramp, and the kernels it lets through bring the samples. */
static inline int sm_waiting_for_tokens(int host_index) {
  return *sm_bucket_of(host_index) < 0 ||
         __atomic_load_n(sm_throttled_of(host_index), __ATOMIC_RELAXED) != 0;
}

static int g_sm_num[MAX_DEVICE_COUNT]            = {0};
static int g_max_thread_per_sm[MAX_DEVICE_COUNT] = {0};

/* Block-dim defaults of 1 are set in load_necessary_data(); declaring with
 * {0} here is fine because those paths read them only after initialisation. */
static int g_block_x[MAX_DEVICE_COUNT] = {0};
static int g_block_y[MAX_DEVICE_COUNT] = {0};
static int g_block_z[MAX_DEVICE_COUNT] = {0};
static uint32_t g_block_locker[MAX_DEVICE_COUNT] = {0};

static const struct timespec g_cycle = {
  .tv_sec = 0,
  .tv_nsec = TIME_TICK * MILLISEC,
};

/* ---- GAP-path SM throttle (event-timed duty cycle) ---- *
 * A large kernel whose grid fits under the token budget slips past
 * rate_limiter() and runs unthrottled until the NVML watcher reacts ~100ms
 * later. For a launch following a >GAP_THRESHOLD_NS idle gap, we instead
 * time the kernel with cuEvents and inject a duty-cycle sleep, targeting the
 * watcher's live limit so it cooperates with both hard and soft limit modes.
 * Gated by per-device core_limit, so it's nearly free when limiting is off.
 * Design: docs/sm_core_limit_gap_throttle_design.md. */
#define GAP_THRESHOLD_NS   (200LL * 1000000LL)   /* idle > 200ms => a "gap"   */
#define GAP_MAX_SLEEP_MS   500.0                 /* clamp pathological spikes */
#define GAP_POLL_MIN_US    20                    /* gap_end polls the end marker  */
#define GAP_POLL_MAX_US    512                   /* from 20 us, doubling to this */
/* How long gap_end waits for the end marker. It completes only once everything queued
 * on the stream before the launch has run too, and that may wait on the host -- a
 * cuStreamWaitValue32 on host memory, a host function waiting on the application, an
 * external semaphore -- for something this thread does only after its launch returns:
 * waiting without end hung such a launch for good (docs 6.18). A launch whose marker is
 * not done by then is not measured, so gets no duty-cycle sleep; the watcher, sampling
 * every ~100 ms, holds kernels that long to the limit anyway. */
#define GAP_WAIT_MAX_NS    (1000LL * 1000000LL)

/* Per-device thread mutex: protects the process-private cuEvent pair and the
 * g_gap_dc snapshot from concurrent launcher threads. NOT a cross-process
 * lock by design (see §8) -- the events are process-local CUDA objects. */
static pthread_mutex_t g_gap_lock[MAX_DEVICE_COUNT] = {
  [0 ... MAX_DEVICE_COUNT - 1] = PTHREAD_MUTEX_INITIALIZER,
};
static CUevent          g_gap_start[MAX_DEVICE_COUNT]      = {0};
static CUevent          g_gap_end[MAX_DEVICE_COUNT]        = {0};
static int              g_gap_evt_ready[MAX_DEVICE_COUNT]  = {0};
static int              g_gap_dc[MAX_DEVICE_COUNT]         = {0};

/* Per-device decimation tick for the periodic watcher utilization log. The
 * SM watcher samples every ~100 ms, which floods VERBOSE logs, so emit only 1
 * in WATCHER_UTIL_LOG_STRIDE samples. Fixed-stride (not power-of-two) keeps
 * a steady cadence instead of going silent over a long run. Single-writer
 * per index, so a plain int needs no atomics. */
#define WATCHER_UTIL_LOG_STRIDE 64
static unsigned int g_util_log_tick[MAX_DEVICE_COUNT] = {0};
/* Separate tick for the watcher main-loop DETAIL line (share/up_limit/curr
 * core). Same cadence and stride as the util log, but its own counter so
 * the two lines decimate independently. Single-writer per index too. */
static unsigned int g_share_log_tick[MAX_DEVICE_COUNT] = {0};

/* ---- fork() child handler ---- *
 * Python multiprocessing / subprocess+fork patterns fork() after the parent
 * has already run initialization(). Without a handler, the child inherits
 * g_init_set as "completed" (so it never spawns its own watcher threads --
 * no throttling at all), stale GAP-path cuEvent handles from the parent's
 * CUDA context, and possibly a "held" g_gap_lock if a parent thread was
 * mid-critical-section at the instant of fork (every trylock in the child
 * then returns EBUSY forever).
 *
 * Registered lazily via pthread_atfork from load_necessary_data(), which
 * every CUDA/NVML/dlsym hook calls -- broader coverage than initialization()
 * itself, which only fires on cuLaunchKernel*. Not a constructor attribute:
 * .init_array entries fire during dynamic-linker setup, the same window
 * other preloaded libraries are initializing, which is a known crash risk.
 *
 * A fork before any hook call inherits an untouched g_init_set (still
 * PTHREAD_ONCE_INIT), so the child just runs initialization() normally on
 * its first launch -- nothing to reset there. Extern (not static) so
 * loader.c's register_atfork_handler can take its address; kept out of
 * .dynsym by the linker version script to avoid an NVIDIA-ICD collision.
 *
 * Deliberately does NOT reset loader.c's g_atfork_init: the pthread_atfork
 * registration itself survives fork via glibc's own atfork handler list, so
 * resetting it would just multiply-register on every fork generation. */
static void capture_reg_reset_after_fork(void);
static void pool_dev_reset_after_fork(void);
static void graph_use_reset_after_fork(void);
static void ctx_limit_after_fork(void);
static void primary_ctx_after_fork(void);

void child_after_fork(void) {
  g_init_set = (pthread_once_t)PTHREAD_ONCE_INIT;
  /* Captures do not cross fork, and the registry lock may be held mid-update. */
  capture_reg_reset_after_fork();
  pool_dev_reset_after_fork();   /* pool handles do not cross fork either */
  graph_use_reset_after_fork();  /* nor blocks held from the graph pools, nor events */
  /* Drop the inherited sampling-lock descriptor. An OFD lock belongs to the
   * open file description, which fork SHARES -- so keeping this fd would
   * either make parent and child both think they own sampling (once
   * g_init_set above respawns the child's watcher threads), or, worse, keep
   * the parent's lock alive after the parent exits and stall the whole
   * container's bucket forever. close() drops only the child's reference;
   * initialization() reopens and re-contends normally. close() is
   * async-signal-safe, required for a pthread_atfork child handler. */
  if (g_sm_lock_fd >= 0) {
    close(g_sm_lock_fd);
    g_sm_lock_fd = -1;
  }
  memset(g_sm_sampling_mine, 0, sizeof(g_sm_sampling_mine));
  memset(g_sm_last_publish_ns, 0, sizeof(g_sm_last_publish_ns));
  /* No watcher thread crosses fork: the child claims its devices again, and
   * sets up again (the mapping it keeps, as before; the lock fd is closed
   * above). The lock may have been held by a parent thread at the fork. */
  memset(g_sm_watched, 0, sizeof(g_sm_watched));
  g_sm_setup_done = 0;
  /* Vulkan objects do not cross fork; a child that attaches again starts its
   * cost estimate afresh. */
  memset(g_vk_active, 0, sizeof(g_vk_active));
  memset(g_cuda_launched, 0, sizeof(g_cuda_launched));
  memset(g_vk_cuda, 0, sizeof(g_vk_cuda));
  memset(g_vk_submits, 0, sizeof(g_vk_submits));
  memset(g_vk_tokens, 0, sizeof(g_vk_tokens));
  memset(g_vk_cost, 0, sizeof(g_vk_cost));
  memset(g_vk_self_query_ns, 0, sizeof(g_vk_self_query_ns));
  memset(g_vk_self_missing, 0, sizeof(g_vk_self_missing));
  pthread_mutex_init(&g_sm_setup_lock, NULL);
  for (int i = 0; i < MAX_DEVICE_COUNT; i++) {
    g_gap_evt_ready[i]  = 0;
    g_gap_start[i]      = NULL;
    g_gap_end[i]        = NULL;
    /* last_launch_ns only: the child's idle-gap timing genuinely restarts.
     * Do NOT clear cur_cuda_cores or g_sm_node -- those are container-wide
     * shared-bucket state the child JOINS as one more consumer, not
     * per-process state to discard. The MAP_SHARED mapping is inherited
     * intact, and initialization() skips re-mapping since g_sm_node is
     * still set. */
    g_dev_hot[i].last_launch_ns = 0;
    /* A per-process bucket (shared bucket off) is the parent's copy, and the
     * delta controller carries overdrafts: drop any debt rather than make the
     * child pay it. Defensive -- a parent in debt has launched, so CUDA is
     * initialised and its forked child cannot launch -- but the store is
     * free and async-signal-safe. */
    if (g_sm_node == NULL && g_dev_hot[i].cur_cuda_cores < 0) {
      g_dev_hot[i].cur_cuda_cores = 0;
    }
    /* Re-init in case a parent thread held the lock at the moment of fork.
     * POSIX leaves the inherited mutex state undefined; glibc re-init on a
     * never-destroyed mutex is safe (no resource leak for a non-robust
     * default mutex) and clears any phantom held-state. */
    pthread_mutex_init(&g_gap_lock[i], NULL);
  }
  /* Same held-at-fork hazard for the graph cost cache lock; parent CUgraphExec
   * handles are also invalid in the child, so this also wipes the cache to
   * avoid stale-pointer collisions with newly allocated execs. */
  graph_cost_after_fork();
  /* Conditional node/body graph handles do not cross fork either. */
  graph_cond_after_fork();
  /* A parent thread may hold a per-device limit-setter mutex at fork. */
  ctx_limit_after_fork();
  /* Nor a per-device primary-context lifecycle mutex. */
  primary_ctx_after_fork();
  /* Library residency and learned costs are keyed by handles that do not
   * cross fork; the cache lock may also have been held at fork. */
  library_cache_after_fork();
  /* Loader-level mutexes and once-guards have the exact same held/in-progress
   * -at-fork hazard -- delegated since they are file-scope static in loader.c.
   * The highest-probability path is the driver/nvml-library-load once-guards
   * (g_cuda_ver_init, g_nvml_lib_init, g_cuda_lib_init), since
   * load_necessary_data() -- which they gate -- runs at every launch hook
   * entry and does real dlopen/proc-read work; the mutexes (device_index_mutex,
   * g_memory_node_lock) are also hot enough to warrant the reset. */
  loader_child_after_fork();
}

typedef enum {
  MEMORY_PATH_GPU = 0,
  MEMORY_PATH_UVA = 1,
  MEMORY_PATH_OOM = 2,
  MEMORY_PATH_UNVERIFIED,
} memory_path_t;

typedef enum {
  MEMORY_SAMPLE_COMPLETE = 0,
  MEMORY_SAMPLE_INCOMPLETE,
} memory_sample_t;

static memory_sample_t get_used_gpu_memory(void *, CUdevice);
static void note_unsized_array(const char *api, int format, int sized);
static int load_limited_memory_view(CUdevice device, int *host_index,
                                    gpu_device_lock_t *lock, size_t *used,
                                    size_t *vmem_used);

/* What of a graph allocation the device's idle graph pool would hold. NVML reports the
 * pool, and a captured or hand-built allocation takes its memory from it when the graph
 * is mapped, so counting it in full refuses what is already there: capture a graph, run
 * it, capture another of the same size. The pool holds this allocation and the ones
 * charged to open captures, as far as it goes, less the blocks graphs left allocated.
 * Their overlap with the pool, if they were to run at once, is for graph_mem_admit() to
 * check. */
static size_t graph_held_on(int dev);
static size_t graph_pool_idle(int dev, size_t reserved);
static int stream_is_capturing(CUstream stream, int ptsz);
static int capture_reg_any(void);

static size_t graph_pool_absorbs(CUdevice device, int host_index, size_t request_size) {
  cuuint64_t reserved = 0;
  if (!CUDA_FIND_ENTRY(cuda_library_entry, cuDeviceGetGraphMemAttribute) ||
      CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGetGraphMemAttribute, device,
                          CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT, &reserved) != CUDA_SUCCESS ||
      reserved == 0) {
    return 0;
  }
  size_t held = graph_held_on((int)device);   /* blocks graphs left allocated stay theirs */
  size_t lendable = (size_t)reserved > held ? (size_t)reserved - held : 0;
  size_t wanted = get_captured_gpu_virt_memory(host_index);
  wanted = wanted > SIZE_MAX - request_size ? SIZE_MAX : wanted + request_size;
  return wanted < lendable ? wanted : lendable;
}

/* An allocation outside any graph, refused for want of shortfall bytes, while this
 * process's own graph pool sits idle: the pool is given back and what it shrank by
 * returned (0: not trimmed). The driver does the same unasked when a cuMemAlloc outgrows
 * the free device memory (docs 6.5), but under a limit the device is never short, so
 * without this the allocation is refused where a device of the limit's size would grant
 * it. Only when the idle part covers the shortfall: a trim that cannot make the
 * allocation fit would only cost the next launch its mapping. Not with a capture open:
 * whether a trim is safe beside another thread's global capture is not known.
 * The pool is read before and after; the difference is exact, while NVML, read again,
 * could still show the old pool. Called with the device lock held, so a launch that
 * would grow the pool waits; graph_pool_idle() only takes locks nothing blocks under. */
static size_t graph_pool_trim(CUdevice device, size_t shortfall) {
  if (!CUDA_FIND_ENTRY(cuda_library_entry, cuDeviceGraphMemTrim) ||
      !CUDA_FIND_ENTRY(cuda_library_entry, cuDeviceGetGraphMemAttribute)) {
    return 0;
  }
  cuuint64_t before = 0, after = 0;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGetGraphMemAttribute, device,
                          CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT, &before) != CUDA_SUCCESS ||
      (size_t)before < shortfall) {
    return 0;
  }
  if (capture_reg_any() || graph_pool_idle((int)device, (size_t)before) < shortfall) {
    return 0;
  }
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGraphMemTrim, device) != CUDA_SUCCESS ||
      CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGetGraphMemAttribute, device,
                          CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT, &after) != CUDA_SUCCESS) {
    return 0;   /* nothing known to be given back: refused as before */
  }
  size_t freed = before > after ? (size_t)(before - after) : 0;
  LOGGER(VERBOSE, "device %d: idle graph pool trimmed by %zu bytes for an allocation %zu bytes short",
         device, freed, shortfall);
  return freed;
}

/* in_graph: 0 a plain allocation, 1 one a graph will hold (an alloc node), 2 one on
 * stream, which a graph will hold if the stream is in capture, 3 the growth of a graph's
 * pool at its upload or launch (graph_mem_admit_dev). Whether a stream is in capture,
 * and what the pool absorbs, is only asked when the allocation would not fit without
 * it. Only an allocation outside any graph has the idle pool trimmed for it: one in a
 * graph is mapped from the pool, whose idle part graph_pool_absorbs() and
 * graph_pool_available() already count. */
static memory_path_t prepare_allocation(CUdevice device,
                                        size_t request_size,
                                        int allow_uva,
                                        int in_graph,
                                        CUstream stream,
                                        int ptsz,
                                        int *host_index,
                                        gpu_device_lock_t *lock,
                                        size_t *plain_headroom,
                                        int verify) {
  size_t used = 0;
  size_t vmem_used = 0;

  int view = load_limited_memory_view(device, host_index, lock, &used, &vmem_used);
  if (view == 0) {
    return MEMORY_PATH_GPU;
  }
  if (view < 0 && !verify) return MEMORY_PATH_OOM;

  /* One tear-free snapshot for the whole decision -- total_memory,
   * memory_oversold and real_memory must be read as a consistent set, or
   * OOM/UVA routing could mix a new total with an old oversold flag. */
  device_t d = get_device_snapshot(*host_index);
  size_t absorbed = 0;
  __uint128_t wanted = (__uint128_t)used + vmem_used + request_size;
  int graph_alloc = in_graph == 3;
  if (wanted > d.total_memory && (in_graph == 1 || in_graph == 2) &&
      (in_graph == 1 || stream_is_capturing(stream, ptsz))) {
    graph_alloc = 1;
    absorbed = graph_pool_absorbs(device, *host_index, request_size);
    wanted = wanted > absorbed ? wanted - absorbed : 0;
  }
  if (wanted > d.total_memory) {
    /* Reap stale charges before sizing a trim: neither reclaim may cover
     * the original shortfall on its own. */
    if (vmem_used > 0) {
      check_cleanup_vmem_nodes_by_device(*host_index);
      get_used_gpu_virt_memory((void *)&vmem_used, *host_index);
      wanted = (__uint128_t)used + vmem_used + request_size;
      wanted = wanted > absorbed ? wanted - absorbed : 0;
    }
    if (wanted > d.total_memory && !graph_alloc) {
      __uint128_t shortfall = wanted - d.total_memory;
      size_t freed = shortfall <= SIZE_MAX ? graph_pool_trim(device, (size_t)shortfall) : 0;
      if (freed > 0) {
        used = used > freed ? used - freed : 0;
        wanted = (__uint128_t)used + vmem_used + request_size;   /* absorbed is 0 outside a graph */
      }
    }
    if (wanted > d.total_memory) {
      return MEMORY_PATH_OOM;
    }
  }

  if (view < 0) return MEMORY_PATH_UNVERIFIED;

  /* Pitched allocations reconcile the driver's actual output against the
   * same view used for admission. Only the plain path requests this value. */
  if (plain_headroom != NULL) *plain_headroom = d.total_memory - used - vmem_used;

  if (allow_uva && d.memory_oversold && (__uint128_t)used + request_size > d.real_memory) {
    /* Recorded here rather than at the call sites because this is the only
     * place that holds the numbers describing the decision: what was asked
     * for, what the device already holds, and the physical ceiling being
     * exceeded. The call sites see only the chosen path. */
    metrics_record_uva_oversold(*host_index, (uint64_t)request_size, (uint64_t)used,
                                (uint64_t)g_vgpu_config->devices[*host_index].real_memory);
    return MEMORY_PATH_UVA;
  }

  return MEMORY_PATH_GPU;
}

static memory_path_t prepare_memory_allocation(CUdevice device,
                                               size_t request_size,
                                               int allow_uva,
                                               int *host_index,
                                               gpu_device_lock_t *lock) {
  return prepare_allocation(device, request_size, allow_uva, 0, NULL, 0, host_index, lock, NULL, 0);
}

static int load_limited_memory_view(CUdevice device,
                                    int *host_index,
                                    gpu_device_lock_t *lock,
                                    size_t *used,
                                    size_t *vmem_used) {
  *host_index = get_host_device_index_by_cuda_device(device);
  if (*host_index < 0) {
    return 0;
  }
  if (!get_device_flag(*host_index, memory_limit)) {
    return 0;
  }

  if (!lock_gpu_budget(lock, *host_index)) return -1;
  int complete = sample_gpu_budget_usage(*host_index, NULL, used, NULL);
  get_used_gpu_virt_memory((void *)vmem_used, *host_index);
  return complete ? 1 : -1;
}

/* Sizing the array hooks' budget request lives in include/array_size.h, which
 * documents where each rule comes from in cuda.h and is exercised directly by
 * test/nogpu/test_array_size.c. note_unsized_array() below is the one piece
 * that cannot live in that pure header: the logging. */

/* Log a descriptor the arithmetic could not size, and one whose format is not
 * in the exact table -- both are silent accounting gaps otherwise. Rate-limited
 * to the first occurrence per format because these sit on the allocation path.
 *
 * The format index is the key rather than a single global flag so a workload
 * mixing, say, BC7 textures with NV12 surfaces reports both. Keyed per format
 * and NOT per API: the three array hooks share the table, so the first one to
 * see a format speaks for all of them -- one line per unknown format in the
 * log is the point.
 */
static void note_unsized_array(const char *api, int format, int sized) {
  /* Two tables so an unsizable descriptor and an unknown-but-sizable format
   * are not mistaken for each other: they are different conditions at
   * different severities, and seeing one must not suppress the other.
   *
   * Formats are small enough to index directly (cuda.h tops out at 0xc0-odd);
   * anything wider shares the last slot, which only costs a repeated log.
   * Claimed with an atomic exchange rather than a plain store: these hooks run
   * on every allocating thread, and a racing pair of plain accesses on the
   * same byte is a data race even when the only stake is a duplicate line. */
  static uint8_t logged_unsizable[256];
  static uint8_t logged_unknown[256];
  uint8_t *table = sized ? logged_unknown : logged_unsizable;
  unsigned idx = (unsigned)format & 0xff;

  if (__atomic_exchange_n(&table[idx], (uint8_t)1, __ATOMIC_RELAXED) != 0) {
    return;
  }
  if (!sized) {
    LOGGER(VERBOSE, "%s: descriptor cannot be sized (format 0x%x); forwarding to "
                    "the driver without a budget check", api, format);
  } else {
    LOGGER(WARNING, "%s: array format 0x%x is not in the exact size table; "
                    "charging the %zu-byte upper bound per channel, which may "
                    "over-count block-compressed or planar formats",
                    api, format, VGPU_ARRAY_UNKNOWN_FORMAT_BYTES);
  }
}

/** internal function definition */

static int active_utilization_notifier(batch_t *);

static void *utilization_watcher(void *);

static nvmlReturn_t get_process_utilization_samples(nvmlDevice_t, nvmlProcessUtilizationSample_t *, unsigned int *, uint64_t);

static nvmlReturn_t get_gpu_process_from_external_watcher(utilization_t *, nvmlProcessUtilizationSample_t *, unsigned int *, int, int, nvmlDevice_t);

static nvmlReturn_t get_gpu_process_from_local_nvml_driver(utilization_t *, nvmlProcessUtilizationSample_t *, unsigned int *, int, int, nvmlDevice_t);

static nvmlReturn_t get_used_gpu_utilization(utilization_t *, int, int, nvmlDevice_t);

static void init_device_cuda_cores(int *device_count);

static void initialization();

static void rate_limiter(int64_t tokens, int host_index);

/* rate_limiter() for a CUDA launch: also tells the Vulkan submits of this
 * process that CUDA is running on the card (sm_vk_cuda_covers). Not in
 * rate_limiter() itself: the Vulkan submits call that one too. The flag is set
 * after rate_limiter() returns, not before: a launch held back by an empty
 * bucket has paid nothing yet, and must not wave Vulkan submits through (a
 * Vulkan-heavy process with one light CUDA thread would escape its limit in
 * windows). The load keeps the line shared while the flag is set, so a launch
 * loop writes it once per Vulkan submit, not once per launch. */
static inline void cuda_rate_limiter(int64_t tokens, int host_index) {
  rate_limiter(tokens, host_index);
  if (host_index >= 0 && host_index < MAX_DEVICE_COUNT &&
      !__atomic_load_n(&g_cuda_launched[host_index].launched, __ATOMIC_RELAXED)) {
    __atomic_store_n(&g_cuda_launched[host_index].launched, 1, __ATOMIC_RELAXED);
  }
}

static int64_t change_token(int64_t, int64_t, int64_t, int);

static int64_t delta(int up_limit, int user_current, int64_t share, int host_index);

/** export function definition */
CUresult cuDriverGetVersion(int *driverVersion);
CUresult cuInit(unsigned int flag);
CUresult cuGetProcAddress(const char *symbol, void **pfn, int cudaVersion,
                          cuuint64_t flags);
CUresult cuGetProcAddress_v2(const char *symbol, void **pfn, int cudaVersion,
                          cuuint64_t flags, void *symbolStatus);           
CUresult cuMemAllocManaged(CUdeviceptr *dptr, size_t bytesize,
                           unsigned int flags);
CUresult cuMemAlloc_v2(CUdeviceptr *dptr, size_t bytesize);
CUresult cuMemAlloc(CUdeviceptr *dptr, size_t bytesize);
CUresult cuMemAllocPitch_v2(CUdeviceptr *dptr, size_t *pPitch,
                            size_t WidthInBytes, size_t Height,
                            unsigned int ElementSizeBytes);
CUresult cuMemAllocPitch(CUdeviceptr *dptr, size_t *pPitch, size_t WidthInBytes,
                         size_t Height, unsigned int ElementSizeBytes);
CUresult cuArrayCreate_v2(CUarray *pHandle,
                          const CUDA_ARRAY_DESCRIPTOR *pAllocateArray);
CUresult cuArrayCreate(CUarray *pHandle,
                       const CUDA_ARRAY_DESCRIPTOR *pAllocateArray);
CUresult cuArray3DCreate_v2(CUarray *pHandle,
                            const CUDA_ARRAY3D_DESCRIPTOR *pAllocateArray);
CUresult cuArray3DCreate(CUarray *pHandle,
                         const CUDA_ARRAY3D_DESCRIPTOR *pAllocateArray);
CUresult cuMipmappedArrayCreate(CUmipmappedArray *pHandle,
                       const CUDA_ARRAY3D_DESCRIPTOR *pMipmappedArrayDesc,
                       unsigned int numMipmapLevels);
CUresult cuDeviceTotalMem_v2(size_t *bytes, CUdevice dev);
CUresult cuDeviceTotalMem(size_t *bytes, CUdevice dev);
CUresult cuMemGetInfo_v2(size_t *free, size_t *total);
CUresult cuMemGetInfo(size_t *free, size_t *total);
CUresult cuLaunchKernel_ptsz(CUfunction f, unsigned int gridDimX,
                        unsigned int gridDimY, unsigned int gridDimZ,
                        unsigned int blockDimX, unsigned int blockDimY,
                        unsigned int blockDimZ, unsigned int sharedMemBytes,
                        CUstream hStream, void **kernelParams, void **extra);
CUresult cuLaunchKernel(CUfunction f, unsigned int gridDimX,
                        unsigned int gridDimY, unsigned int gridDimZ,
                        unsigned int blockDimX, unsigned int blockDimY,
                        unsigned int blockDimZ, unsigned int sharedMemBytes,
                        CUstream hStream, void **kernelParams, void **extra);
CUresult cuLaunchKernelEx(CUlaunchConfig *config, CUfunction f,
                        void **kernelParams, void **extra);
CUresult cuLaunchKernelEx_ptsz(CUlaunchConfig *config, CUfunction f, 
                        void **kernelParams, void **extra);
CUresult cuLaunch(CUfunction f);
CUresult cuLaunchCooperativeKernel_ptsz(CUfunction f, unsigned int gridDimX, 
                                  unsigned int gridDimY, unsigned int gridDimZ, 
                                  unsigned int blockDimX, unsigned int blockDimY,
                                  unsigned int blockDimZ, unsigned int sharedMemBytes, 
                                  CUstream hStream, void **kernelParams);
CUresult cuLaunchCooperativeKernel(CUfunction f, unsigned int gridDimX,
                                  unsigned int gridDimY, unsigned int gridDimZ,
                                  unsigned int blockDimX, unsigned int blockDimY,
                                  unsigned int blockDimZ, unsigned int sharedMemBytes,
                                  CUstream hStream, void **kernelParams);
CUresult cuLaunchGrid(CUfunction f, int grid_width, int grid_height);
CUresult cuLaunchGridAsync(CUfunction f, int grid_width, int grid_height,
                           CUstream hStream);
CUresult cuLaunchCooperativeKernelMultiDevice(CUDA_LAUNCH_PARAMS *launchParamsList,
                                              unsigned int numDevices,
                                              unsigned int flags);
CUresult cuGraphInstantiate(CUgraphExec *phGraphExec, CUgraph hGraph,
                            CUgraphNode *phErrorNode, char *logBuffer,
                            size_t bufferSize);
CUresult cuGraphInstantiate_v2(CUgraphExec *phGraphExec, CUgraph hGraph,
                               CUgraphNode *phErrorNode, char *logBuffer,
                               size_t bufferSize);
CUresult cuGraphInstantiateWithFlags(CUgraphExec *phGraphExec, CUgraph hGraph,
                                     unsigned long long flags);
CUresult cuGraphInstantiateWithParams(CUgraphExec *phGraphExec, CUgraph hGraph,
                                      CUDA_GRAPH_INSTANTIATE_PARAMS *instantiateParams);
CUresult cuGraphInstantiateWithParams_ptsz(CUgraphExec *phGraphExec, CUgraph hGraph,
                                           CUDA_GRAPH_INSTANTIATE_PARAMS *instantiateParams);
CUresult cuGraphLaunch(CUgraphExec hGraphExec, CUstream hStream);
CUresult cuGraphLaunch_ptsz(CUgraphExec hGraphExec, CUstream hStream);
CUresult cuGraphUpload(CUgraphExec hGraphExec, CUstream hStream);
CUresult cuGraphUpload_ptsz(CUgraphExec hGraphExec, CUstream hStream);
CUresult cuGraphExecDestroy(CUgraphExec hGraphExec);
CUresult cuGraphExecUpdate(CUgraphExec hGraphExec, CUgraph hGraph,
                           CUgraphNode *hErrorNode_out,
                           CUgraphExecUpdateResult *updateResult_out);
CUresult cuGraphNodeSetEnabled(CUgraphExec exec, CUgraphNode node, unsigned int enabled);
CUresult cuGraphExecUpdate_v2(CUgraphExec hGraphExec, CUgraph hGraph,
                              CUgraphExecUpdateResultInfo *resultInfo);
CUresult cuFuncSetBlockShape(CUfunction hfunc, int x, int y, int z);
CUresult cuMemAllocAsync(CUdeviceptr *dptr, size_t bytesize, CUstream hStream);
CUresult cuMemAllocAsync_ptsz(CUdeviceptr *dptr, size_t bytesize, CUstream hStream);
/* Memory location selects the quota owner independently of the current context. */
static int memory_location_device(const CUmemLocation *location, CUdevice *device) {
  if (location->type == CU_MEM_LOCATION_TYPE_DEVICE) {
    *device = location->id;
    return 1;
  }
  if (location->type == CU_MEM_LOCATION_TYPE_DEVICE_LOCALITY_DOMAIN) {
    *device = location->localized.deviceId;
    return 1;
  }
  return 0;
}

/* The attribute is absent on old drivers. An invalid or unverified domain
 * goes straight to the allocation API for its canonical error. */
static int locality_domain_valid(const CUmemLocation *location, CUdevice device) {
  int count = 0;
  return CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGetAttribute, &count,
                             CU_DEVICE_ATTRIBUTE_LOCALITY_DOMAIN_COUNT, device) == CUDA_SUCCESS &&
         location->localized.localityDomainId < count;
}

CUresult cuMemCreate(CUmemGenericAllocationHandle *handle, size_t size,
                     const CUmemAllocationProp *prop, unsigned long long flags);
CUresult cuMemExportToShareableHandle(void *shareableHandle, CUmemGenericAllocationHandle handle,
                                      CUmemAllocationHandleType handleType, unsigned long long flags);
CUresult cuMemRelease(CUmemGenericAllocationHandle handle);
CUresult cuMemPoolCreate(CUmemoryPool *pool, const CUmemPoolProps *poolProps);
CUresult cuMemPoolDestroy(CUmemoryPool pool);
CUresult cuDeviceGetDefaultMemPool(CUmemoryPool *pool_out, CUdevice dev);
CUresult cuDeviceGetMemPool(CUmemoryPool *pool, CUdevice dev);
CUresult cuMemGetDefaultMemPool(CUmemoryPool *pool_out, CUmemLocation *location, CUmemAllocationType type);
CUresult cuMemGetMemPool(CUmemoryPool *pool, CUmemLocation *location, CUmemAllocationType type);
CUresult cuStreamDestroy_v2(CUstream hStream);
CUresult cuStreamDestroy(CUstream hStream);
CUresult cuStreamSynchronize(CUstream hStream);
CUresult cuStreamSynchronize_ptsz(CUstream hStream);
CUresult cuCtxSynchronize(void);
CUresult cuCtxSynchronize_v2(CUcontext ctx);
CUresult cuCtxGetDevice(CUdevice *device);
CUresult cuCtxGetDevice_v2(CUdevice *device, CUcontext ctx);
CUresult cuMemAllocFromPoolAsync(CUdeviceptr *dptr, size_t bytesize,
                                 CUmemoryPool pool, CUstream hStream);
CUresult cuMemAllocFromPoolAsync_ptsz(CUdeviceptr *dptr, size_t bytesize,
                                 CUmemoryPool pool, CUstream hStream);
CUresult cuGraphAddMemAllocNode(CUgraphNode *phGraphNode, CUgraph hGraph,
                                const CUgraphNode *dependencies, size_t numDependencies,
                                CUDA_MEM_ALLOC_NODE_PARAMS *nodeParams);
CUresult cuMemFree_v2(CUdeviceptr dptr);
CUresult cuMemFree(CUdeviceptr dptr);
CUresult cuMemFreeAsync(CUdeviceptr dptr, CUstream hStream);
CUresult cuMemFreeAsync_ptsz(CUdeviceptr dptr, CUstream hStream);
CUresult cuStreamEndCapture(CUstream hStream, CUgraph *phGraph);
CUresult cuStreamEndCapture_ptsz(CUstream hStream, CUgraph *phGraph);
CUresult cuGraphDestroy(CUgraph hGraph);
CUresult cuGraphDestroyNode(CUgraphNode hNode);
CUresult cuGraphAddNode(CUgraphNode *phGraphNode, CUgraph hGraph,
                        const CUgraphNode *dependencies, size_t numDependencies,
                        CUgraphNodeParams *nodeParams);
CUresult cuGraphAddNode_v2(CUgraphNode *phGraphNode, CUgraph hGraph,
                           const CUgraphNode *dependencies, const CUgraphEdgeData *dependencyData,
                           size_t numDependencies, CUgraphNodeParams *nodeParams);
CUresult cuStreamBeginCapture(CUstream hStream);
CUresult cuStreamBeginCapture_v2(CUstream hStream, CUstreamCaptureMode mode);
CUresult cuStreamBeginCapture_ptsz(CUstream hStream);
CUresult cuStreamBeginCapture_v2_ptsz(CUstream hStream, CUstreamCaptureMode mode);
CUresult cuStreamBeginCaptureToGraph(CUstream hStream, CUgraph hGraph,
                                     const CUgraphNode *dependencies,
                                     const CUgraphEdgeData *dependencyData,
                                     size_t numDependencies, CUstreamCaptureMode mode);
CUresult cuStreamBeginCaptureToGraph_ptsz(CUstream hStream, CUgraph hGraph,
                                          const CUgraphNode *dependencies,
                                          const CUgraphEdgeData *dependencyData,
                                          size_t numDependencies, CUstreamCaptureMode mode);
CUresult cuCtxDestroy_v2(CUcontext ctx);
CUresult cuCtxDestroy(CUcontext ctx);
CUresult cuCtxDetach(CUcontext ctx);
CUresult cuCtxCreate_v2(CUcontext *pctx, unsigned int flags, CUdevice dev);
CUresult cuCtxCreate_v3(CUcontext *pctx, CUexecAffinityParam *paramsArray,
                        int numParams, unsigned int flags, CUdevice dev);
CUresult cuCtxCreate_v4(CUcontext *pctx, CUctxCreateParams *ctxCreateParams,
                        unsigned int flags, CUdevice dev);
CUresult cuGreenCtxCreate(CUgreenCtx *pctx, CUdevResourceDesc desc,
                          CUdevice dev, unsigned int flags);
CUresult cuDevicePrimaryCtxRetain(CUcontext *pctx, CUdevice dev);
CUresult cuModuleLoad(CUmodule *module, const char *fname);
CUresult cuModuleLoadData(CUmodule *module, const void *image);
CUresult cuModuleLoadDataEx(CUmodule *module, const void *image,
                            unsigned int numOptions, CUjit_option *options,
                            void **optionValues);
CUresult cuModuleLoadFatBinary(CUmodule *module, const void *fatCubin);
CUresult cuCtxSetLimit(CUlimit limit, size_t value);
CUresult cuLibraryLoadData(CUlibrary *library, const void *code,
                           CUjit_option *jitOptions, void **jitOptionsValues, unsigned int numJitOptions,
                           CUlibraryOption *libraryOptions, void **libraryOptionValues, unsigned int numLibraryOptions);
CUresult cuLibraryLoadFromFile(CUlibrary *library, const char *fileName,
                               CUjit_option *jitOptions, void **jitOptionsValues, unsigned int numJitOptions,
                               CUlibraryOption *libraryOptions, void **libraryOptionValues, unsigned int numLibraryOptions);
CUresult cuLibraryGetKernel(CUkernel *pKernel, CUlibrary library, const char *name);
CUresult cuLibraryUnload(CUlibrary library);
CUresult cuKernelGetFunction(CUfunction *pFunc, CUkernel kernel);
CUresult cuLibraryGetGlobal(CUdeviceptr *dptr, size_t *bytes, CUlibrary library, const char *name);
CUresult cuKernelGetParamInfo(CUkernel kernel, size_t paramIndex,
                              size_t *paramOffset, size_t *paramSize);
CUresult cuLibraryGetModule(CUmodule *pMod, CUlibrary library);
CUresult cuDevicePrimaryCtxRelease_v2(CUdevice dev);
CUresult cuDevicePrimaryCtxRelease(CUdevice dev);
CUresult cuDevicePrimaryCtxReset_v2(CUdevice dev);
CUresult cuDevicePrimaryCtxReset(CUdevice dev);
CUresult cuMemHostRegister(void *p, size_t bytesize, unsigned int Flags);
CUresult cuMemHostRegister_v2(void *p, size_t bytesize, unsigned int Flags);
CUresult cuMemHostAlloc(void **pp, size_t bytesize, unsigned int Flags);

entry_t cuda_hooks_entry[] = {
    {.name = "cuDriverGetVersion", .fn_ptr = cuDriverGetVersion},
    {.name = "cuInit", .fn_ptr = cuInit},
    {.name = "cuGetProcAddress", .fn_ptr = cuGetProcAddress},
    {.name = "cuGetProcAddress_v2", .fn_ptr = cuGetProcAddress_v2},
    {.name = "cuMemAllocManaged", .fn_ptr = cuMemAllocManaged},
    {.name = "cuMemAlloc_v2", .fn_ptr = cuMemAlloc_v2},
    {.name = "cuMemAlloc", .fn_ptr = cuMemAlloc},
    {.name = "cuMemAllocPitch_v2", .fn_ptr = cuMemAllocPitch_v2},
    {.name = "cuMemAllocPitch", .fn_ptr = cuMemAllocPitch},
    {.name = "cuArrayCreate_v2", .fn_ptr = cuArrayCreate_v2},
    {.name = "cuArrayCreate", .fn_ptr = cuArrayCreate},
    {.name = "cuArray3DCreate_v2", .fn_ptr = cuArray3DCreate_v2},
    {.name = "cuArray3DCreate", .fn_ptr = cuArray3DCreate},
    {.name = "cuMipmappedArrayCreate", .fn_ptr = cuMipmappedArrayCreate},
    {.name = "cuDeviceTotalMem_v2", .fn_ptr = cuDeviceTotalMem_v2},
    {.name = "cuDeviceTotalMem", .fn_ptr = cuDeviceTotalMem},
    {.name = "cuMemGetInfo_v2", .fn_ptr = cuMemGetInfo_v2},
    {.name = "cuMemGetInfo", .fn_ptr = cuMemGetInfo},
    {.name = "cuLaunchKernel_ptsz", .fn_ptr = cuLaunchKernel_ptsz},
    {.name = "cuLaunchKernel", .fn_ptr = cuLaunchKernel},
    {.name = "cuLaunchKernelEx_ptsz", .fn_ptr = cuLaunchKernelEx_ptsz},
    {.name = "cuLaunchKernelEx", .fn_ptr = cuLaunchKernelEx},
    {.name = "cuLaunch", .fn_ptr = cuLaunch},
    {.name = "cuLaunchCooperativeKernel_ptsz", .fn_ptr = cuLaunchCooperativeKernel_ptsz},
    {.name = "cuLaunchCooperativeKernel", .fn_ptr = cuLaunchCooperativeKernel},
    {.name = "cuLaunchGrid", .fn_ptr = cuLaunchGrid},
    {.name = "cuLaunchGridAsync", .fn_ptr = cuLaunchGridAsync},
    {.name = "cuLaunchCooperativeKernelMultiDevice", .fn_ptr = cuLaunchCooperativeKernelMultiDevice},
    {.name = "cuGraphInstantiate", .fn_ptr = cuGraphInstantiate},
    {.name = "cuGraphInstantiate_v2", .fn_ptr = cuGraphInstantiate_v2},
    {.name = "cuGraphInstantiateWithFlags", .fn_ptr = cuGraphInstantiateWithFlags},
    {.name = "cuGraphInstantiateWithParams", .fn_ptr = cuGraphInstantiateWithParams},
    {.name = "cuGraphInstantiateWithParams_ptsz", .fn_ptr = cuGraphInstantiateWithParams_ptsz},
    {.name = "cuGraphLaunch", .fn_ptr = cuGraphLaunch},
    {.name = "cuGraphLaunch_ptsz", .fn_ptr = cuGraphLaunch_ptsz},
    {.name = "cuGraphUpload", .fn_ptr = cuGraphUpload},
    {.name = "cuGraphUpload_ptsz", .fn_ptr = cuGraphUpload_ptsz},
    {.name = "cuGraphExecDestroy", .fn_ptr = cuGraphExecDestroy},
    {.name = "cuGraphExecUpdate", .fn_ptr = cuGraphExecUpdate},
    {.name = "cuGraphNodeSetEnabled", .fn_ptr = cuGraphNodeSetEnabled},
    {.name = "cuGraphExecUpdate_v2", .fn_ptr = cuGraphExecUpdate_v2},
    {.name = "cuFuncSetBlockShape", .fn_ptr = cuFuncSetBlockShape},
    {.name = "cuMemAllocAsync", .fn_ptr = cuMemAllocAsync},
    {.name = "cuMemAllocAsync_ptsz", .fn_ptr = cuMemAllocAsync_ptsz},
    {.name = "cuMemCreate", .fn_ptr = cuMemCreate},
    {.name = "cuMemExportToShareableHandle", .fn_ptr = cuMemExportToShareableHandle},
    {.name = "cuMemRelease", .fn_ptr = cuMemRelease},
    {.name = "cuMemPoolCreate", .fn_ptr = cuMemPoolCreate},
    {.name = "cuMemPoolDestroy", .fn_ptr = cuMemPoolDestroy},
    {.name = "cuDeviceGetDefaultMemPool", .fn_ptr = cuDeviceGetDefaultMemPool},
    {.name = "cuDeviceGetMemPool", .fn_ptr = cuDeviceGetMemPool},
    {.name = "cuMemGetDefaultMemPool", .fn_ptr = cuMemGetDefaultMemPool},
    {.name = "cuMemGetMemPool", .fn_ptr = cuMemGetMemPool},
    {.name = "cuStreamDestroy_v2", .fn_ptr = cuStreamDestroy_v2},
    {.name = "cuStreamDestroy", .fn_ptr = cuStreamDestroy},
    {.name = "cuStreamSynchronize", .fn_ptr = cuStreamSynchronize},
    {.name = "cuStreamSynchronize_ptsz", .fn_ptr = cuStreamSynchronize_ptsz},
    {.name = "cuCtxSynchronize", .fn_ptr = cuCtxSynchronize},
    {.name = "cuCtxSynchronize_v2", .fn_ptr = cuCtxSynchronize_v2},
    {.name = "cuCtxGetDevice", .fn_ptr = cuCtxGetDevice},
    {.name = "cuCtxGetDevice_v2", .fn_ptr = cuCtxGetDevice_v2},
    {.name = "cuMemAllocFromPoolAsync", .fn_ptr = cuMemAllocFromPoolAsync},
    {.name = "cuMemAllocFromPoolAsync_ptsz", .fn_ptr = cuMemAllocFromPoolAsync_ptsz},
    {.name = "cuGraphAddMemAllocNode", .fn_ptr = cuGraphAddMemAllocNode},
    {.name = "cuMemFree_v2", .fn_ptr = cuMemFree_v2},
    {.name = "cuMemFree", .fn_ptr = cuMemFree},
    {.name = "cuMemFreeAsync", .fn_ptr = cuMemFreeAsync},
    {.name = "cuMemFreeAsync_ptsz", .fn_ptr = cuMemFreeAsync_ptsz},
    {.name = "cuStreamEndCapture", .fn_ptr = cuStreamEndCapture},
    {.name = "cuStreamEndCapture_ptsz", .fn_ptr = cuStreamEndCapture_ptsz},
    {.name = "cuGraphDestroy", .fn_ptr = cuGraphDestroy},
    {.name = "cuGraphDestroyNode", .fn_ptr = cuGraphDestroyNode},
    {.name = "cuGraphAddNode", .fn_ptr = cuGraphAddNode},
    {.name = "cuGraphAddNode_v2", .fn_ptr = cuGraphAddNode_v2},
    {.name = "cuStreamBeginCapture", .fn_ptr = cuStreamBeginCapture},
    {.name = "cuStreamBeginCapture_v2", .fn_ptr = cuStreamBeginCapture_v2},
    {.name = "cuStreamBeginCapture_ptsz", .fn_ptr = cuStreamBeginCapture_ptsz},
    {.name = "cuStreamBeginCapture_v2_ptsz", .fn_ptr = cuStreamBeginCapture_v2_ptsz},
    {.name = "cuStreamBeginCaptureToGraph", .fn_ptr = cuStreamBeginCaptureToGraph},
    {.name = "cuStreamBeginCaptureToGraph_ptsz", .fn_ptr = cuStreamBeginCaptureToGraph_ptsz},
    {.name = "cuCtxDestroy_v2", .fn_ptr = cuCtxDestroy_v2},
    {.name = "cuCtxDestroy", .fn_ptr = cuCtxDestroy},
    {.name = "cuCtxDetach", .fn_ptr = cuCtxDetach},
    {.name = "cuDevicePrimaryCtxRelease_v2", .fn_ptr = cuDevicePrimaryCtxRelease_v2},
    {.name = "cuDevicePrimaryCtxRelease", .fn_ptr = cuDevicePrimaryCtxRelease},
    {.name = "cuDevicePrimaryCtxReset_v2", .fn_ptr = cuDevicePrimaryCtxReset_v2},
    {.name = "cuDevicePrimaryCtxReset", .fn_ptr = cuDevicePrimaryCtxReset},
    {.name = "cuCtxCreate_v2", .fn_ptr = cuCtxCreate_v2},
    {.name = "cuCtxCreate_v3", .fn_ptr = cuCtxCreate_v3},
    {.name = "cuCtxCreate_v4", .fn_ptr = cuCtxCreate_v4},
    {.name = "cuGreenCtxCreate", .fn_ptr = cuGreenCtxCreate},
    {.name = "cuDevicePrimaryCtxRetain", .fn_ptr = cuDevicePrimaryCtxRetain},
    {.name = "cuModuleLoad", .fn_ptr = cuModuleLoad},
    {.name = "cuModuleLoadData", .fn_ptr = cuModuleLoadData},
    {.name = "cuModuleLoadDataEx", .fn_ptr = cuModuleLoadDataEx},
    {.name = "cuModuleLoadFatBinary", .fn_ptr = cuModuleLoadFatBinary},
    {.name = "cuLibraryGetKernel", .fn_ptr = cuLibraryGetKernel},
    {.name = "cuLibraryLoadData", .fn_ptr = cuLibraryLoadData},
    {.name = "cuLibraryLoadFromFile", .fn_ptr = cuLibraryLoadFromFile},
    {.name = "cuLibraryUnload", .fn_ptr = cuLibraryUnload},
    {.name = "cuKernelGetFunction", .fn_ptr = cuKernelGetFunction},
    {.name = "cuLibraryGetGlobal", .fn_ptr = cuLibraryGetGlobal},
    {.name = "cuKernelGetParamInfo", .fn_ptr = cuKernelGetParamInfo},
    {.name = "cuLibraryGetModule", .fn_ptr = cuLibraryGetModule},
    {.name = "cuCtxSetLimit", .fn_ptr = cuCtxSetLimit},
    {.name = "cuMemHostRegister", .fn_ptr = cuMemHostRegister},
    {.name = "cuMemHostRegister_v2", .fn_ptr = cuMemHostRegister_v2},
    {.name = "cuMemHostAlloc", .fn_ptr = cuMemHostAlloc},
};

const int cuda_hook_nums =
    sizeof(cuda_hooks_entry) / sizeof(cuda_hooks_entry[0]);

/* SOFT_ADJUST_INTERVAL: how many watcher cycles (~100 ms each) elapse
 * between successive periodic up_limit re-evaluations in soft mode.
 * Previously dynamic_config_t.change_limit_interval; promoted to a
 * compile-time constant because (1) no consumer ever wanted to tune
 * it, (2) it appears in the avg_sys_frees denominator and the every-
 * other-cycle reset condition (i % (INTERVAL/2)), so user-facing
 * tuning would need to expose two coupled knobs to be safe.
 * 30 cycles ~ 3 s at the default ~100 ms cadence.  */
#define SOFT_ADJUST_INTERVAL    30

/* delta()'s emergency cut-floor divisor is env-tunable via g_dynamic_config
 * .delta_ramp_floor_divisor (CUDA_SM_DELTA_RAMP_FLOOR_DIVISOR, default 64);
 * see sm_delta_step_cap() in include/sm_delta.h and the loader in
 * sm_controller_init(). */

/* Defaults match the prior file-static initialisers; each field is
 * re-loaded from its env in sm_controller_init() under pthread_once.
 * The initialiser exists so a read before init still produces sane
 * behaviour (mostly relevant if a CUDA-side caller races with very
 * early library load -- the watcher proper does not start until after
 * init). */
dynamic_config_t g_dynamic_config = {
  .usage_threshold              = 5,
  .excl_debounce_cycles         = 10,
  .excl_external_util_threshold = 1,
  .delta_increment_divisor      = DELTA_INCREMENT_DIVISOR_DEFAULT,
  .delta_ramp_floor_divisor     = 64,
  .sm_shared_bucket             = 0,     /* placeholder: sm_controller_init() sets the real default, ON */
};

/* Adds delta to the bucket, clamped to [floor, ceiling] (the watcher's refill
 * bounds, refill_ceiling()). Returns the change this call actually applied
 * (after - before of the CAS that landed, so clamping included). The watcher
 * adds it to the refill mark (see g_delta_mark). */
/* ceiling: the most the bucket may hold after this change -- the pool, or the
 * delta controller's ceiling (see refill_ceiling). floor: the least -- 0
 * forgives any overdraft, a negative floor carries it (refill_ceiling's
 * *floor). */
static int64_t change_token(int64_t delta, int64_t ceiling, int64_t floor, int host_index) {
  int64_t cuda_cores_before = 0, cuda_cores_after = 0;
  volatile int64_t *bucket = sm_bucket_of(host_index);

  LOGGER(DETAIL, "host device: %d, delta: %ld, curr: %ld", host_index, delta, *bucket);
  do {
    cuda_cores_before = *bucket;
    cuda_cores_after = cuda_cores_before + delta;

    if (unlikely(cuda_cores_after > ceiling)) {
      cuda_cores_after = ceiling;
    } else if (unlikely(cuda_cores_after < floor)) {
      /* Debt beyond the floor is forgiven. */
      cuda_cores_after = floor;
    }
  } while (!CAS(bucket, cuda_cores_before, cuda_cores_after));
  return cuda_cores_after - cuda_cores_before;
}

/* Empties a backlog (a positive bucket) and leaves a debt alone. The test
 * and the store are one CAS: a launch that overdraws between the watcher's
 * read and the drain keeps its debt, where adding -read through
 * change_token's floor of 0 would have forgiven it. Returns the change applied. */
static int64_t drain_backlog(int host_index) {
  volatile int64_t *bucket = sm_bucket_of(host_index);
  int64_t before;
  do {
    before = *bucket;
    if (before <= 0) {
      return 0;
    }
  } while (!CAS(bucket, before, 0));
  return -before;
}

/* tokens: the launch's charge, sm_launch_tokens() (grid x block threads). */
static void rate_limiter(int64_t tokens, int host_index) {
  if (host_index < 0) {
    return;
  }
  if (get_device_flag(host_index, core_limit)) {
    int64_t before_cuda_cores = 0;
    int64_t after_cuda_cores = 0;
    int64_t kernel_size = tokens;
    /* Resolved once per launch, not per CAS retry. With the shared bucket on,
     * this is the ONLY change the consumer side needs: a CAS is a CPU
     * instruction and does not care whether the word is process-private or in
     * MAP_SHARED memory, so N processes CASing one counter serialise into
     * physically correct deductions with no lock and no extra instruction. */
    volatile int64_t *bucket = sm_bucket_of(host_index);

    do {
    CHECK:
      before_cuda_cores = *bucket;
      if (before_cuda_cores < 0) {
        metrics_record_rate_limit_hit(host_index);
        /* Signal the watcher that this workload wanted more than its current
         * bucket allowed -- this is genuine demand, not idleness. Slow path
         * (we are about to sleep), so the atomic store is free. */
        __atomic_store_n(sm_throttled_of(host_index), 1, __ATOMIC_RELAXED);
        nanosleep(&g_cycle, NULL);
        goto CHECK;
      }
      after_cuda_cores = before_cuda_cores - kernel_size;
    } while (!CAS(bucket, before_cuda_cores, after_cuda_cores));
  }
}

/* Controller invocations per device, watcher-thread-only (each watcher owns a
 * disjoint host_index slice). The first two invocations are the boot window
 * for sm_delta_step's one-shot jump-start. Inherited across fork on purpose:
 * a forked child joins an established share, and re-jumping it would be the
 * repeated-large-step flooding the jump exists to avoid. */
static int g_delta_calls[MAX_DEVICE_COUNT] = {0};

/* Refill mark: the bucket as delta() read it, plus every change this cycle's
 * winner then applied (drain, refill). The next cycle's mark - bucket is
 * then exactly what the container launched since that read -- launches that
 * race the read-to-refill window included, which a plain post-refill
 * snapshot would drop. Used by sm_delta_observe.
 *
 * mark/valid are controller state: loaded from / published to the shared
 * region around the election winner's block like shares[], since the next
 * winner may be another process. Every refill follows a delta() call in the
 * same winner block, which lays the baseline the refill is added to. */
static int64_t g_delta_mark[MAX_DEVICE_COUNT]       = {0};
static int     g_delta_mark_valid[MAX_DEVICE_COUNT] = {0};

/* Sample-driven estimate state (include/sm_delta.h, sm_delta_est_control):
 * controller state, loaded from / published to the shared region with the
 * mark. g_delta_sample_ts is this cycle's NVML sample timestamp (us), set by
 * the watcher before the controller runs. */
static sm_delta_est_t g_delta_est[MAX_DEVICE_COUNT];
/* How far back the utilization query looks (lastSeenTimeStamp = now minus
 * this). NVML averages every sample after it, so on parts sampling faster than
 * this each reading is a sliding mean over it, which the estimate must know
 * (sm_delta_est_control_avg). pkg/config/watcher/util_adapter.go queries the
 * same second for the shared watcher path; change both together. */
#define SM_UTIL_QUERY_WINDOW_MS 1000
/* The device-wide reading (every container's) of the cycle's sample, handed
 * to the estimate like g_delta_sample_ts. */
static int g_delta_device_reading[MAX_DEVICE_COUNT] = {0};
static uint64_t g_delta_sample_ts[MAX_DEVICE_COUNT] = {0};
/* When this process last saw the device's sample timestamp change (monotonic
 * ns) and the timestamp it saw. Tracked every cycle by every process, so a
 * process that wins the refill knows how long the samples have been silent. */
static uint64_t g_sample_seen_ts[MAX_DEVICE_COUNT] = {0};
static int64_t  g_sample_seen_ns[MAX_DEVICE_COUNT] = {0};
/* Silence that means the GPU idles because we throttle it (two periods of the
 * slowest sampling part, 1 s on the RTX 2080 Ti). */
#define SM_SAMPLE_SILENT_NS (2LL * 1000000000LL)

/* After the winner's refill (or bypass store): finish this cycle's mark. */
static void delta_mark_refill(int host_index, int64_t applied) {
  g_delta_mark[host_index] += applied;
  g_delta_mark_valid[host_index] = 1;
}

/* Thin binding of the pure step (include/sm_delta.h) to this process's
 * per-device state. The formula and the reasons each branch exists live with
 * the math so the no-GPU tests exercise the exact shipped code rather than a
 * re-implementation that drifts. The bucket read is racy by design -- it is
 * advisory (starved? backlog?), and the CAS consumers keep it correct. */
static int64_t delta(int up_limit, int user_current, int64_t share, int host_index) {
  int boot = 0;
  if (g_delta_calls[host_index] < 2) {
    g_delta_calls[host_index]++;
    boot = 1;
  }
  /* One read: the step's starved/backlog tests and the consumption below
   * must describe the same bucket. */
  int64_t bucket = *sm_bucket_of(host_index);
  int64_t consumed = g_delta_mark_valid[host_index] ? g_delta_mark[host_index] - bucket : -1;
  int drain = 0;
  struct timeval now;
  gettimeofday(&now, NULL);
  uint32_t now_ms = (uint32_t)((uint64_t)now.tv_sec * 1000ULL + (uint64_t)now.tv_usec / 1000ULL);
  /* Every reading averages over the second the query looks back
   * (SM_UTIL_QUERY_WINDOW_MS; the device plugin's watcher queries the same). */
  int64_t next = sm_delta_est_control_avg(&g_delta_est[host_index], g_total_cuda_cores[host_index],
                                      up_limit, user_current, g_delta_device_reading[host_index],
                                      g_delta_sample_ts[host_index] / 1000ULL, SM_UTIL_QUERY_WINDOW_MS,
                                      now_ms, share, bucket, boot, consumed,
                                      g_dynamic_config.delta_increment_divisor,
                                      g_dynamic_config.delta_ramp_floor_divisor, &drain);
  g_delta_mark[host_index] = bucket;
  /* A drain empties a backlog; it never repays or forgives a debt. */
  if (drain) {
    g_delta_mark[host_index] += drain_backlog(host_index);
  }
  return next;
}

/* ---- Shared exclusivity FSM ---- *
 * "Are we exclusively using this device" is needed in two places: the
 * soft_core burst gate (debounced, below) and the hard_limit jitter-init
 * bypass (raw, host_index_is_exclusive_raw()). The burst gate uses one
 * debounced state machine instead
 * of each reacting to the raw per-cycle observation (host_index_is_
 * exclusive_raw()) -- a single-cycle dip in external util would otherwise
 * wrongly trigger soft_core burst and squeeze a real competing Pod.
 *
 * Updated at most once per watcher cycle via a memo, so calling the
 * predicate twice in one iteration doesn't double-advance the streak.
 * Starts as "not exclusive": at startup we wait excl_debounce_cycles
 * (~1 s at the default 10) of observed exclusivity before allowing a burst -- costs a
 * slower ramp-up, avoids squeezing a Pod that was briefly idle.
 *
 * Threading: written/read only by the watcher thread owning that
 * host_index (each owns a disjoint slice), so no atomics needed. Resets
 * naturally on fork since the watcher restarts from these zero-inits. */
static int      g_is_exclusive_debounced[MAX_DEVICE_COUNT] = {0};
static int      g_exclusive_pending_streak[MAX_DEVICE_COUNT] = {0};
/* One-shot flag set by the debounced FSM when it flips true->false; the
 * watcher main loop consumes it to perform a "lost exclusivity" reset
 * (down to hard_core) on the next cycle. */
static int      g_lost_exclusivity_pending[MAX_DEVICE_COUNT] = {0};
/* Per-cycle memoization so multiple calls in the same watcher iteration
 * don't double-advance the streak. The watcher main loop sets memo_valid=0
 * at the top of each per-device iteration; the first call to the
 * debounced predicate that cycle advances the FSM and stores its answer +
 * sets memo_valid=1; subsequent calls return the memoized value. */
static int      g_excl_memo_valid[MAX_DEVICE_COUNT] = {0};
static int      g_excl_memo_value[MAX_DEVICE_COUNT] = {0};


/* Tentative declaration so host_index_is_exclusive
 * can reference the watcher's top_results[] which is fully defined ~80 lines
 * below alongside the other watcher state arrays. C merges multiple tentative
 * defs of the same static object into a single allocation; the only one with
 * an initializer wins. */
static utilization_t top_results[MAX_DEVICE_COUNT];

/* "Is this device exclusively used by our container?" predicate, shared by
 * the hard_limit jitter-init gate and the watcher's soft_core burst path. True when no
 * non-self-container process is actually burning SM cycles, computed as
 * external_util = max(0, sys_current - user_current) from the user/sys
 * split get_used_gpu_utilization() already produces. A real competing Pod
 * shows a few percent here; always-resident driver threads (persistenced,
 * MPS, X) show 0% since they never launch kernels -- which is also why
 * this is util-based rather than PID-count-based (a PID count would be
 * tricked by those threads). Intra-container fork (e.g. N distributed
 * workers) is handled correctly too, since all child PIDs count as
 * self-container and external_util stays 0.
 *
 * HOST_COMPATIBILITY_MODE always reports "exclusive" (user_current ==
 * sys_current there, since no container isolation exists) -- consistent
 * with the previous behaviour for that mode.
 *
 * Threading: only the watcher thread owning host_index reads
 * top_results[host_index], written earlier in the same cycle. */
/* Raw observation: a single watcher cycle's view of "are we exclusive".
 * No smoothing. Used directly by hard_limit jitter-init bypass (which
 * MUST react instantly to a freshly-started workload's util ramp) and
 * read by the debounced FSM as its input. */
static int host_index_is_exclusive_raw(int host_index) {
  if (top_results[host_index].external_process_num <= 0) return 1;
  int sys  = top_results[host_index].sys_current;
  int user = top_results[host_index].user_current;
  int external = sys - user;
  if (external < 0) external = 0;   /* defensive: NVML race may leave user > sys briefly */
  return external < g_dynamic_config.excl_external_util_threshold;
}

/* Debounced exclusivity FSM. Reads top_results for the host_index,
 * updates the streak / flip state, returns the smoothed answer.
 *
 * Idempotent within a watcher cycle: the watcher main loop clears
 * g_excl_memo_valid[host_index] at the top of each per-device iteration;
 * the first call inside that iteration advances the FSM and caches the
 * result; subsequent calls in the same iteration return the cached value
 * without touching the streak. */
static int host_index_is_exclusive_debounced(int host_index) {
  if (g_excl_memo_valid[host_index]) {
    return g_excl_memo_value[host_index];
  }
  int observed = host_index_is_exclusive_raw(host_index);
  int current  = g_is_exclusive_debounced[host_index];
  if (observed == current) {
    g_exclusive_pending_streak[host_index] = 0;
  } else if (++g_exclusive_pending_streak[host_index] >= g_dynamic_config.excl_debounce_cycles) {
    /* Flip survived debounce -- commit. */
    LOGGER(INFO, "exclusivity changed: host_device=%d sys=%d user=%d ext=%d %s -> %s",
           host_index,
           top_results[host_index].sys_current,
           top_results[host_index].user_current,
           top_results[host_index].sys_current - top_results[host_index].user_current,
           current  ? "exclusive" : "shared",
           observed ? "exclusive" : "shared");
    if (current == 1 && observed == 0) {
      /* Lost exclusivity: signal the watcher loop's else-branch to reset
       * up_limits back to hard_core on its next pass through (so we
       * return the soft_core burst headroom we'd grabbed). One-shot --
       * the watcher clears the flag after consuming it. */
      g_lost_exclusivity_pending[host_index] = 1;
      metrics_record_exclusivity_flip(host_index, METRICS_EXCLUSIVITY_FLIP_LOST);
    } else {
      /* current == 0 && observed == 1: shared -> exclusive (gained). */
      metrics_record_exclusivity_flip(host_index, METRICS_EXCLUSIVITY_FLIP_GAINED);
    }
    g_is_exclusive_debounced[host_index] = observed;
    g_exclusive_pending_streak[host_index] = 0;
    current = observed;
  }
  g_excl_memo_valid[host_index] = 1;
  g_excl_memo_value[host_index] = current;
  return current;
}

/* Dump g_dynamic_config to the INFO log in a single deterministic line.
 * One source of truth: operators see exactly what the running process
 * actually believes its config is (after env load + clamp), not what
 * the docs claim the defaults should be. */
static void dump_dynamic_config(void) {
  LOGGER(INFO,
    "+ DynamicConfig  : usage_threshold=%d "
    "exclusivity[debounce=%d ext_util_threshold=%d%%] "
    "shared_bucket=%d "
    "delta[inc_div=%d ramp_floor_div=%d grow_cap=1/%d] "
    "internal[soft_adjust_interval=%d]",
    g_dynamic_config.usage_threshold,
    g_dynamic_config.excl_debounce_cycles,
    g_dynamic_config.excl_external_util_threshold,
    g_dynamic_config.sm_shared_bucket,
    g_dynamic_config.delta_increment_divisor,
    g_dynamic_config.delta_ramp_floor_divisor,
    DELTA_GROW_CAP_DIVISOR,
    SOFT_ADJUST_INTERVAL);
}

/* Called once from initialization() before watcher threads spawn (guarded
 * by pthread_once g_init_set). After this returns, g_dynamic_config is
 * read-only at runtime; the watcher thread is the only reader. fork()
 * safety: child_after_fork resets g_init_set so the child's first launch
 * re-runs initialization() which re-runs this -- env values are
 * re-applied, defaults are re-applied, no stale state survives. */
static void sm_controller_init(void) {
  /* === Load every algo env into g_dynamic_config (one place) ===
   * Each getter returns its parsed value or its default; we then clamp
   * to enforce algorithm-level invariants. Keep the load-then-clamp
   * pattern even when env is unset because some defaults could be
   * mismatched in future edits (the clamp is cheap insurance). */

  /* Soft-mode periodic adjust threshold. Range >= 0. */
  (void)get_usage_threshold(&g_dynamic_config.usage_threshold);
  if (g_dynamic_config.usage_threshold < 0) g_dynamic_config.usage_threshold = 0;

  /* Exclusivity FSM tunables (the watcher's soft_core burst gate and the
   * hard_limit jitter-init gate). */
  (void)get_sm_excl_external_util_threshold(&g_dynamic_config.excl_external_util_threshold);
  if (g_dynamic_config.excl_external_util_threshold < 1) g_dynamic_config.excl_external_util_threshold = 1;
  (void)get_sm_excl_debounce_cycles(&g_dynamic_config.excl_debounce_cycles);
  if (g_dynamic_config.excl_debounce_cycles < 1) g_dynamic_config.excl_debounce_cycles = 1;

  /* delta ramp-floor divisor. NO clamp here on purpose: a value
   * <= 0 is the user's explicit "disable the floor" sentinel, which delta()
   * honours by skipping the floor (and its division) entirely. */
  /* Pool-relative linear step divisor. Clamped positive: 0 would divide-by-
   * zero and a negative fraction would invert the controller. */
  (void)get_delta_increment_divisor(&g_dynamic_config.delta_increment_divisor);
  if (g_dynamic_config.delta_increment_divisor <= 0) {
    g_dynamic_config.delta_increment_divisor = DELTA_INCREMENT_DIVISOR_DEFAULT;
  }

  (void)get_delta_ramp_floor_divisor(&g_dynamic_config.delta_ramp_floor_divisor);

  /* Container-wide shared bucket. Read here so the dump line reports it and so
   * initialization() can act on it; the mapping itself happens there, once the
   * device geometry this region is seeded from is known.
   *
   * ON by default, since one bucket per container is what the core quota
   * actually means: with a per-process bucket every process throttles against
   * its own allowance, so an N-process container gets N times its cores. It
   * also bounds NVML polling -- only the sampling owner calls NVML, standbys
   * read its published sample.
   *
   * CUDA_SM_SHARED_BUCKET=0 opts out locally (single-process containers gain
   * nothing from the shared region, and it lets a deployment fall back if the
   * region misbehaves). In a session the opt-out is refused: there one
   * container is many lupine-server children by construction, so honouring it
   * would hand out the quota N times over. */
  g_dynamic_config.sm_shared_bucket = 1;
  (void)get_sm_shared_bucket(&g_dynamic_config.sm_shared_bucket);
  if (unlikely(session_enabled() && !g_dynamic_config.sm_shared_bucket)) {
    LOGGER(WARNING, "CUDA_SM_SHARED_BUCKET=0 ignored in a remote session: "
                    "a per-process bucket would let each connection use the container's full core quota");
    g_dynamic_config.sm_shared_bucket = 1;
  }

  /* Single deterministic dump line: ONE place for operators to grep. */
  dump_dynamic_config();
}

/* Does any device in this config actually cap cores? Decides whether losing
 * the shared bucket is fatal (see initialization()). */
static int session_has_core_limit(void) {
  for (int i = 0; i < MAX_DEVICE_COUNT; i++) {
    device_t d = get_device_snapshot(i);
    if (d.activate && d.core_limit) {
      return 1;
    }
  }
  return 0;
}

static int64_t shares[MAX_DEVICE_COUNT]    = {0};

/* The bucket bounds for this cycle's refill, from the share the controller
 * state now holds (fresh after a normal cycle, unchanged after a bypass):
 * DELTA_BUCKET_CYCLES of share above, DELTA_DEBT_CYCLES of overdraft carried
 * below (sm_delta_est_bucket_ceiling / sm_delta_debt_floor). *floor may be
 * NULL where debt is forgiven anyway. */
static int64_t refill_ceiling(int host_index, int64_t *floor) {
  int64_t ceiling = sm_delta_est_bucket_ceiling(shares[host_index]);
  if (floor != NULL) {
    *floor = sm_delta_debt_floor(shares[host_index], ceiling);
  }
  return ceiling;
}

static int64_t sm_startup_share(int host_index, int hard_core) {
  int64_t total = g_total_cuda_cores[host_index];
  if (total <= 0) return 0;
  int64_t step = sm_delta_step_cap(total, total, hard_core, 0, 0, 0, 1,
                                  g_dynamic_config.delta_increment_divisor,
                                  g_dynamic_config.delta_ramp_floor_divisor);
  return step > 0 ? step : 1;
}

/* Preserve the last refill on a failed query. With no learned share, let
 * waiting launches progress without accumulating credit or training delta
 * on an invented idle sample. */
static int64_t refill_without_sample(int host_index, int hard_core) {
  if (shares[host_index] > 0) {
    int64_t floor;
    int64_t ceiling = refill_ceiling(host_index, &floor);
    return change_token(shares[host_index], ceiling, floor, host_index);
  }
  int64_t step = sm_startup_share(host_index, hard_core);
  volatile int64_t *bucket = sm_bucket_of(host_index);
  int64_t before, after;
  do {
    before = __atomic_load_n(bucket, __ATOMIC_RELAXED);
    if (before >= 0) return 0;
    after = before + step;
    if (after > 0) after = 0;
  } while (!CAS(bucket, before, after));
  return after - before;
}
static int sys_frees[MAX_DEVICE_COUNT]      = {0};
static int avg_sys_frees[MAX_DEVICE_COUNT]  = {0};
static int is[MAX_DEVICE_COUNT]             = {0};
/* pre_external_process_nums tracks the previously-observed count of
 * processes on this device that are NOT in our container. The watcher uses
 * it to detect a new external Pod joining (resetting up_limits to
 * hard_core). Deliberately not total sys_process_num, which would be
 * fooled by our own intra-container fork (e.g. DataLoader workers) and by
 * driver threads coming and going from the NVML process list. Starts at 0:
 * the first cycle's value becomes the reference; later cycles only change
 * when a genuinely new external process arrives. */
static int pre_external_process_nums[MAX_DEVICE_COUNT] = {0};
static utilization_t top_results[MAX_DEVICE_COUNT] = {};
/* volatile: written by the watcher thread, read cross-thread by the GAP path
 * (gap_effective_dc). Matches g_dev_hot[].cur_cuda_cores' convention -- forces a real
 * load (no register caching) of this single aligned int. */
static volatile int up_limits[MAX_DEVICE_COUNT] = {0};

/* Soft mode: drops the elastic limit back to hard_core (a new external Pod,
 * or exclusivity lost) and restarts the ramp. The share scales by the same
 * ratio instead of collapsing to one SM's threads: the estimator holds the
 * share until its next sample (~1 s on a 200 ms-sample GPU), and a tiny share
 * would starve the container for that long instead of releasing the burst.
 * scale = 0 leaves the share alone: a new process that has not cost us
 * exclusivity (an idle monitor) puts the limit straight back at soft_core. */
static void soft_reset_to_hard(int host_index, int hard_core, int scale) {
  int old = up_limits[host_index];
  if (scale && old > hard_core && shares[host_index] > 0) {
    shares[host_index] = shares[host_index] * hard_core / old;
  }
  up_limits[host_index] = hard_core;
  is[host_index] = 0;
  avg_sys_frees[host_index] = 0;
}
static nvmlDevice_t nvml_devices[MAX_DEVICE_COUNT] = {};

/* ---- Refill election + shared controller state ---- *
 * With the shared bucket on, every process still runs its own watcher. If
 * they all refilled, the container would be supplied N times over -- worse
 * than the problem being fixed. So each cycle, per device, exactly one
 * process wins the right to run the controller and refill.
 *
 * This is an election per cycle, not a leader: no term, no liveness probe,
 * no failover. A winner that dies mid-cycle just skips that refill; next
 * cycle someone else's stamp is stale enough to take over. */

/* The watcher's design per-device period, and the base every timing
 * constant below is expressed against. Derived, not guessed: the loop
 * sleeps wait = 100ms/dev_count before each device and visits dev_count
 * devices per pass, so a device is revisited every 100ms regardless of
 * batch size. */
#define SM_WATCHER_NOMINAL_PERIOD_NS (100LL * 1000000LL)

/* Slightly under one period, so ordinary jitter can't push a tick past the
 * threshold and cost a whole refill interval, while staying close enough
 * that two processes can't both refill within one period. */
#define SM_REFILL_PERIOD_NS (SM_WATCHER_NOMINAL_PERIOD_NS * 9 / 10)

/* Past this multiple of the nominal period, the watcher is missing its own
 * design contract by an order of magnitude (suspend, clock artefact, owner
 * descheduled for seconds) -- beyond this we stop adapting and treat the
 * slowness as a fault rather than let limits park somewhere they never
 * recover from. */
#define SM_CADENCE_MAX_PERIODS 10

/* Beats of the owner's cadence before a standby stops trusting its sample, and
 * before a standby will claim a refill out from under it. Stated as beats, not
 * as durations, precisely so they stay correct when a beat is not 100ms. */
#define SM_SAMPLE_STALE_BEATS   3
#define SM_STANDBY_REFILL_BEATS 2

/* How fast the owner of this device is ACTUALLY cycling. Standbys measure
 * against this rather than the nominal period, because the real period
 * isn't constant -- an overrunning device falls back to a 10ms sleep floor,
 * so slow NVML on a busy batch can push a device's period past 400ms. Fixed
 * thresholds against a 100ms beat would then have standbys permanently
 * judge the owner stale and pile more NVML load on an already-struggling
 * machine. Below nominal (including 0, not yet published twice) we use
 * nominal, since an owner can't beat the design cadence. */
static int64_t sm_owner_cadence_ns(const sm_node_dev_t *d) {
  int64_t interval = __atomic_load_n(&d->sample_interval_ns, __ATOMIC_RELAXED);
  if (interval < SM_WATCHER_NOMINAL_PERIOD_NS) {
    return SM_WATCHER_NOMINAL_PERIOD_NS;
  }
  int64_t cap = SM_WATCHER_NOMINAL_PERIOD_NS * SM_CADENCE_MAX_PERIODS;
  return interval > cap ? cap : interval;
}

/* Standbys wait longer than the sampling owner before claiming a refill, so
 * the owner wins in normal operation. Without this, which process refills
 * would depend only on the relative phase of the watchers -- never
 * incorrect (the sample is a 1s NVML average, actuation lag is already
 * 200-400ms), but it would make "which sample fed this refill" depend on
 * process start order. With owner at 1x and standbys at 2x, the steady
 * state is simply "whoever sampled also refills, immediately", and
 * standbys stay a backstop for when the owner misses a full extra period
 * or gets stuck. Takeover is unaffected: a dead owner releases its lock,
 * so a standby becomes owner next cycle and claims at 1x from then on. */
/* Warn if the region file at SM_NODE_FILE_PATH is no longer the one we
 * mapped. Rate-limited to ~once a second, only on the refill path, so the
 * cost is negligible next to the NVML call beside it. Remembers the new
 * identity after warning so a replacement logs once, not a stream. Does
 * NOT remap: processes that mapped the old inode keep using it, and there
 * is no in-process recovery -- the container has to restart. */
static void shared_regions_check_identity(void) {
  /* Each region is guarded individually below -- an earlier version bailed
   * out on g_sm_node == NULL, which silently skipped the vmem_node check in
   * the default configuration (the shared bucket is opt-in, the ledger isn't). */
  if (g_sm_node == NULL && g_device_vmem == NULL) {
    return;
  }
  int64_t last = __atomic_load_n(&g_sm_ident_checked_ns, __ATOMIC_RELAXED);
  int64_t now  = monotonic_ns();
  if (now - last < 1000000000LL) {
    return;
  }
  /* Claim the interval. A thread that loses simply skips -- the check is
   * whole-container, so one per interval is exactly what is wanted, and this
   * keeps the state below single-writer. */
  if (!CAS(&g_sm_ident_checked_ns, last, now)) {
    return;
  }

  /* Same interval, same claim: the vmem_node ledger is exposed to exactly the
   * same in-container deletion, and its split is worse (an under-enforced memory
   * limit rather than a loose SM limit). Checked here so both regions share one
   * stat-per-second budget and one call site. */
  vmem_node_check_identity();          /* self-guards on g_device_vmem */

  if (g_sm_node == NULL || g_sm_node_ino == 0) {
    return;                             /* shared bucket off, or identity unknown */
  }
  struct stat sb;
  if (stat(SM_NODE_FILE_PATH, &sb) != 0) {
    if (!g_sm_ident_warned) {
      LOGGER(WARNING, "%s has been deleted; processes started from now on will create a "
                      "SEPARATE region and the container's aggregate SM limit will be "
                      "enforced per group, not container-wide. Restart the container.",
                      SM_NODE_FILE_PATH);
      g_sm_ident_warned = 1;
    }
    /* g_sm_node_ino is deliberately left intact rather than zeroed. Zeroing it
     * would trip the `g_sm_node_ino == 0` guard just above and disable this
     * check permanently, so a file that later reappears under a new inode --
     * the moment the bucket actually splits -- would never be reported. */
    return;
  }
  if (sb.st_ino != g_sm_node_ino || sb.st_dev != g_sm_node_dev) {
    LOGGER(WARNING, "%s was replaced (inode %llu -> %llu); this process is still mapped "
                    "to the old region while newer processes use the new one, so the "
                    "shared bucket has split. Restart the container.",
                    SM_NODE_FILE_PATH,
                    (unsigned long long)g_sm_node_ino, (unsigned long long)sb.st_ino);
    g_sm_node_ino = sb.st_ino;     /* report each replacement once */
    g_sm_node_dev = sb.st_dev;
    g_sm_ident_warned = 0;         /* a further replacement is a new complaint */
    return;
  }
  g_sm_ident_warned = 0;           /* healthy again */
}

/* Returns 1 if this process owns this device's controller for this cycle.
 * Always 1 when the bucket is per-process -- there is nobody to contend with,
 * and the caller's code path stays exactly what it has always been. */
static int sm_try_claim_refill(int host_index) {
  if (g_sm_node == NULL) {
    return 1;
  }
  int64_t *stamp = &g_sm_node->devices[host_index].last_refill_ns;
  int64_t last = __atomic_load_n(stamp, __ATOMIC_RELAXED);
  int64_t now  = monotonic_ns();
  /* g_sm_lock_fd < 0 means ownership does not exist at all (no lock file), so
   * there is no owner to defer to and every process must keep claiming at the
   * owner threshold. Deferring here instead would push the whole container onto
   * the standby threshold -- nobody would hold the short ticket -- and cut the
   * refill rate, starving the bucket.
   *
   * The standby threshold is measured in beats of the OWNER's cadence, not in
   * fixed milliseconds. A fixed 2x90ms would be exceeded constantly by an owner
   * legitimately cycling at 440ms, so standbys would take its refills every
   * 180ms and the "whoever samples also refills" property would quietly hold
   * only for fast owners. */
  int64_t threshold;
  if (g_sm_lock_fd < 0 || g_sm_sampling_mine[host_index]) {
    threshold = SM_REFILL_PERIOD_NS;
  } else {
    threshold = sm_owner_cadence_ns(&g_sm_node->devices[host_index])
                * SM_STANDBY_REFILL_BEATS;
  }
  if (now - last < threshold) {
    return 0;
  }
  /* CAS decides it: several processes can pass the staleness test at once, but
   * only the one that swaps the stamp proceeds. The asymmetric thresholds only
   * bias WHO gets here; the CAS is what still guarantees at most one refill,
   * which is why a stale g_sm_sampling_mine could never cause over-supply. */
  return CAS(stamp, last, now) ? 1 : 0;
}

/* Copy the container's controller state into this process's working arrays.
 *
 * Doing it this way -- snapshot in, publish out, around the winner's block --
 * rather than rewriting every access site keeps the control algorithm textually
 * identical, which matters: the algorithm is not changing, only where its state
 * lives. It is safe as long as only the winner runs between the load and the
 * publish. That holds unless the winner stalls there for longer than the
 * claim period (SM_REFILL_PERIOD_NS for the sampling owner, more for a
 * standby): the next winner then loads the same state, and the later publish
 * overwrites the earlier one. The bucket itself stays right (every change is a
 * CAS, and the claim still bounds the refill rate); what is lost is one
 * cycle's controller state, the mark included, so the next consumption
 * measure is off and the share is skewed for a few cycles. Closing it would
 * take a lock that a stuck winner could hold, which costs more than the skew.
 * See docs/sm_delta_validation.md section 8.3.
 *
 * `share` carries the acquire/release pairing for the whole block: it is loaded
 * first with ACQUIRE and stored last with RELEASE, so every plain field written
 * before the release store is visible to the next winner that acquire-loads it. */
static void sm_ctl_load(int host_index) {
  if (g_sm_node == NULL) {
    return;
  }
  sm_node_dev_t *d = &g_sm_node->devices[host_index];
  shares[host_index]                     = __atomic_load_n(&d->share, __ATOMIC_ACQUIRE);
  up_limits[host_index]                  = d->up_limit;
  is[host_index]                         = d->is_cnt;
  avg_sys_frees[host_index]              = d->avg_sys_free;
  pre_external_process_nums[host_index]  = d->pre_external_proc;
  /* Without these three the exclusivity FSM would advance once per N cycles in
   * each process and fracture; lost_excl_pending especially, being a one-shot
   * flag, would hang set in every non-winner and fire a stale reset cycles late. */
  g_is_exclusive_debounced[host_index]   = d->excl_debounced;
  g_exclusive_pending_streak[host_index] = d->excl_streak;
  g_lost_exclusivity_pending[host_index] = d->lost_excl_pending;
  g_delta_mark[host_index]               = d->delta_mark;
  g_delta_mark_valid[host_index]         = d->delta_mark_valid;
  g_delta_est[host_index]                = d->est;
}

static void sm_ctl_publish(int host_index) {
  if (g_sm_node == NULL) {
    return;
  }
  sm_node_dev_t *d = &g_sm_node->devices[host_index];
  d->up_limit          = up_limits[host_index];
  d->is_cnt            = is[host_index];
  d->avg_sys_free      = avg_sys_frees[host_index];
  d->pre_external_proc = pre_external_process_nums[host_index];
  d->excl_debounced    = g_is_exclusive_debounced[host_index];
  d->excl_streak       = g_exclusive_pending_streak[host_index];
  d->lost_excl_pending = g_lost_exclusivity_pending[host_index];
  d->delta_mark        = g_delta_mark[host_index];
  d->delta_mark_valid  = g_delta_mark_valid[host_index];
  d->est               = g_delta_est[host_index];
  __atomic_store_n(&d->share, shares[host_index], __ATOMIC_RELEASE);  /* publish */
}

/* ---- Sampling ownership ---- *
 * Refill admission (above) and sampling ownership (here) are deliberately
 * different mechanisms: the last_refill_ns CAS is HARD -- it always bounds
 * how often the bucket refills, no matter what else goes wrong. The
 * byte-range lock here is SOFT -- it decides who pays for NVML, and if it
 * fails, is lost, or is somehow held twice, the worst outcome is redundant
 * sampling, never over-supply. Correctness never rests on the lock, which
 * matters since a lock can be held by a process that's alive but stuck, and
 * fork() shares the descriptor it lives on. */


/* Returns 1 if this process should sample this device. Already-owner is the
 * steady-state answer and costs nothing; otherwise ONE non-blocking fcntl.
 * That is the entire per-cycle cost of standing by -- no NVML call, no spin,
 * no sleep-poll loop. */
static int sm_sampling_claim(int host_index) {
  if (g_sm_node == NULL || g_sm_lock_fd < 0) {
    return 1;                       /* not shared, or no lock: sample as always */
  }
  if (g_sm_sampling_mine[host_index]) {
    return 1;
  }
  struct flock fl;
  memset(&fl, 0, sizeof(fl));
  fl.l_type   = F_WRLCK;
  fl.l_whence = SEEK_SET;
  fl.l_start  = host_index;         /* one byte per device -> devices are
                                     * independent, which is required: with
                                     * differing CUDA_VISIBLE_DEVICES two
                                     * processes may see disjoint device sets,
                                     * so there is no single owner for all. */
  fl.l_len    = 1;
  if (ofd_fcntl(g_sm_lock_fd, /*wait=*/0, &fl) == -1) {
    return 0;                       /* someone else owns it -- stand by */
  }
  g_sm_sampling_mine[host_index] = 1;
  __atomic_store_n(&g_sm_node->devices[host_index].leader_pid,
                   (int32_t)getpid(), __ATOMIC_RELAXED);
  LOGGER(VERBOSE, "host device %d: acquired sampling ownership", host_index);
  return 1;
}

/* Publish the sample just taken so standbys can skip NVML entirely. The stamp
 * goes last with release ordering; a reader acquire-loads it first. */
static void sm_publish_sample(int host_index) {
  if (g_sm_node == NULL) {
    return;
  }
  sm_node_dev_t *d = &g_sm_node->devices[host_index];
  int64_t now = monotonic_ns();

  /* Publish the cadence we are actually achieving, so standbys can scale their
   * staleness limit to it rather than to an assumed ~100ms (see
   * sm_owner_cadence_ns). Measured from this process's own previous publish;
   * skipped on the first one, and whenever ownership has just changed hands,
   * because the gap across a handover reflects the takeover, not the cadence. */
  int64_t prev = g_sm_last_publish_ns[host_index];
  if (prev != 0 && now > prev) {
    __atomic_store_n(&d->sample_interval_ns, now - prev, __ATOMIC_RELAXED);
  }
  g_sm_last_publish_ns[host_index] = now;

  d->s_user_current      = top_results[host_index].user_current;
  d->s_sys_current       = top_results[host_index].sys_current;
  d->s_sys_process_num   = top_results[host_index].sys_process_num;
  d->s_external_proc_num = top_results[host_index].external_process_num;
  d->s_sample_ts         = top_results[host_index].sample_ts;
  __atomic_store_n(&d->sample_published_ns, now, __ATOMIC_RELEASE);
}

/* Load the owner's sample into this process's top_results. Returns 0 if there
 * is no sample yet or it is too old to trust, in which case the caller samples
 * for itself -- that is the backstop for an owner that holds the lock but has
 * stopped making progress, which a lock alone cannot detect. */
static int sm_load_published_sample(int host_index) {
  if (g_sm_node == NULL) {
    return 0;
  }
  sm_node_dev_t *d = &g_sm_node->devices[host_index];
  int64_t published = __atomic_load_n(&d->sample_published_ns, __ATOMIC_ACQUIRE);
  if (published == 0 ||
      monotonic_ns() - published > sm_owner_cadence_ns(d) * SM_SAMPLE_STALE_BEATS) {
    return 0;
  }
  /* Plain reads: these are heuristic counters feeding a control loop that is
   * already fed by a 1-second NVML average, so a torn-by-one-cycle field is
   * indistinguishable from ordinary sampling jitter. */
  top_results[host_index].user_current         = d->s_user_current;
  top_results[host_index].sys_current          = d->s_sys_current;
  top_results[host_index].sys_process_num      = d->s_sys_process_num;
  top_results[host_index].external_process_num = d->s_external_proc_num;
  top_results[host_index].sample_ts            = d->s_sample_ts;
  top_results[host_index].valid                = 1;
  return 1;
}


static int device_pid_is_self(unsigned int device_pid, int local);
int check_device_pid_in_host_cgroup_container(unsigned int device_pid, self_cgroup_t *self);
int check_device_pid_in_ordered_container_pids(unsigned int device_pid, const int *container_pids, int pids_size);
int check_device_pid_in_local_container_pid(unsigned int device_pid, self_cgroup_t *self);

void vgpu_sm_vk_submit(int host_index) {
  if (host_index < 0 || host_index >= MAX_DEVICE_COUNT) {
    return;
  }
  __atomic_add_fetch(&g_vk_submits[host_index], 1, __ATOMIC_RELAXED);
  /* The process's CUDA launches pay for the card while they run; its reading,
   * which the price comes from, holds them too. Threads submitting together
   * may race on g_vk_cuda: the worst is a submit charged or spared once more
   * than the window says. */
  int launched = __atomic_exchange_n(&g_cuda_launched[host_index].launched, 0, __ATOMIC_RELAXED);
  if (sm_vk_cuda_covers(&g_vk_cuda[host_index], launched, monotonic_ns())) {
    return;
  }
  rate_limiter(__atomic_load_n(&g_vk_tokens[host_index], __ATOMIC_RELAXED), host_index);
}

/* Is this sample, as NVML lists it, this process? First the container test of
 * the mode, then the self test -- in this order, exactly as the memory
 * accounting does for its own usage (accumulate_used_memory, charge_process).
 * The self test alone is not enough where NVML lists host pids: it compares
 * the innermost pid, and another container's process with the same pid in
 * its own namespace (PID 1, a container's entrypoint, in every pod) would
 * pass for this one, its utilization charged to our submits. */
static int sm_vk_sample_is_self(unsigned int pid, int mode, self_cgroup_t *cg, const int *pids,
                                int pids_size) {
  int open_kernel = (mode & OPEN_KERNEL_COMPATIBILITY_MODE) == OPEN_KERNEL_COMPATIBILITY_MODE;
  if ((mode & SESSION_COMPATIBILITY_MODE) == SESSION_COMPATIBILITY_MODE) {
    return check_device_pid_in_ordered_container_pids(pid, pids, pids_size) == 0 &&
           device_pid_is_self(pid, 1);
  }
  if ((mode & CLIENT_COMPATIBILITY_MODE) == CLIENT_COMPATIBILITY_MODE) {
    if (check_device_pid_in_ordered_container_pids(pid, pids, pids_size) == 0) {
      return device_pid_is_self(pid, 0);
    }
    return open_kernel && check_device_pid_in_local_container_pid(pid, cg) == 0 && device_pid_is_self(pid, 1);
  }
  if ((mode & CGROUPV2_COMPATIBILITY_MODE) == CGROUPV2_COMPATIBILITY_MODE ||
      (mode & CGROUPV1_COMPATIBILITY_MODE) == CGROUPV1_COMPATIBILITY_MODE) {
    if (check_device_pid_in_host_cgroup_container(pid, cg) == 0) {
      return device_pid_is_self(pid, 0);
    }
    return open_kernel && check_device_pid_in_local_container_pid(pid, cg) == 0 && device_pid_is_self(pid, 1);
  }
  if (open_kernel) {
    return check_device_pid_in_local_container_pid(pid, cg) == 0 && device_pid_is_self(pid, 1);
  }
  return mode == HOST_COMPATIBILITY_MODE && device_pid_is_self(pid, 1);
}

/* This process's own utilization sample on the device, folded into the cost
 * once per new sample. */
static void sm_vk_self_sample(int host_index, nvmlDevice_t dev) {
  int64_t now = monotonic_ns();
  if (now - g_vk_self_query_ns[host_index] < SM_VK_SELF_QUERY_NS) {
    return;
  }
  g_vk_self_query_ns[host_index] = now;
  nvmlProcessUtilizationSample_t samples[MAX_PIDS];
  unsigned int count = MAX_PIDS;
  struct timeval tv;
  gettimeofday(&tv, NULL);
  uint64_t since = sm_vk_query_since(&g_vk_cost[host_index],
                                     (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec);
  if (get_process_utilization_samples(dev, samples, &count, since) != NVML_SUCCESS) {
    return;
  }
  int mode = g_vgpu_config->compatibility_mode;
  self_cgroup_t cg;
  self_cgroup_init(&cg, (mode & CGROUPV1_COMPATIBILITY_MODE) == CGROUPV1_COMPATIBILITY_MODE);
  int pids[MAX_PIDS];
  int pids_size = 0;
  if ((mode & SESSION_COMPATIBILITY_MODE) == SESSION_COMPATIBILITY_MODE ||
      (mode & CLIENT_COMPATIBILITY_MODE) == CLIENT_COMPATIBILITY_MODE) {
    pids_size = MAX_PIDS;
    get_container_pids_by_filepath(CONTAINER_PIDS_CONFIG_FILE_PATH, pids, &pids_size, 0);
  }
  uint64_t submits = __atomic_load_n(&g_vk_submits[host_index], __ATOMIC_RELAXED);
  int found = 0;
  for (unsigned int i = 0; i < count; i++) {
    if (!sm_vk_sample_is_self(samples[i].pid, mode, &cg, pids, pids_size)) {
      continue;
    }
    found = 1;
    (void)sm_vk_cost_sample(&g_vk_cost[host_index], samples[i].timeStamp,
                            (int)GET_VALID_VALUE(samples[i].smUtil), submits);
  }
  /* Submitting for a while and never in the samples: the cost stays unknown
   * and the submits go uncharged. Say so once. */
  if (!found && submits > 0 && ++g_vk_self_missing[host_index] == 10) {
    LOGGER(WARNING, "host device %d: this process is not in the NVML utilization samples; "
                    "its Vulkan submits are not charged", host_index);
  }
}

/* The price of one submit for this cycle: the cost at the container's
 * current tokens per point -- the published share for the target the
 * controller works to (hard_core, or the soft path's up_limit). */
static void sm_vk_reprice(int host_index, const device_t *dcfg) {
  int64_t share;
  int up_limit;
  if (g_sm_node != NULL) {
    share = __atomic_load_n(&g_sm_node->devices[host_index].share, __ATOMIC_ACQUIRE);
    up_limit = g_sm_node->devices[host_index].up_limit;
  } else {
    share = shares[host_index];
    up_limit = up_limits[host_index];
  }
  int target = dcfg->hard_limit ? dcfg->hard_core : up_limit;
  __atomic_store_n(&g_vk_tokens[host_index],
                   sm_vk_tokens(sm_vk_cost(&g_vk_cost[host_index]), share, target, SM_VK_CYCLE_MS,
                                g_total_cuda_cores[host_index]),
                   __ATOMIC_RELAXED);
}

static void *utilization_watcher(void *arg) {
  batch_t *batch = (batch_t *)arg;
  LOGGER(VERBOSE, "start %s batch code %d", __FUNCTION__, batch->batch_code);
  LOGGER(VERBOSE, "batch code %d, start index %d, end index %d", batch->batch_code, batch->start_index, batch->end_index);

  int host_indexes[MAX_DEVICE_COUNT] = {0};
  /* Devices of this batch whose watching this thread claimed: a device that
   * another watcher of this process already watches (CUDA and the Vulkan
   * layer can both reach it) is left to that one, or two controllers would
   * refill one bucket. */
  int watched[MAX_DEVICE_COUNT] = {0};
  int watched_count = 0;

  int host_index, cuda_index;
  for (cuda_index = batch->start_index; cuda_index < batch->end_index; cuda_index++) {
    host_index = batch->vk_host >= 0 ? batch->vk_host : get_host_device_index_by_cuda_device(cuda_index);
    host_indexes[cuda_index] = host_index;
    if (!sm_watch_claim(host_index)) {
      LOGGER(VERBOSE, "batch code %d: host device %d already watched", batch->batch_code, host_index);
      continue;
    }
    watched[cuda_index] = 1;
    watched_count++;

    is[host_index] = 0;
    shares[host_index] = 0;
    g_delta_mark_valid[host_index] = 0;
    memset(&g_delta_est[host_index], 0, sizeof(g_delta_est[host_index]));
    g_delta_sample_ts[host_index] = 0;
    g_sample_seen_ts[host_index] = 0;
    g_sample_seen_ns[host_index] = 0;
    sys_frees[host_index] = 0;
    avg_sys_frees[host_index] = 0;
    pre_external_process_nums[host_index] = 0;
    up_limits[host_index] = get_device_flag(host_index, hard_core);
    top_results[host_index].user_current = 0;
    top_results[host_index].sys_current = 0;
    top_results[host_index].valid = 0;
    top_results[host_index].sys_process_num = 0;
    top_results[host_index].external_process_num = 0;
    top_results[host_index].sample_ts = 0;
  }
  if (watched_count == 0) {
    return NULL;
  }
  int dev_count = batch->end_index - batch->start_index;
  struct timespec wait = {
    .tv_sec = 0,
    .tv_nsec = 100 / dev_count * MILLISEC,
  };
  /* Minimum sleep when the abstime deadline has already passed (overrun), to
   * stop a busy loop. Kept below `wait` (dev_count <= MaxBatchSize=4 => wait >=
   * 25ms) so it never throttles the normal cadence; matches TIME_TICK. */
  const int64_t MIN_WATCHER_SLEEP_NS = 10 * (int64_t)MILLISEC;
  /* Absolute-time cadence: clock_nanosleep(TIMER_ABSTIME) against a monotonic
   * grid keeps the sampling period drift-free -- a relative nanosleep(&wait)
   * silently adds each cycle's processing time to the period. first_cycle runs
   * the whole batch immediately (no sleep) so a freshly-started watcher
   * publishes its first sample without a startup delay; the grid is anchored to
   * "now" right after that first pass. */
  struct timespec next_wakeup;
  int first_cycle = 1;
  device_t dcfg;
  while (1) {
    for (cuda_index = batch->start_index; cuda_index < batch->end_index; cuda_index++) {
      if (likely(!first_cycle)) {
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        int64_t remaining_ns = (int64_t)(next_wakeup.tv_sec - now_ts.tv_sec) * 1000000000LL
                             + (next_wakeup.tv_nsec - now_ts.tv_nsec);
        if (unlikely(remaining_ns < MIN_WATCHER_SLEEP_NS)) {
          /* At/behind the deadline: sleep a fixed minimum instead of letting
           * clock_nanosleep(TIMER_ABSTIME) return immediately on a past deadline
           * -- a persistently overrunning watcher would otherwise busy-loop and
           * burn CPU. next_wakeup stays on the grid, so once processing catches
           * up remaining_ns goes positive again and the drift-free cadence
           * re-syncs on its own (no one-shot catch-up burst). */
          struct timespec floor_ts = { .tv_sec = 0, .tv_nsec = MIN_WATCHER_SLEEP_NS };
          nanosleep(&floor_ts, NULL);
        } else {
          clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_wakeup, NULL);
        }
        next_wakeup.tv_nsec += wait.tv_nsec;
        if (next_wakeup.tv_nsec >= 1000000000L) {
          next_wakeup.tv_sec += next_wakeup.tv_nsec / 1000000000L;
          next_wakeup.tv_nsec %= 1000000000L;
        }
      }
      host_index = host_indexes[cuda_index];
      if (unlikely(!watched[cuda_index])) continue;
      /* For logs only: -1 for a device attached without CUDA. */
      int log_cuda_index = batch->vk_host >= 0 ? -1 : cuda_index;
      /* One tear-free config snapshot per device per cycle: every core_limit /
       * hard_limit / hard_core / soft_core read in this loop body uses it, so a
       * concurrent Go ModifyDevice can never split this cycle's decisions across
       * an old and a new config. One-cycle staleness is fine for a watcher. */
      dcfg = get_device_snapshot(host_index);

      /* Before every `continue` below, deliberately. Region identity has
       * nothing to do with sampling, core_limit, or who won the refill, and
       * gating it on any of them leaves real configurations unchecked: a
       * container with memory_limit but core_limit off skips this loop body
       * entirely, and that is exactly the case where the vmem ledger matters
       * and SM limiting does not. Self-rate-limited to one stat per second per
       * process, so calling it per device costs an atomic load and a compare.
       * Not on the launch path. */
      shared_regions_check_identity();

      // Skip GPU without core limit enabled
      if (!dcfg.core_limit) continue;

      /* Sample only if we own sampling for this device, or if the owner's
       * published sample has gone stale. A standby in steady state pays one
       * non-blocking fcntl plus one shared read here, and no NVML call at all
       * -- which is the point: N processes polling nvmlDeviceGetProcessUtilization
       * every ~100ms is exactly the call pattern the driver handles worst. */
      nvmlReturn_t sample = NVML_SUCCESS;
      if (sm_sampling_claim(host_index)) {
        sample = get_used_gpu_utilization(&top_results[host_index], log_cuda_index, host_index, nvml_devices[host_index]);
        if (sample == NVML_SUCCESS) {
          sm_publish_sample(host_index);
        } else if (sample != NVML_ERROR_NOT_FOUND && g_sm_node != NULL) {
          __atomic_store_n(&g_sm_node->devices[host_index].sample_published_ns, 0, __ATOMIC_RELEASE);
          g_sm_last_publish_ns[host_index] = 0;
        }
      } else if (!sm_load_published_sample(host_index)) {
        /* Owner holds the lock but has stopped publishing -- alive and stuck,
         * which the lock cannot express. Sample for ourselves so the bucket
         * keeps being replenished. Refill stays gated by the CAS below, so
         * this cannot double-supply even if several standbys do it at once. */
        sample = get_used_gpu_utilization(&top_results[host_index], log_cuda_index, host_index, nvml_devices[host_index]);
      }

      if (sample != NVML_SUCCESS && sample != NVML_ERROR_NOT_FOUND) {
        /* An outage is not idle time for the no-sample deadlock breaker. */
        g_sample_seen_ns[host_index] = 0;
        if (__atomic_load_n(&g_vk_active[host_index], __ATOMIC_RELAXED) &&
            __atomic_load_n(&g_vk_tokens[host_index], __ATOMIC_RELAXED) == 0 &&
            dcfg.hard_core < 100) {
          /* A cold Vulkan process has no measured submit cost yet. Charge
           * one startup refill per submit until sampling can price it. */
          __atomic_store_n(&g_vk_tokens[host_index], sm_startup_share(host_index, dcfg.hard_core),
                           __ATOMIC_RELAXED);
        }
        if (sm_try_claim_refill(host_index)) {
          sm_ctl_load(host_index);
          int64_t applied = refill_without_sample(host_index, dcfg.hard_core);
          if (g_delta_mark_valid[host_index]) delta_mark_refill(host_index, applied);
          sm_ctl_publish(host_index);
        }
        continue;
      }
      if (!top_results[host_index].valid && !sm_waiting_for_tokens(host_index)) continue;

      /* Invalidate per-cycle exclusivity memo so the FIRST debounced
       * predicate call this iteration recomputes from fresh sampling
       * data (and advances the streak / flip FSM at most once per
       * watcher cycle, regardless of how many code paths consult it). */
      g_excl_memo_valid[host_index] = 0;

      int64_t mono = monotonic_ns();
      if (top_results[host_index].sample_ts != g_sample_seen_ts[host_index] ||
          g_sample_seen_ns[host_index] == 0) {
        g_sample_seen_ts[host_index] = top_results[host_index].sample_ts;
        g_sample_seen_ns[host_index] = mono;
      }

      /* Vulkan submits of this process: keep their cost and price current.
       * Every process prices its own, winner of the refill or not. */
      if (__atomic_load_n(&g_vk_active[host_index], __ATOMIC_RELAXED)) {
        sm_vk_self_sample(host_index, nvml_devices[host_index]);
        sm_vk_reprice(host_index, &dcfg);
      }

      /* Sampling above happens in every process (metrics and logs want it);
       * from here down is the controller, and exactly one process per cycle
       * gets to run it. A no-op when the bucket is per-process. */
      if (!sm_try_claim_refill(host_index)) {
        continue;
      }
      sm_ctl_load(host_index);
      /* A launch waits on the bucket (throttled -- a debt alone may just be a
       * long kernel's overdraw before an idle stretch, and ramping then would
       * bank share for the next burst), yet no new sample for two periods: the
       * GPU idles because we hold it, and the driver stops sampling an idle
       * process. The last reading then stays in place for good -- an estimate
       * rounded to 0 at a 2% target held share at 0 against a stale 8 with the
       * bucket at -1 (RTX 3090, persist kernels, hung 25 minutes). The reading
       * is 0, and the estimate has nothing current to pair it with: start it
       * over, so the cold-start ramp refills and the kernels it lets through
       * bring samples back. */
      if (top_results[host_index].valid &&
          __atomic_load_n(sm_throttled_of(host_index), __ATOMIC_RELAXED) != 0 &&
          mono - g_sample_seen_ns[host_index] > SM_SAMPLE_SILENT_NS) {
        /* The sample period belongs to the GPU, not the workload: keep it,
         * or the silence becomes the first period after samples return. */
        int32_t period_ms = g_delta_est[host_index].period_ms;
        memset(&g_delta_est[host_index], 0, sizeof(g_delta_est[host_index]));
        g_delta_est[host_index].period_ms = period_ms;
        top_results[host_index].user_current = 0;
        top_results[host_index].sys_current = 0;
      }
      g_delta_sample_ts[host_index] = top_results[host_index].sample_ts;
      g_delta_device_reading[host_index] = top_results[host_index].sys_current;

      sys_frees[host_index] = MAX_UTILIZATION - top_results[host_index].sys_current;

      /* Read-and-clear once per cycle (before either branch, so it never goes
       * stale): did any launch on this device throttle since we last looked?
       * Must sit inside the winner's block -- a non-winner clearing the shared
       * flag would swallow the signal the winner needs to see. */
      int throttled = __atomic_exchange_n(sm_throttled_of(host_index), 0, __ATOMIC_RELAXED);

      if (dcfg.hard_limit) {
        /* Anti-jitter soft-start. Uses the RAW predicate (no debounce): this
         * bypass must react instantly to a freshly-started workload's util
         * ramp, and a misfire is harmless since hard_limit can't exceed
         * hard_core anyway. The bypass freezes shares[] (skipping the
         * accumulating path via continue) so the bucket doesn't pre-fill to
         * g_total during an idle/model-load phase -- otherwise the first
         * heavy kernels would burst from a full bucket and get cut.
         *
         * Gated on `!throttled`: if the workload is actually hitting the
         * throttle, low util means starvation, not idleness, and clamping
         * would pin it near zero forever (fatal on small-SM GPUs, observed
         * util stuck <1%) -- so fall through to the accumulating path instead.
         *
         * Threshold floored at 1: up_limit/10 truncates to 0 below hard_core
         * 10, which would disable the bypass and let the idle-phase
         * accumulate path pre-fill the bucket, causing the first kernels to
         * burst past the limit (observed: hard_core=8, util jumped to ~15). */
        int low_util_thr = up_limits[host_index] / 10;
        if (low_util_thr < 1) low_util_thr = 1;
        if (host_index_is_exclusive_raw(host_index)
            && top_results[host_index].user_current < low_util_thr
            && !throttled) {
          int64_t bypass_target = delta(dcfg.hard_core, top_results[host_index].user_current, shares[host_index], host_index);
          if (g_sm_node != NULL) {
            /* A plain store would erase tokens other processes CAS-deducted
             * between our read and our write -- tokens conjured back into the
             * bucket, i.e. over-launch. Express the same intent ("bring the
             * bucket to target") as a delta applied through change_token's CAS
             * loop, which commutes with concurrent deductions.
             *
             * The per-process branch below keeps the literal store: with one
             * bucket per process the switch is off, and off must mean bit-for-
             * bit the old behaviour. */
            volatile int64_t *bucket = sm_bucket_of(host_index);
            int64_t cur = __atomic_load_n(bucket, __ATOMIC_RELAXED);
            delta_mark_refill(host_index,
                              change_token(bypass_target - cur, refill_ceiling(host_index, NULL), 0, host_index));
          } else {
            /* Plain store, so no applied delta to add: the store itself is the
             * mark. Racing launches are lost here anyway (historical path). */
            int64_t ceiling = refill_ceiling(host_index, NULL);
            if (bypass_target > ceiling) bypass_target = ceiling;
            g_dev_hot[host_index].cur_cuda_cores = bypass_target;
            g_delta_mark[host_index] = bypass_target;
            g_delta_mark_valid[host_index] = 1;
          }
          /* The controller ran, so it may have advanced its estimate or the
           * exclusivity FSM. Publish before the continue or those advances are
           * lost and the next winner recomputes from stale state. */
          sm_ctl_publish(host_index);
          continue;
        }
        shares[host_index] = delta(dcfg.hard_core, top_results[host_index].user_current, shares[host_index], host_index);
      } else {
        if (pre_external_process_nums[host_index] != top_results[host_index].external_process_num) {
          /* A NEW external process arrived (count grew) -> reset to
           * hard_core so all competitors negotiate from the same floor.
           * V2.1: compare external_process_num instead of sys_process_num
           * so our own intra-container fork (DataLoader workers,
           * torch.distributed ranks) does NOT trigger a reset against
           * ourselves. Strict counting in get_used_gpu_utilization means
           * NVIDIA driver threads ARE counted as external -- but they
           * appear once at startup and stay, so they only ever trigger
           * a single initial reset (which is harmless: we'd just been
           * at hard_core anyway). */
          if (pre_external_process_nums[host_index] < top_results[host_index].external_process_num) {
            soft_reset_to_hard(host_index, dcfg.hard_core,
                               !host_index_is_exclusive_debounced(host_index));
          }
          pre_external_process_nums[host_index] = top_results[host_index].external_process_num;
        }

        /* 1. Device is exclusively used by us (no external Pod competing).
         *    Allocate cuda cores up to soft_core for burst headroom.
         *
         * 2. Another Pod is actively burning SM on this device. First,
         *    change up_limit of this process according to historical
         *    resource utilization. Second, allocate cuda cores according
         *    to the changed limit value.
         *
         * Use the DEBOUNCED predicate: the burst grants exclusive access
         * to all of soft_core which directly squeezes any external Pod,
         * so we MUST be confident (g_dynamic_config.excl_debounce_cycles consecutive
         * agreeing observations) before flipping into burst mode. The
         * debounced FSM also drops g_lost_exclusivity_pending when it
         * flips back, which the else branch consumes to give the burst
         * headroom back via reset. */
        if (host_index_is_exclusive_debounced(host_index)) {
          up_limits[host_index] = dcfg.soft_core;
          shares[host_index] = delta(up_limits[host_index], top_results[host_index].user_current, shares[host_index], host_index);
        } else {
          /* Lost-exclusivity reset (V2.1 option ①). When the debounced
           * FSM flipped true->false (we no longer have the card to
           * ourselves), give back any soft_core burst headroom we'd
           * grabbed by resetting up_limits to hard_core and re-starting
           * the elastic ramp. One-shot: consume the flag. */
          if (g_lost_exclusivity_pending[host_index]) {
            soft_reset_to_hard(host_index, dcfg.hard_core, 1);
            g_lost_exclusivity_pending[host_index] = 0;
          }
          is[host_index]++;
          avg_sys_frees[host_index] += sys_frees[host_index];
          if (is[host_index] % SOFT_ADJUST_INTERVAL == 0) {
            /* Symmetric ramp: if we've been seeing headroom, climb toward
             * soft_core (V1 behaviour, kept); if we've been seeing pressure
             * AND we previously climbed past hard_core, give some back. */
            int avg = avg_sys_frees[host_index] * 2 / SOFT_ADJUST_INTERVAL;
            int step = dcfg.hard_core / 10;
            /* Integer division truncates to 0 for hard_core < 10, which would
             * freeze up_limits (never climbs to soft_core, never steps back).
             * Floor at 1 so the elastic ramp still moves for small limits. */
            if (step < 1) step = 1;
            int soft = dcfg.soft_core;
            int hard = dcfg.hard_core;
            if (avg > g_dynamic_config.usage_threshold) {
              /* Headroom available -> climb (capped at soft_core). */
              up_limits[host_index] = up_limits[host_index] + step > soft
                                      ? soft
                                      : up_limits[host_index] + step;
            } else if (avg < g_dynamic_config.usage_threshold
                       && up_limits[host_index] > hard) {
              /* Sustained pressure AND we'd previously climbed past
               * hard_core -> step back down. Strictly floored at
               * hard_core: never go below the user's guaranteed share,
               * even briefly. The "> hard" gate matters because before
               * V2.1 there was no down path, so up_limits is always
               * >= hard_core; we keep that invariant explicit. */
              up_limits[host_index] = up_limits[host_index] - step < hard
                                      ? hard
                                      : up_limits[host_index] - step;
            }
            is[host_index] = 0;
          }
          avg_sys_frees[host_index] = is[host_index] % (SOFT_ADJUST_INTERVAL / 2) == 0 ? 0 : avg_sys_frees[host_index];
          shares[host_index] = delta(up_limits[host_index], top_results[host_index].user_current, shares[host_index], host_index);
        }
      }
      int64_t refill_lo = 0;
      int64_t refill_hi = refill_ceiling(host_index, &refill_lo);
      delta_mark_refill(host_index,
                        change_token(shares[host_index], refill_hi, refill_lo, host_index));
      sm_ctl_publish(host_index);
      if ((g_share_log_tick[host_index]++ % WATCHER_UTIL_LOG_STRIDE) == 0) {
        g_share_log_tick[host_index] = 1;
        LOGGER(DETAIL, "cuda device: %d, host device: %d, user util: %d, up_limit: %d, share: %ld, curr core: %ld (1/%d sampled)", log_cuda_index, host_index,
               top_results[host_index].user_current, up_limits[host_index], shares[host_index], *sm_bucket_of(host_index), WATCHER_UTIL_LOG_STRIDE);
      }
    }
    if (unlikely(first_cycle)) {
      /* First pass ran with no sleeps; anchor the steady-state grid to now so
       * the next pass sleeps a whole interval rather than racing to catch up. */
      first_cycle = 0;
      clock_gettime(CLOCK_MONOTONIC, &next_wakeup);
      next_wakeup.tv_nsec += wait.tv_nsec;
      if (next_wakeup.tv_nsec >= 1000000000L) {
        next_wakeup.tv_sec += next_wakeup.tv_nsec / 1000000000L;
        next_wakeup.tv_nsec %= 1000000000L;
      }
    }
  }
}

/* ====================================================================== *
 *  GAP-path SM throttle helpers                                           *
 *  See docs/sm_core_limit_gap_throttle_design.md                          *
 * ====================================================================== */

static inline int64_t monotonic_ns(void) {
  struct timespec ts;
#ifdef CLOCK_MONOTONIC_COARSE
  // Compile time: Only attempt COARSE on platforms with defined macros
  // Runtime: Very old kernel may have defined macros but syscall returns EINVAL
  if (__builtin_expect(clock_gettime(CLOCK_MONOTONIC_COARSE, &ts) == 0, 1)) {
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
  }
#endif
  // Fallback path: COARSE unavailable or failed
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* Current effective duty-cycle target (percent) for the GAP path:
 *   0      -> limiting disabled, no throttle
 *   1..99  -> throttle to this percentage
 *   >=100  -> currently allowed to burst at full speed, no throttle
 * In soft mode it follows the watcher's live elastic limit (up_limits[]), so
 * the GAP path inherits soft_core burst/back-off behaviour; in hard mode it
 * is the static hard_core. Lock-free read of an int snapshot is intentional. */
static int gap_effective_dc(int host_index) {
  device_t d = get_device_snapshot(host_index);
  if (!d.core_limit) return 0;
  if (d.hard_limit)  return d.hard_core;
  /* With a shared bucket the controller runs in ONE process per cycle, so this
   * process's private up_limits[] is only as fresh as the last cycle it won --
   * and a process that keeps losing may never refresh it at all. Reading the
   * container-wide value keeps every process's GAP throttle on the same limit
   * the controller actually converged to. Relaxed: a stale-by-one-cycle int is
   * fine for a duty-cycle target, which is why the private read was already
   * lock-free. */
  int t = g_sm_node ? __atomic_load_n(&g_sm_node->devices[host_index].up_limit,
                                      __ATOMIC_RELAXED)
                    : up_limits[host_index];
  if (t <= 0) t = d.hard_core;   /* watcher not warmed up yet -> guarantee floor */
  return t;
}

/* Lazily create the per-device cuEvent pair. Requires a current context
 * (guaranteed at a launch site, cuCtxGetDevice has succeeded). Caller holds
 * g_gap_lock[host_index]. */
static int gap_events_ensure(int host_index) {
  if (g_gap_evt_ready[host_index]) return 1;
  CUresult r1 = CUDA_INTERNAL_CALL(cuda_library_entry, cuEventCreate,
                                   &g_gap_start[host_index], CU_EVENT_DEFAULT);
  CUresult r2 = CUDA_INTERNAL_CALL(cuda_library_entry, cuEventCreate,
                                   &g_gap_end[host_index], CU_EVENT_DEFAULT);
  if (r1 != CUDA_SUCCESS || r2 != CUDA_SUCCESS) {
    LOGGER(VERBOSE, "host device %d: gap cuEventCreate failed (%d/%d)",
           host_index, r1, r2);
    return 0;
  }
  g_gap_evt_ready[host_index] = 1;
  return 1;
}

/* Determine whether the stream is in capture, return 1 if yes, return 0 if no.
 *
 * `ptsz` selects which cuStreamIsCapturing entry point to query through, and
 * must match the family of the hook that received hStream: the two disagree on
 * which default stream hStream==0 denotes, so a _ptsz hook querying through the
 * legacy entry point would inspect the wrong stream. Callers that are compiled
 * per-build pass __CUDA_API_IS_PTSZ; the fixed _ptsz hooks pass 1. */
static int stream_is_capturing(CUstream stream, int ptsz) {
  cuda_entry_enum_t sym = ptsz ? CUDA_ENTRY_ENUM(cuStreamIsCapturing_ptsz)
                               : CUDA_ENTRY_ENUM(cuStreamIsCapturing);
  /* Prefer the matching family, but fall back to its sibling if the driver only
   * exports one: the two differ solely in how hStream==0 is resolved, so an
   * imprecise answer still beats assuming "not capturing" and injecting a UVA
   * allocation into a live capture. */
  if (!cuda_library_entry[sym].fn_ptr) {
    sym = ptsz ? CUDA_ENTRY_ENUM(cuStreamIsCapturing)
               : CUDA_ENTRY_ENUM(cuStreamIsCapturing_ptsz);
  }
  // The old driver cuStreamIsCapturing does not exist, and there is no capture function at this time.
  if (!cuda_library_entry[sym].fn_ptr) {
    return 0;
  }
  CUstreamCaptureStatus cap = CU_STREAM_CAPTURE_STATUS_NONE;
  CUresult ret = ((CUresult (*)(CUstream, CUstreamCaptureStatus *))
                  cuda_library_entry[sym].fn_ptr)(stream, &cap);
  if (ret != CUDA_SUCCESS) {
    // When the call result is unsuccessful, it is conservatively judged as being in capture
    return 1;
  }
  return (cap != CU_STREAM_CAPTURE_STATUS_NONE) ? 1 : 0;
}

extern CUresult _cuCtxPushCurrent(CUcontext ctx);
extern CUresult _cuCtxPopCurrent(CUcontext *pctx);

/* The context hStream belongs to, or NULL. Same restriction as stream_device(). */
static CUcontext stream_context(CUstream stream, int ptsz) {
  cuda_entry_enum_t sym = ptsz ? CUDA_ENTRY_ENUM(cuStreamGetCtx_ptsz) : CUDA_ENTRY_ENUM(cuStreamGetCtx);
  CUcontext ctx = NULL;
  if (!cuda_library_entry[sym].fn_ptr ||
      ((CUresult (*)(CUstream, CUcontext *))cuda_library_entry[sym].fn_ptr)(stream, &ctx) != CUDA_SUCCESS) {
    return NULL;
  }
  return ctx;
}

/* The device hStream belongs to, or -1 if that can't be established.
 *
 * NEVER while a capture involves the stream: there cuStreamGetDevice answers
 * CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED (V100, drivers 570 and 580) and
 * cuStreamGetCtx does on older ones (550, whose libcuda has no
 * cuStreamGetDevice at all), and either way the failed call has already
 * invalidated the capture -- falling back on the error would be too late. See
 * capture_reg_stream_device() for the value to use during a capture.
 *
 * So it goes through the stream's context, which works on every driver measured
 * (V100 550, 570, 580, RTX 5090 595), with a capture open elsewhere as well.
 * cuStreamGetDevice only stands in if that fails: it is absent in 550, and on an idle
 * stream with a capture open elsewhere it is measured only on 595. */
static int stream_device(CUstream stream, int ptsz) {
  CUdevice device = -1;
  CUcontext ctx = stream_context(stream, ptsz), popped = NULL;
  if (ctx != NULL && _cuCtxPushCurrent(ctx) == CUDA_SUCCESS) {
    CUresult ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
    _cuCtxPopCurrent(&popped);
    return ret == CUDA_SUCCESS ? (int)device : -1;
  }
  cuda_entry_enum_t sym = ptsz ? CUDA_ENTRY_ENUM(cuStreamGetDevice_ptsz)
                               : CUDA_ENTRY_ENUM(cuStreamGetDevice);
  if (cuda_library_entry[sym].fn_ptr == NULL ||
      ((CUresult (*)(CUstream, CUdevice *))cuda_library_entry[sym].fn_ptr)(stream, &device) != CUDA_SUCCESS) {
    return -1;
  }
  return (int)device;
}

/* Graph currently being captured into by hStream, or NULL if that can't be
 * established. `ptsz` selects the entry-point family, same reason as in
 * stream_is_capturing(). Only _v2/_v3 report the graph mid-capture; a driver
 * exporting nothing newer leaves it unidentifiable, and the caller must then
 * decline to charge the allocation -- a charge that can't be attributed to a
 * graph can never be retired by cuStreamEndCapture, permanently overstating
 * usage. Status is accepted as anything but NONE (not just ACTIVE), since
 * the handle is only used as an identity key and never dereferenced, and an
 * INVALIDATED capture still needs its charge retired. */
static CUgraph stream_capture_graph(CUstream stream, int ptsz) {
  CUstreamCaptureStatus cap = CU_STREAM_CAPTURE_STATUS_NONE;
  cuuint64_t id = 0;
  CUgraph graph = NULL;
  const CUgraphNode *deps = NULL;
  size_t num_deps = 0;
  CUresult ret;

  cuda_entry_enum_t v3 = ptsz ? CUDA_ENTRY_ENUM(cuStreamGetCaptureInfo_v3_ptsz)
                              : CUDA_ENTRY_ENUM(cuStreamGetCaptureInfo_v3);
  if (cuda_library_entry[v3].fn_ptr) {
    const CUgraphEdgeData *edges = NULL;
    ret = ((CUresult (*)(CUstream, CUstreamCaptureStatus *, cuuint64_t *, CUgraph *,
                         const CUgraphNode **, const CUgraphEdgeData **, size_t *))
           cuda_library_entry[v3].fn_ptr)(stream, &cap, &id, &graph, &deps, &edges, &num_deps);
    if (ret == CUDA_SUCCESS && cap != CU_STREAM_CAPTURE_STATUS_NONE) {
      return graph;
    }
    return NULL;
  }

  cuda_entry_enum_t v2 = ptsz ? CUDA_ENTRY_ENUM(cuStreamGetCaptureInfo_v2_ptsz)
                              : CUDA_ENTRY_ENUM(cuStreamGetCaptureInfo_v2);
  if (cuda_library_entry[v2].fn_ptr) {
    ret = ((CUresult (*)(CUstream, CUstreamCaptureStatus *, cuuint64_t *, CUgraph *,
                         const CUgraphNode **, size_t *))
           cuda_library_entry[v2].fn_ptr)(stream, &cap, &id, &graph, &deps, &num_deps);
    if (ret == CUDA_SUCCESS && cap != CU_STREAM_CAPTURE_STATUS_NONE) {
      return graph;
    }
  }
  return NULL;
}

/* Captures in progress: origin stream -> graph, recorded when the capture
 * begins. cuStreamEndCapture cannot look the graph up itself once a capture is
 * invalidated -- the driver then reports the status but leaves the graph
 * unwritten, and ends the capture with no graph either (RTX 3080, driver 595)
 * -- so the charges such a capture made would have no key to be retired by.
 * Growable (include/slot_table.h). If a capture cannot be recorded, out of
 * memory, it only loses that bookkeeping and falls back to the lookup at end of
 * capture and to the current context for its device.
 *
 * The default per-thread stream is one handle shared by every thread, so it
 * is keyed by thread too. */
typedef struct {
  slot_header_t h;       /* stream, plus the thread for the per-thread stream */
  CUgraph graph;
  CUcontext ctx;         /* current when the capture began */
  CUcontext stream_ctx;  /* the stream's, which need not be that one; NULL unknown */
  int stream_dev;        /* the stream's device; -1 unknown */
} capture_reg_t;
/* What can only be asked of a stream before it begins a capture: see stream_device(). */
typedef struct {
  int dev;
  CUcontext ctx;
} capture_origin_t;

static slot_table_t g_capture_reg = SLOT_TABLE_INIT(capture_reg_t, 64, 1u << 16);
static pthread_mutex_t g_capture_reg_lock = PTHREAD_MUTEX_INITIALIZER;
/* A capture begun that the registry could not take (no graph to key it by, or no room):
 * from then on the process counts as capturing, for capture_reg_any(). */
static int g_capture_untracked;
/* g_capture_reg.count, republished after every change made under g_capture_reg_lock, so
 * that capture_maybe_open() can ask without taking it. */
static int g_capture_open_pub;
/* cuEventQuery and cuEventSynchronize while another thread captures in global mode break
 * that capture (900, and 901 at its end; driver 595), so "is a capture open? then this
 * event call" must not interleave with a capture beginning. Held for reading across the
 * two; held for writing only to count a capture as beginning (g_capture_beginning), from
 * before the driver begins it until it is registered.
 * Nothing that can block is ever called under it, nor under the locks taken inside it:
 * with another thread blocked enqueuing on a full stream, cuStreamBeginCapture,
 * cuEventCreate / Destroy, cuEventRecord on that stream and cuMemAlloc all wait until
 * the stream drains (driver 595), and if what drains it is a launch waiting here, that
 * is forever (docs 6.17). cuEventQuery and cuEventElapsedTime return.
 * Writers first, where glibc offers it: a stream of launches must not hold a capture off. */
#ifdef PTHREAD_RWLOCK_WRITER_NONRECURSIVE_INITIALIZER_NP
#define CAPTURE_GATE_INITIALIZER PTHREAD_RWLOCK_WRITER_NONRECURSIVE_INITIALIZER_NP
#else
#define CAPTURE_GATE_INITIALIZER PTHREAD_RWLOCK_INITIALIZER
#endif
static pthread_rwlock_t g_capture_gate = CAPTURE_GATE_INITIALIZER;
/* Captures between capture_announce() and capture_settled(). */
static int g_capture_beginning;
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
static uint64_t g_heap_capture_epoch;
#endif

/* Before the driver begins a capture: from here on capture_reg_any() is 1, and any event
 * call made under the gate before it has returned. */
static void capture_announce(void) {
  pthread_rwlock_wrlock(&g_capture_gate);
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  __atomic_add_fetch(&g_heap_capture_epoch, 1, __ATOMIC_RELEASE);
#endif
  __atomic_add_fetch(&g_capture_beginning, 1, __ATOMIC_RELAXED);
  pthread_rwlock_unlock(&g_capture_gate);
}

/* After the driver's answer, and the registration if it began one. */
static void capture_settled(void) {
  __atomic_sub_fetch(&g_capture_beginning, 1, __ATOMIC_RELEASE);
}

/* NULL means the default stream of the family: per-thread for _ptsz entries,
 * legacy otherwise, spelled out as its special handle since 0 is no key. Each context
 * has a per-thread stream of its own, so that one goes by context and thread: the key
 * is the context, told apart from a stream handle by its non-zero key2. */
static void capture_reg_key(CUstream stream, int ptsz, uintptr_t *key, uintptr_t *key2) {
  if (stream == CU_STREAM_PER_THREAD || (stream == NULL && ptsz)) {
    CUcontext ctx = NULL;
    if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &ctx) != CUDA_SUCCESS) ctx = NULL;
    *key = ctx != NULL ? (uintptr_t)ctx : (uintptr_t)CU_STREAM_PER_THREAD;
    *key2 = (uintptr_t)pthread_self();
  } else {
    *key = (uintptr_t)(stream == NULL ? CU_STREAM_LEGACY : stream);
    *key2 = 0;
  }
}

/* A record already there for this stream or thread belongs to a capture that is
 * over, or the driver would not have begun this one: its thread exited without
 * ending it, most likely. Nothing else would retire its charges now that its key
 * is taken. */
static void capture_reg_begin(CUstream stream, int ptsz, CUgraph graph, const capture_origin_t *origin) {
  if (graph == NULL) {
    __atomic_store_n(&g_capture_untracked, 1, __ATOMIC_RELAXED);
    return;
  }
  CUcontext ctx = NULL;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &ctx) != CUDA_SUCCESS) {
    ctx = NULL;
  }
  uintptr_t key, key2;
  capture_reg_key(stream, ptsz, &key, &key2);
  int created;
  CUgraph displaced = NULL;
  pthread_mutex_lock(&g_capture_reg_lock);
  capture_reg_t *e = (capture_reg_t *)slot_table_insert(&g_capture_reg, key, key2, &created);
  if (e != NULL) {
    if (!created && e->graph != graph) displaced = e->graph;
    e->graph = graph;
    e->ctx = ctx;
    e->stream_ctx = origin->ctx;
    e->stream_dev = origin->dev;
  } else {
    __atomic_store_n(&g_capture_untracked, 1, __ATOMIC_RELAXED);
    LOGGER(VERBOSE, "capture registry full, graph %p falls back to lookup at end of capture",
           (void *)graph);
  }
  __atomic_store_n(&g_capture_open_pub, g_capture_reg.count, __ATOMIC_RELEASE);
  pthread_mutex_unlock(&g_capture_reg_lock);
  free_gpu_virt_memory_by_graph(displaced);   /* NULL is a no-op */
}

/* The graph stream's capture began with, or NULL if it was not recorded. */
static CUgraph capture_reg_graph(CUstream stream, int ptsz) {
  CUgraph graph = NULL;
  uintptr_t key, key2;
  capture_reg_key(stream, ptsz, &key, &key2);
  pthread_mutex_lock(&g_capture_reg_lock);
  const capture_reg_t *e = (const capture_reg_t *)slot_table_find(&g_capture_reg, key, key2);
  if (e != NULL) graph = e->graph;
  pthread_mutex_unlock(&g_capture_reg_lock);
  return graph;
}

/* Whether any capture may be open in the process. A record left by a thread that exited
 * mid-capture, or a capture the registry could not take, keeps it 1: what depends on it
 * then does less, never more. */
static int capture_reg_any(void) {
  if (__atomic_load_n(&g_capture_untracked, __ATOMIC_RELAXED)) return 1;
  /* Acquire: having seen the count drop, the registration made before it is seen too. */
  if (__atomic_load_n(&g_capture_beginning, __ATOMIC_ACQUIRE)) return 1;
  pthread_mutex_lock(&g_capture_reg_lock);
  int any = g_capture_reg.count != 0;
  pthread_mutex_unlock(&g_capture_reg_lock);
  return any;
}

/* capture_reg_any() without the lock, for the launch hot path: many threads launching at
 * once must not queue on g_capture_reg_lock. May say 1 when nothing is open (what it
 * reads is only ever as stale as the last registry change); never 0 while a capture is
 * open or beginning: the registry count is published after each change, and a capture
 * about to begin is counted by capture_announce() before the driver is asked. */
static int capture_maybe_open(void) {
  return __atomic_load_n(&g_capture_untracked, __ATOMIC_RELAXED) ||
         __atomic_load_n(&g_capture_beginning, __ATOMIC_ACQUIRE) ||
         __atomic_load_n(&g_capture_open_pub, __ATOMIC_ACQUIRE);
}

/* Whether `stream` is certainly capturing, for charging: 1 only if cuStreamIsCapturing
 * answered successfully with a status other than NONE (ACTIVE and INVALIDATED both: an
 * invalidated capture refuses the launch, so the kernel never runs).
 *
 * Deliberately NOT stream_is_capturing(). That one answers 1 on a query error so as not
 * to inject events into a live capture. For charging the safe side is the opposite: a
 * missing symbol or a failed query returns 0 and the launch is charged as usual, since
 * skipping the charge on an error would hand out a way around the limit. At worst the
 * launch is charged twice, once here and once with its graph. */
static int stream_captured_for_charge(CUstream stream, int ptsz) {
  cuda_entry_enum_t sym = ptsz ? CUDA_ENTRY_ENUM(cuStreamIsCapturing_ptsz)
                               : CUDA_ENTRY_ENUM(cuStreamIsCapturing);
  if (!cuda_library_entry[sym].fn_ptr) {
    sym = ptsz ? CUDA_ENTRY_ENUM(cuStreamIsCapturing)
               : CUDA_ENTRY_ENUM(cuStreamIsCapturing_ptsz);
  }
  if (!cuda_library_entry[sym].fn_ptr) return 0;
  CUstreamCaptureStatus cap = CU_STREAM_CAPTURE_STATUS_NONE;
  CUresult ret = ((CUresult (*)(CUstream, CUstreamCaptureStatus *))
                  cuda_library_entry[sym].fn_ptr)(stream, &cap);
  return capture_launch_uncharged(ret == CUDA_SUCCESS, cap);
}

/* cuda_rate_limiter() for a kernel launch: a launch captured into a graph is not charged,
 * the graph's launch is (its cost was counted when the graph was instantiated, so charging
 * here would count it twice).
 *
 * Order matters for cost: with no capture anywhere (the normal case) this is three atomic
 * loads; the driver is only asked on a device that has a core limit, and only while some
 * capture may be open. A skipped launch must not reach cuda_rate_limiter() at all, so it
 * does not set g_cuda_launched either: that flag tells a same-process Vulkan submit that
 * CUDA has already paid, and nothing ran here. */
static inline void launch_rate_limiter(int64_t tokens, int host_index, CUstream stream, int ptsz) {
  if (unlikely(capture_maybe_open()) && host_index >= 0 &&
      get_device_flag(host_index, core_limit) && stream_captured_for_charge(stream, ptsz)) {
    return;
  }
  cuda_rate_limiter(tokens, host_index);
}

/* The device and context of a stream about to begin a capture. The last moment
 * they can be asked: see stream_device(). A stream that is already part of a
 * capture is not asked at all. The per-thread default stream is the current
 * context's by definition. */
static capture_origin_t stream_origin_before_capture(CUstream stream, int ptsz) {
  capture_origin_t origin = {-1, NULL};
  if (stream == NULL || stream == CU_STREAM_PER_THREAD || stream_is_capturing(stream, ptsz)) return origin;
  origin.dev = stream_device(stream, ptsz);
  origin.ctx = stream_context(stream, ptsz);
  return origin;
}

/* Stream ownership recorded before capture, when the driver can be queried. */
static capture_origin_t capture_reg_stream_origin(CUstream stream, int ptsz) {
  capture_origin_t origin = {-1, NULL};
  uintptr_t key, key2;
  capture_reg_key(stream, ptsz, &key, &key2);
  pthread_mutex_lock(&g_capture_reg_lock);
  const capture_reg_t *e = (const capture_reg_t *)slot_table_find(&g_capture_reg, key, key2);
  if (e != NULL) {
    origin.dev = e->stream_dev;
    origin.ctx = e->stream_ctx;
  }
  pthread_mutex_unlock(&g_capture_reg_lock);
  return origin;
}

/* The device cuMemAllocAsync lands on: the stream's, which
 * need not be the current context's (V100: current context on device 0, stream
 * on device 1, the memory appears on device 1). During a capture it comes from
 * the registry. A stream joined to a capture is not in the registry and falls
 * back to the current context -- which is right for the captures that work: an
 * allocation on a joined stream of another device, with the current context not
 * moved to it, ends the capture with CUDA_ERROR_STREAM_CAPTURE_UNJOINED. */
static CUresult async_alloc_device(CUstream stream, int ptsz, CUdevice *device) {
  int dev = -1;
  if (stream != NULL && stream != CU_STREAM_PER_THREAD) {
    dev = stream_is_capturing(stream, ptsz) ? capture_reg_stream_origin(stream, ptsz).dev
                                           : stream_device(stream, ptsz);
  }
  if (dev >= 0) {
    *device = (CUdevice)dev;
    return CUDA_SUCCESS;
  }
  return CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, device);
}

/* An allocation on a stream in capture comes out of the graph pool: graph_pool_absorbs(). */
static memory_path_t prepare_async_allocation(CUdevice device, size_t request_size, int allow_uva,
                                              CUstream stream, int ptsz, int *host_index, gpu_device_lock_t *lock) {
  return prepare_allocation(device, request_size, allow_uva, 2, stream, ptsz, host_index, lock, NULL, 0);
}

static void capture_reg_reset_after_fork(void) {
  slot_table_abandon(&g_capture_reg);
  pthread_mutex_init(&g_capture_reg_lock, NULL);
  g_capture_untracked = 0;
  g_capture_open_pub = 0;
  g_capture_beginning = 0;   /* only the forking thread lives on, and it was not beginning one */
  /* Copied from the initializer, so that writers still come first in the child. */
  static const pthread_rwlock_t fresh_gate = CAPTURE_GATE_INITIALIZER;
  memcpy(&g_capture_gate, &fresh_gate, sizeof(g_capture_gate));
}

static int capture_reg_of_graph(void *cell, void *arg) {
  return ((capture_reg_t *)cell)->graph == (CUgraph)arg;
}

/* A batch of the records of a context going away, handing back their graphs: the
 * charges are retired off the registry's lock. */
struct capture_reg_ctx_sweep {
  CUcontext ctx;
  size_t n;
  CUgraph graphs[32];
};

static int capture_reg_of_ctx(void *cell, void *arg) {
  const capture_reg_t *e = (const capture_reg_t *)cell;
  struct capture_reg_ctx_sweep *s = (struct capture_reg_ctx_sweep *)arg;
  if (s->n == sizeof(s->graphs) / sizeof(s->graphs[0])) return 0;
  if ((e->stream_ctx != NULL ? e->stream_ctx : e->ctx) != s->ctx) return 0;
  s->graphs[s->n++] = e->graph;
  return 1;
}

/* Forget captures by graph (ended) or, with graph NULL, by context (torn down).
 * The stream's context ends a capture, the one current at its beginning only stands
 * in when the stream's is unknown. The stream's may not be the one the charges were
 * recorded under, which free_gpu_virt_memory_by_ctx() goes by, so they go here by
 * graph too. */
static void capture_reg_forget(CUgraph graph, CUcontext ctx) {
  if (graph != NULL) {
    pthread_mutex_lock(&g_capture_reg_lock);
    slot_table_retire_if(&g_capture_reg, capture_reg_of_graph, graph);
    __atomic_store_n(&g_capture_open_pub, g_capture_reg.count, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_capture_reg_lock);
    return;
  }
  if (ctx == NULL) return;
  struct capture_reg_ctx_sweep sweep;
  sweep.ctx = ctx;
  do {
    sweep.n = 0;
    pthread_mutex_lock(&g_capture_reg_lock);
    slot_table_retire_if(&g_capture_reg, capture_reg_of_ctx, &sweep);
    __atomic_store_n(&g_capture_open_pub, g_capture_reg.count, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_capture_reg_lock);
    for (size_t i = 0; i < sweep.n; i++) free_gpu_virt_memory_by_graph(sweep.graphs[i]);
  } while (sweep.n == sizeof(sweep.graphs) / sizeof(sweep.graphs[0]));
}

/* cuEventRecord through the entry point of the hook's family. `ptsz` follows
 * stream_is_capturing(): the two entry points disagree on which default stream
 * hStream==0 denotes, so a _ptsz hook recording through the legacy one would
 * put the GAP markers on the legacy default stream rather than the launch's
 * per-thread one. That stream synchronises implicitly with every blocking
 * stream, so the measured span would take in their work too (a longer sleep)
 * and the markers would serialise them. Falls back to the sibling only if the
 * driver lacks the matching one. */
static CUresult gap_event_record(CUevent event, CUstream stream, int ptsz) {
  if (ptsz && CUDA_FIND_ENTRY(cuda_library_entry, cuEventRecord_ptsz)) {
    return CUDA_INTERNAL_CALL(cuda_library_entry, cuEventRecord_ptsz, event, stream);
  }
  if (!ptsz && CUDA_FIND_ENTRY(cuda_library_entry, cuEventRecord)) {
    return CUDA_INTERNAL_CALL(cuda_library_entry, cuEventRecord, event, stream);
  }
  return ptsz ? CUDA_INTERNAL_CALL(cuda_library_entry, cuEventRecord, event, stream)
              : CUDA_INTERNAL_CALL(cuda_library_entry, cuEventRecord_ptsz, event, stream);
}

/* Returns 1 if this launch enters the GAP path -- the caller MUST then call
 * gap_end() after the real launch (it now owns g_gap_lock[host_index]).
 * Returns 0 to fall through to the token bucket only. `ptsz` as for
 * stream_is_capturing(): __CUDA_API_IS_PTSZ for hooks compiled per build, 1 for
 * the fixed _ptsz hooks, 0 for entry points that have no _ptsz variant. */
static int gap_begin(int host_index, CUstream stream, int ptsz) {
  if (host_index < 0) return 0;

  int dc = gap_effective_dc(host_index);
  if (dc <= 0 || dc >= 100) return 0;          /* disabled or full-speed burst */

  int64_t now  = monotonic_ns();
  int64_t last = g_dev_hot[host_index].last_launch_ns;
  if (last != 0 && (now - last) < GAP_THRESHOLD_NS) {
    g_dev_hot[host_index].last_launch_ns = now;        /* BATCH region: token bucket handles it */
    return 0;
  }

  /* Concurrent gap on the same device: don't stack -- let the other thread
   * own the measurement, this launch falls back to the token bucket. */
  if (pthread_mutex_trylock(&g_gap_lock[host_index]) != 0) return 0;

  dc = gap_effective_dc(host_index);           /* re-snapshot under lock */
  if (dc <= 0 || dc >= 100) {
    pthread_mutex_unlock(&g_gap_lock[host_index]);
    return 0;
  }

  if (stream_is_capturing(stream, ptsz) || capture_reg_any()) {
    /* capturing (or query failed) -> don't inject events; if the symbol is
     * absent the driver predates CUDA graphs, so there is nothing to guard.
     * Nor with a capture open on another thread: gap_end's cuEventSynchronize
     * would break it if global (900, and 901 at its end; RTX 3080, 595). */
    pthread_mutex_unlock(&g_gap_lock[host_index]);
    return 0;
  }
  g_gap_dc[host_index] = dc;

  if (!gap_events_ensure(host_index) ||
      gap_event_record(g_gap_start[host_index], stream, ptsz) != CUDA_SUCCESS) {
    pthread_mutex_unlock(&g_gap_lock[host_index]);
    return 0;
  }
  return 1;
}

/* Records the end marker, measures GPU time, injects the duty-cycle sleep.
 * Always stamps last-launch and releases the lock. delay = gpu_ms*(100/dc-1). */
static void gap_end(int host_index, CUstream stream, int ptsz, CUresult launch_ret) {
  uint64_t gpu_us = 0, sleep_us = 0;   /* stay 0 if measurement fails */
  float gpu_ms = 0.0f;
  int measured = 0;
  /* A capture may have begun on another thread since gap_begin, and cuEventQuery /
   * cuEventSynchronize would break it if global (900, and 901 at its end). So the end
   * marker is waited for by polling, for GAP_WAIT_MAX_NS at most, each query with
   * g_capture_gate held for reading and the check repeated; a capture beginning gives
   * the measurement up. The gate is
   * never held while waiting: a capture beginning on another thread would wait on this
   * stream, and with writers first every launch behind it too -- forever, if the stream
   * waits on one of them (docs 6.17). Nor across the record, which waits while another
   * thread is blocked enqueuing on this stream; it does not disturb another thread's
   * capture, and the check before it only spares the work when the result could not be
   * read. The elapsed time comes from the events, so the polling does not change it;
   * the sleep comes after, unlocked. g_gap_lock stays held throughout, as before:
   * others only try it. */
  if (launch_ret == CUDA_SUCCESS && !capture_reg_any() &&
      gap_event_record(g_gap_end[host_index], stream, ptsz) == CUDA_SUCCESS) {
    useconds_t backoff_us = GAP_POLL_MIN_US;
    int64_t deadline = monotonic_ns() + GAP_WAIT_MAX_NS;
    for (;;) {
      CUresult q = CUDA_ERROR_UNKNOWN;
      pthread_rwlock_rdlock(&g_capture_gate);
      if (!capture_reg_any()) {
        q = CUDA_INTERNAL_CALL(cuda_library_entry, cuEventQuery, g_gap_end[host_index]);
        if (q == CUDA_SUCCESS &&
            CUDA_INTERNAL_CALL(cuda_library_entry, cuEventElapsedTime, &gpu_ms,
                               g_gap_start[host_index], g_gap_end[host_index]) == CUDA_SUCCESS) {
          measured = 1;
        }
      }
      pthread_rwlock_unlock(&g_capture_gate);
      if (q != CUDA_ERROR_NOT_READY) break;   /* done, failed, or a capture began */
      if (monotonic_ns() >= deadline) {
        LOGGER(VERBOSE, "gap throttle: launch on device %d not done after %lld ms, not measured",
               host_index, GAP_WAIT_MAX_NS / 1000000LL);
        break;
      }
      usleep(backoff_us);
      if (backoff_us < GAP_POLL_MAX_US) backoff_us *= 2;
    }
  }
  if (measured) {
    if (gpu_ms > 0.0f) {
      int dc = g_gap_dc[host_index];
      double sleep_ms = (double)gpu_ms * (100.0 / (double)dc - 1.0);
      if (sleep_ms > GAP_MAX_SLEEP_MS) sleep_ms = GAP_MAX_SLEEP_MS;
      gpu_us = (uint64_t)((double)gpu_ms * 1000.0);
      if (sleep_ms > 0.0) {
        sleep_us = (uint64_t)(sleep_ms * 1000.0);
        usleep((useconds_t)sleep_us);
      }
    }
  }
  /* Record before unlocking so the metric reflects this device's gap event.
   * Called unconditionally: count == number of GAP-path entries, even the
   * ones where the cuEvent measurement failed (gpu_us == sleep_us == 0). */
  metrics_record_gap_throttle(host_index, gpu_us, sleep_us);
  g_dev_hot[host_index].last_launch_ns = monotonic_ns();
  pthread_mutex_unlock(&g_gap_lock[host_index]);
}

/* gap_begin() for a graph launch. The gap's events belong to the current context, and
 * are made once per device: with another device current they would be made in the
 * wrong one for good. Such a launch stays on the token bucket, and still counts as
 * activity on its device, or the next launch there would pass for one after an idle
 * gap. */
static int graph_gap_begin(int host_index, CUstream stream, int ptsz, int on_current_device) {
  if (on_current_device) return gap_begin(host_index, stream, ptsz);
  if (host_index >= 0) g_dev_hot[host_index].last_launch_ns = monotonic_ns();
  return 0;
}

static batch_t batches[MAX_DEVICE_COUNT / DEVICE_BATCH_SIZE] = {};

/* 0 when the watcher runs. */
static int active_utilization_notifier(batch_t *batch) {
  pthread_t tid;
  /* If pthread_create fails (typical case: glibc 2.35+ rseq registration
   * blocked by container seccomp profile) the watcher silently never runs,
   * tokens are never replenished, every rate_limiter() goes to sleep, and
   * the symptom looks like "vgpu hangs all CUDA calls". Surface it. */
  int rc = pthread_create(&tid, NULL, utilization_watcher, batch);
  if (unlikely(rc != 0)) {
    LOGGER(ERROR, "failed to spawn SM watcher for batch %d: %s -- "
                  "compute isolation will not work for devices in this batch",
                  batch->batch_code, strerror(rc));
    return rc;
  }
  /* The kernel caps a thread name at 16 bytes including the NUL, and the old
   * "watch_util_bt_" prefix alone was 14 -- any batch >= 10 pushed the name to
   * the limit and setname failed with ERANGE, silently leaving the watchers
   * unnamed in exactly the multi-batch case where telling them apart matters. */
  char thread_name[16] = {0};
  if (batch->vk_host >= 0) {
    snprintf(thread_name, sizeof(thread_name), "watch_bt_vk%d", batch->vk_host);
  } else {
    snprintf(thread_name, sizeof(thread_name), "watch_bt_%d", batch->batch_code);
  }
#ifdef __APPLE__
  pthread_setname_np(thread_name);
#else
  pthread_setname_np(tid, thread_name);
#endif
  return 0;
}

extern nvmlReturn_t _nvmlDeviceGetHandleByIndex(unsigned int index, nvmlDevice_t *device);
extern int get_nvml_device_index_by_host_index(int host_index);

static void init_device_cuda_cores(int *device_count) {
  CUresult ret = CUDA_INTERNAL_CALL(cuda_library_entry, cuDeviceGetCount, device_count);
  if (unlikely(ret)) {
    LOGGER(FATAL, "cuDeviceGetCount call failed, return %d, str: %s", ret, CUDA_ERROR(cuda_library_entry, ret));
  }
  CUdevice device;
  nvmlReturn_t rt;
  for (int cuda_index = 0; cuda_index < *device_count; cuda_index++) {
    ret = CUDA_INTERNAL_CALL(cuda_library_entry, cuDeviceGet, &device, cuda_index);
    if (unlikely(ret)) {
      LOGGER(FATAL, "cuDeviceGet call failed, cuda device %d, return %d, str %s",
            cuda_index, ret, CUDA_ERROR(cuda_library_entry, ret));
    }
    int host_index = get_host_device_index_by_cuda_device(device);
    if (host_index < 0) {
      LOGGER(FATAL, "cuda device %d cannot find the corresponding host device", device);
    }
    int nvml_index = get_nvml_device_index_by_cuda_device(device);
    if (nvml_index < 0) {
      LOGGER(FATAL, "cuda device %d cannot find the corresponding nvml device", device);
    }

    rt = _nvmlDeviceGetHandleByIndex(nvml_index, &nvml_devices[host_index]);
    if (unlikely(rt)) {
      LOGGER(FATAL, "nvmlDeviceGetHandleByIndex call failed, nvml device %d, return %d, str %s",
                     nvml_index, rt, NVML_ERROR(nvml_library_entry, rt));
    }

    ret = CUDA_INTERNAL_CALL(cuda_library_entry, cuDeviceGetAttribute, &g_sm_num[host_index],
                          CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, device);
    if (unlikely(ret)) {
      LOGGER(FATAL, "can't get processor number, cuda device %d, return %d, str %s",
                     device, ret, CUDA_ERROR(cuda_library_entry, ret));
    }

    ret = CUDA_INTERNAL_CALL(cuda_library_entry, cuDeviceGetAttribute, &g_max_thread_per_sm[host_index],
                          CU_DEVICE_ATTRIBUTE_MAX_THREADS_PER_MULTIPROCESSOR, device);
    if (unlikely(ret)) {
      LOGGER(FATAL, "can't get max thread per processor, cuda device %d, return %d, str %s",
                     device, ret, CUDA_ERROR(cuda_library_entry, ret));
    }
    g_total_cuda_cores[host_index] = (int64_t)g_max_thread_per_sm[host_index] * (int64_t)(g_sm_num[host_index]) * FACTOR;

    LOGGER(VERBOSE, "cuda device %d total cuda cores: %ld", cuda_index, g_total_cuda_cores[host_index]);
  }
}

static void balance_batches(int device_count) {
  if (device_count <= 0) return;
  int batch_size = DEVICE_BATCH_SIZE;
  // When sm watcher is turned on, all devices are merged into one batch, reducing the number of monitoring threads.
  if (g_vgpu_config->sm_watcher) {
    batch_size = MAX_DEVICE_COUNT / 2;
  }
  int batch_count = (device_count + batch_size - 1) / batch_size;
  int base_size = device_count / batch_count;
  int remainder = device_count % batch_count;
  int current_index = 0;
  int current_size = 0;
  for (int i = 0; i < batch_count; i++) {
    current_size = base_size;
    if (i < remainder) {
      current_size++;
    }
    batches[i].start_index = current_index;
    batches[i].end_index = current_index + current_size;
    batches[i].batch_code = i;
    batches[i].vk_host = -1;
    current_index += current_size;
    if (active_utilization_notifier(&batches[i]) != 0) {
      LOGGER(FATAL, "cannot initialize CUDA without the SM watcher for batch %d", i);
    }
  }
}

static void sm_setup_unlock(void *unused) {
  (void)unused;
  pthread_mutex_unlock(&g_sm_setup_lock);
}

/* Everything SM limiting needs process-wide, before any watcher starts: the
 * controller tunables, the container-wide bucket, the sampling lock. Called by
 * initialization() (CUDA) and vgpu_sm_attach_host() (the Vulkan layer),
 * whichever comes first; the second finds it done. A forked child clears the
 * flag (child_after_fork) and runs it again, as initialization() did. */
static void sm_shared_setup(void) {
  pthread_mutex_lock(&g_sm_setup_lock);
  pthread_cleanup_push(sm_setup_unlock, NULL);
  if (g_sm_setup_done) goto DONE;
  /* Load the SM controller's tunables before watcher threads start. */
  sm_controller_init();

  /* Attach the container-wide bucket, if enabled. Deliberately placed after
   * g_total_cuda_cores and the controller tunables are known, but before
   * any watcher starts (balance_batches, vgpu_sm_attach_host) and before any
   * launch or submit is let through, so g_sm_node is final before anything
   * can observe it and needs no synchronisation.
   *
   * Guarded on NULL because a forked child re-runs this function but
   * inherits the MAP_SHARED mapping across fork -- exactly the one it
   * should keep using, so mapping again would just leak the first one.
   * Failure here (unmounted directory, read-only mount, shadowed /tmp) is
   * not an error; it just means running the way we always have. */
  if (g_dynamic_config.sm_shared_bucket && g_sm_node == NULL) {
    if (map_sm_node_region(&g_sm_node) != 0 || g_sm_node == NULL) {
      g_sm_node = NULL;
      /* Locally this is a real degradation and nothing more. In a session it
       * is an over-quota hole: every child would throttle against its own
       * bucket and the container would get N times its cores. Only worth
       * refusing over when a core limit is actually configured -- without one
       * there is no quota for the fallback to overshoot. */
      if (unlikely(session_enabled() && session_has_core_limit())) {
        LOGGER(FATAL, "sm_node unavailable at %s but this session limits cores; "
                      "refusing to serve rather than give each connection the full quota",
               SM_NODE_FILE_PATH);
      }
      LOGGER(WARNING, "sm_node unavailable, falling back to per-process token bucket");
    } else {
      /* Remember which file we mapped, so shared_regions_check_identity() can notice it
       * being replaced under us. */
      struct stat sb;
      if (stat(SM_NODE_FILE_PATH, &sb) == 0) {
        g_sm_node_ino = sb.st_ino;
        g_sm_node_dev = sb.st_dev;
      }
      /* Name the file. "attached" alone sent the first user of this feature
       * looking for it in the wrong place; the region is an ordinary file and
       * the fastest way to confirm which one is to say where it is. */
      LOGGER(INFO, "sm_node attached at %s (%d bytes, inode %llu): container-wide shared token bucket enabled",
             SM_NODE_FILE_PATH, SM_NODE_FILE_SIZE, (unsigned long long)g_sm_node_ino);
    }
  }

  /* Guarded separately from the region above, deliberately: a forked child
   * keeps the inherited mapping but must NOT keep the inherited lock
   * descriptor (child_after_fork closes it), so this is where it gets
   * reopened. Folding this into the `g_sm_node == NULL` guard above would
   * leave every forked child permanently without a lock fd. */
  if (g_sm_node != NULL && g_sm_lock_fd < 0) {
    g_sm_lock_fd = open_sm_node_lock();
    if (g_sm_lock_fd < 0) {
      /* Not fatal, not even degraded correctness: every process falls back to
       * sampling for itself, which is what it does today. Refill stays gated
       * by the CAS, so the bucket cannot be over-supplied either way. */
      LOGGER(WARNING, "sm_node sampling lock unavailable; each process will sample independently");
    }
  }

  g_sm_setup_done = 1;
DONE:
  pthread_cleanup_pop(1);
}

/* One single-device batch per host device attached without CUDA. */
static batch_t g_vk_batches[MAX_DEVICE_COUNT] = {};

int vgpu_sm_attach_host(int host_index, int sm_count, int threads_per_sm) {
  if (host_index < 0 || host_index >= MAX_DEVICE_COUNT || sm_count <= 0 || threads_per_sm <= 0) {
    return 0;
  }
  if (!get_device_snapshot(host_index).core_limit) {
    return 0;
  }
  /* The device's NVML handle and geometry, as init_device_cuda_cores() sets
   * them for a CUDA device; a process that also uses CUDA may have set them
   * already, to the same values. The geometry must be the CUDA one: the
   * bucket and the controller state are shared with the container's CUDA
   * processes, and the pool-relative constants derive from it. */
  pthread_mutex_lock(&g_sm_setup_lock);
  if (nvml_devices[host_index] == NULL) {
    int nvml_index = get_nvml_device_index_by_host_index(host_index);
    nvmlReturn_t rt = nvml_index < 0 ? NVML_ERROR_NOT_FOUND
                                     : _nvmlDeviceGetHandleByIndex((unsigned int)nvml_index,
                                                                   &nvml_devices[host_index]);
    if (unlikely(rt != NVML_SUCCESS)) {
      nvml_devices[host_index] = NULL;
      pthread_mutex_unlock(&g_sm_setup_lock);
      LOGGER(WARNING, "host device %d: no NVML handle (nvml index %d, return %d): "
                      "its Vulkan work is not SM limited", host_index, nvml_index, rt);
      return 0;
    }
  }
  int64_t pool = (int64_t)threads_per_sm * (int64_t)sm_count * FACTOR;
  if (g_total_cuda_cores[host_index] == 0) {
    g_sm_num[host_index] = sm_count;
    g_max_thread_per_sm[host_index] = threads_per_sm;
    g_total_cuda_cores[host_index] = pool;
  } else if (g_total_cuda_cores[host_index] != pool) {
    /* CUDA got here first with another figure: the bucket keeps CUDA's, but
     * the two should never differ (design 5.1), so say so. */
    LOGGER(WARNING, "host device %d: Vulkan geometry %d x %d differs from CUDA's (pool %lld vs %lld)",
           host_index, sm_count, threads_per_sm, (long long)pool, (long long)g_total_cuda_cores[host_index]);
  }
  pthread_mutex_unlock(&g_sm_setup_lock);
  sm_shared_setup();
  /* A watcher already running for the device -- CUDA's, or an earlier
   * attach -- claimed it. Should one start between this check and the
   * claim, this batch finds the claim taken and exits at once. Under the
   * lock so two attaches never write the same batch. */
  pthread_mutex_lock(&g_sm_setup_lock);
  int spawn_failed = 0;
  if (__atomic_load_n(&g_sm_watched[host_index], __ATOMIC_ACQUIRE) == 0) {
    g_vk_batches[host_index] = (batch_t){.start_index = 0, .end_index = 1,
                                         .batch_code = host_index, .vk_host = host_index};
    spawn_failed = active_utilization_notifier(&g_vk_batches[host_index]) != 0;
  }
  pthread_mutex_unlock(&g_sm_setup_lock);
  /* No watcher, no refill: charging the submits could leave them waiting on
   * a bucket nobody fills. The device stays unhooked instead. */
  if (spawn_failed) {
    return 0;
  }
  __atomic_store_n(&g_vk_active[host_index], 1, __ATOMIC_RELEASE);
  LOGGER(VERBOSE, "host device %d attached to the SM limiter without CUDA (%d SMs x %d threads)",
         host_index, sm_count, threads_per_sm);
  return 1;
}

static void initialization() {
  int ret;
  ret = CUDA_INTERNAL_CALL(cuda_library_entry, cuInit, 0);
  if (unlikely(ret)) {
    LOGGER(ERROR, "cuInit error %s", CUDA_ERROR(cuda_library_entry, (CUresult)ret));
    LOGGER(ERROR, "initialization of sm watcher failed");
    return;
  }
  /* Note: pthread_atfork(child_after_fork) is no longer registered here.
   * It moved to loader.c's load_necessary_data() so that NVML-only and
   * dlsym-only entry paths also register the handler -- covering parent
   * processes that fork before any cuLaunchKernel*. See the block comment
   * above child_after_fork() in this file for the full rationale. */
  int device_count;
  init_device_cuda_cores(&device_count);
  sm_shared_setup();
  balance_batches(device_count);
}

static FILE *open_fp(const char *path) {
  /* No file_exist() pre-check: it only duplicated what fopen already reports,
   * and the gap between the two was a time-of-check/time-of-use window. */
  FILE *fp = fopen(path, "re");  /* "e" = O_CLOEXEC, prevent fork inheritance */
  if (!fp) {
    /* A PID that exited between being sampled and being read here is the
     * common case on this per-PID path, not something worth a log line --
     * which is exactly what the file_exist() pre-check used to filter. */
    if (errno != ENOENT) {
      LOGGER(VERBOSE, "open path %s failed: %s", path, strerror(errno));
    }
  }
  return fp;
}

/* Is this pid's cgroup ours?
 *
 * No `pid_cgroup == "/"` short-circuit any more. It used to return "ours" the
 * moment the pid's path was exactly "/", which is right under
 * cgroupns=private -- our own processes render that way -- and wrong under
 * cgroupns=host, where "/" is what a process sitting in the HOST root cgroup
 * renders as. The real-hardware matrix caught it in all twelve CRI
 * configurations on cgroup v1, because containerd gives containers the host
 * cgroup namespace there: 162 of 2338 judgements claimed a host process.
 * cgroup_path_match() answers the private case correctly on its own (self "/"
 * is the namespace root, so the test is the absence of a ".." component), and
 * returns NEEDS_NS_MODE for the shapes where the strings genuinely cannot
 * decide -- which is why the short-circuit could simply go.
 *
 * What the short-circuit really bought was skipping the per-pid read of
 * /proc/self/cgroup; `self` now carries that, read once per device query. See
 * self_cgroup_t in include/hook.h for the measurements. */
int check_device_pid_in_proc_cgroup_path(unsigned int device_pid, const char *pid_cgroup_path,
                                         self_cgroup_t *self) {
  int ret = -1;
  FILE *fp = NULL;
  if (device_pid == 0 || self == NULL) {
    return ret;
  }
  // TODO May I need to check if there are zombie processes?
  fp = open_fp(pid_cgroup_path);
  if (!fp) {
    return ret;
  }
  self_cgroup_ensure(self);
  for (unsigned i = 0; i < CGROUP_KEY_SLOTS && self->keys[i] != NULL; i++) {
    char pid_cgroup[CGROUP_LINE_MAX];
    if (read_cgroup(fp, self->keys[i], pid_cgroup, sizeof(pid_cgroup)) != 0) {
      continue;
    }
    if (!self->resolved[i]) {
      /* The pid has a path for this key but we have none to compare it
       * against. Try the next key rather than guess. */
      continue;
    }
    /* The pid is ours when its cgroup is ours or sits below it. The comparison
     * itself lives in include/cgroup_match.h -- it is pure string work, and
     * putting it there is what lets the no-GPU tests exercise the shipped
     * decision instead of a copy of it. Every cgroup-version and
     * cgroupns-mode shape it has to handle is documented on that function,
     * with the real paths each one produces. */
    switch (cgroup_path_match(self->paths[i], pid_cgroup)) {
      case CGROUP_MATCH_OURS:
        ret = 0;
        break;
      case CGROUP_MATCH_NEEDS_NS_MODE:
        /* The pid is an ancestor or a sibling of our own cgroup with no ".."
         * to say it left our namespace root. Under cgroupns=private the
         * namespace root IS this container's cgroup -- verified on a real CRI
         * Pod, where sibling containers and the sandbox all render with ".."
         * -- so anything still inside it is ours wherever our own process
         * happens to sit. Under cgroupns=host it is somebody else's. */
        if (self_cgroup_ns_is_private(self, i)) {
          ret = 0;
        }
        break;
      case CGROUP_MATCH_FOREIGN:
      default:
        break;
    }
    LOGGER(DETAIL, "\ncontainer process cgroup: %s\ndevice process cgroup: %s",
           self->paths[i], pid_cgroup);
    // Arriving here means that the cgroup path above has been successfully extracted according to the
    // current cgroup mode, and should not continue to attempt in the next loop.
    break;
  }
  fclose(fp);
  return ret;
}

// Check if the device PID is the host PID of the current container.
int check_device_pid_in_host_cgroup_container(unsigned int device_pid, self_cgroup_t *self) {
  char host_pid_path[PATH_MAX];
  snprintf(host_pid_path, sizeof(host_pid_path), HOST_PROC_CGROUP_PID_PATH, device_pid);
  return check_device_pid_in_proc_cgroup_path(device_pid, host_pid_path, self);
}

static int int_compare(const void *a, const void *b) {
  const int *pa = (const int *)a;
  const int *pb = (const int *)b;
  return (*pa > *pb) - (*pa < *pb);
}

#define PID_LINEAR_SEARCH_THRESHOLD 20

static inline int pid_linear_search(unsigned int key, const int *arr, int size) {
  for (int i = 0; i < size; i++) {
    if ((unsigned int)arr[i] == key) {
      return 1;
    }
  }
  return 0;
}

int check_device_pid_in_ordered_container_pids(unsigned int device_pid, const int *container_pids, int pids_size) {
  if (device_pid == 0 || !container_pids || pids_size <= 0) {
    return -1;
  }
  int found;
  if (pids_size <= PID_LINEAR_SEARCH_THRESHOLD) {
    found = pid_linear_search(device_pid, container_pids, pids_size);
  } else {
    found = (bsearch(&device_pid, container_pids, (size_t)pids_size, sizeof(int), int_compare) != NULL);
  }
  return found ? 0 : -1;
}

int check_device_pid_in_local_container_pid(unsigned int device_pid, self_cgroup_t *self) {
  if (device_pid == 0) {
    return -1;
  }
  // Check if PID exists in the container.
  if (pid_exist(device_pid) != 0) {
    return -1;
  }

  // Check if PID exists in the current container namespace.
  int ownership = device_pid_in_same_container(device_pid);
  if (ownership == PID_IN_CONTAINER_NO) {
    return -1;
  }

  // Detection path under restricted read permissions.
  if (ownership == PID_IN_CONTAINER_UNKNOWN) {
    char pid_cgroup_path[PATH_MAX];
    snprintf(pid_cgroup_path, sizeof(pid_cgroup_path), PID_CGROUP_PATH, device_pid);
    // Detect using cgroupv2 and cgroupv1 respectively, and return 0 if one of them is successful.
    return check_device_pid_in_proc_cgroup_path(device_pid, pid_cgroup_path, self);
  }

  /* Confirmed ours: the only question left is whether it is on the GPU.
   *
   * One test, no fallback. Holding /dev/nvidia* open is the fundamental fact
   * -- the CUDA driver keeps those descriptors for as long as it holds a
   * context -- and it is flat in the target's VMA count, where the
   * /proc/<pid>/maps scan this replaced cost 44ms at 20k VMAs inside the
   * device lock. That scan also matched "nvidia" anywhere in a path, so a
   * mapped file under a directory merely named after the vendor counted as GPU
   * use. See gpu_device_fd_in_process() in util.c. */
  return gpu_device_fd_in_process(device_pid) == 0 ? 0 : -1;
}

/* Load pids.config at most once per device query. get_used_gpu_memory_by_
 * device accumulates twice -- compute list, then graphics list -- and both
 * need the same answer to "which host PIDs are mine". Sharing one load
 * avoids a second open+lock+parse (~1-3ms of queueing delay for every other
 * process waiting on the device) and keeps the two passes consistent
 * against a concurrent registration rewrite.
 *
 * Deliberately not merged into a single pass over both lists: the
 * matchClientMode/matchOpenKernel latches are per-pass on purpose (once one
 * identification strategy proves itself for a list, the other isn't tried
 * for the rest of it), and concatenating the lists would let a latch from
 * the compute list wrongly suppress the alternative strategy on the
 * graphics one. Only the file read is shared; the scan stays per-list. */
typedef struct {
  int pids[MAX_PIDS];
  int size;
  int loaded;
} container_pid_cache_t;

static const container_pid_cache_t *load_container_pids(container_pid_cache_t *cache) {
  if (cache->loaded) {
    return cache;
  }
  cache->size = MAX_PIDS;
  // Normally, the server has already sorted the PID list during device registration, so there is no need to sort it again here.
  int read_ret = get_container_pids_by_filepath(CONTAINER_PIDS_CONFIG_FILE_PATH, cache->pids, &cache->size, 0);
  cache->loaded = 1;
  /* No list means we stop the process, deliberately: carrying on with an
   * empty one would report zero GPU memory usage, turning every limit
   * check into a no-op and handing the container the whole card. (The
   * utilization path can degrade quietly instead -- under-counting
   * utilization costs nothing.) Not retried: an empty file won't refill
   * itself, and an unreadable one (descriptors exhausted, mount gone) won't
   * resolve in the microseconds a retry would cost. */
  if (unlikely(cache->size == 0)) {
    if (read_ret != 0) {
      LOGGER(FATAL, "unable to read the registered container process list at %s",
             CONTAINER_PIDS_CONFIG_FILE_PATH);
    }
    LOGGER(FATAL, "registered container process list at %s is empty: this container never "
                  "registered with the manager, or its registration was overwritten",
           CONTAINER_PIDS_CONFIG_FILE_PATH);
  }
  return cache;
}

/* 1 when device_pid, as NVML lists it, is this process. local: NVML lists
 * pids of our own PID namespace on this path (host and session modes, the
 * open-kernel match), so getpid() is the pid itself. Otherwise the pid is the
 * host's, and its NSpid under the host's /proc ends in our own pid when it is
 * us; that /proc missing leaves this process unrecognised, which reports its
 * own usage as someone else's -- a smaller budget, never a larger one. */
static int device_pid_is_self(unsigned int device_pid, int local) {
  int me = (int)getpid();
  if (local) {
    return device_pid == (unsigned int)me;
  }
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/%u/status", HOST_PROC_PATH, device_pid);
  FILE *fp = fopen(path, "re");
  if (fp == NULL) {
    return 0;
  }
  int innermost = 0;
  int found = status_nspid_innermost(fp, &innermost) == 0 && innermost == me;
  fclose(fp);
  return found;
}

/* One process's usage counted for the container, and for this process too
 * when it is this process (self_used, when asked for). */
static int charge_process(size_t *used_memory, size_t *self_used, const nvmlProcessInfo_t *p, int local) {
  if (p->usedGpuMemory == ULLONG_MAX ||
      p->usedGpuMemory > SIZE_MAX - *used_memory) return 0;
  LOGGER(VERBOSE, "process id %d use gpu memory: %lld", p->pid, p->usedGpuMemory);
  *used_memory += p->usedGpuMemory;
  if (self_used != NULL && device_pid_is_self(p->pid, local)) {
    *self_used += p->usedGpuMemory;
  }
  return 1;
}

static int accumulate_used_memory(size_t *used_memory, size_t *self_used, nvmlProcessInfo_t *pids_on_device,
                                   unsigned int size_on_device, container_pid_cache_t *cache) {
  unsigned int i;
  int matchOpenKernel = 0;
  int complete = 1;
  int openKernelMode = (g_vgpu_config->compatibility_mode & OPEN_KERNEL_COMPATIBILITY_MODE) == OPEN_KERNEL_COMPATIBILITY_MODE;
  /* Read once for this whole device query instead of once per pid. Lazily
   * loaded, so a mode that never consults cgroups pays nothing. */
  self_cgroup_t self_cg;
  self_cgroup_init(&self_cg, (g_vgpu_config->compatibility_mode & CGROUPV1_COMPATIBILITY_MODE) ==
                                 CGROUPV1_COMPATIBILITY_MODE);

  if (size_on_device == 0) {
    // If there are no processes running on the device, quickly skip them.
  } else if ((g_vgpu_config->compatibility_mode & SESSION_COMPATIBILITY_MODE) == SESSION_COMPATIBILITY_MODE) {
    /* Sum every session child on this device: the container's usage is the
     * whole session's, not this one child's, or two children would each pass a
     * budget check the container as a whole fails. No open-kernel fallback --
     * on a GPU node the session list is authoritative, and guessing past it
     * would count another tenant's child as ours. */
    const container_pid_cache_t *container = load_container_pids(cache);
    for (i = 0; i < size_on_device; i++) {
      if (check_device_pid_in_ordered_container_pids(pids_on_device[i].pid, container->pids, container->size) == 0) {
        complete &= charge_process(used_memory, self_used, &pids_on_device[i], 1);
      }
    }
  } else if ((g_vgpu_config->compatibility_mode & CLIENT_COMPATIBILITY_MODE) == CLIENT_COMPATIBILITY_MODE) {
    const container_pid_cache_t *container = load_container_pids(cache);
    int matchClientMode = 0;
    for (i = 0; i < size_on_device; i++) {
      if (!matchOpenKernel && check_device_pid_in_ordered_container_pids(pids_on_device[i].pid, container->pids, container->size) == 0) {
        matchClientMode = 1;
        complete &= charge_process(used_memory, self_used, &pids_on_device[i], 0);
      } else if (!matchClientMode && openKernelMode && check_device_pid_in_local_container_pid(pids_on_device[i].pid, &self_cg) == 0) {
        matchOpenKernel = 1;
        complete &= charge_process(used_memory, self_used, &pids_on_device[i], 1);
      }
    }
  } else if ((g_vgpu_config->compatibility_mode & CGROUPV2_COMPATIBILITY_MODE) == CGROUPV2_COMPATIBILITY_MODE ||
             (g_vgpu_config->compatibility_mode & CGROUPV1_COMPATIBILITY_MODE) == CGROUPV1_COMPATIBILITY_MODE) {
    int matchCGroupMode = 0;
    for (i = 0; i < size_on_device; i++) {
      if (!matchOpenKernel && check_device_pid_in_host_cgroup_container(pids_on_device[i].pid, &self_cg) == 0) {
        matchCGroupMode = 1;
        complete &= charge_process(used_memory, self_used, &pids_on_device[i], 0);
      } else if (!matchCGroupMode && openKernelMode && check_device_pid_in_local_container_pid(pids_on_device[i].pid, &self_cg) == 0) {
        matchOpenKernel = 1;
        complete &= charge_process(used_memory, self_used, &pids_on_device[i], 1);
      }
    }
  } else if (openKernelMode) {
    for (i = 0; i < size_on_device; i++) {
      if (check_device_pid_in_local_container_pid(pids_on_device[i].pid, &self_cg) == 0) {
        matchOpenKernel = 1;
        complete &= charge_process(used_memory, self_used, &pids_on_device[i], 1);
      }
    }
  } else if (g_vgpu_config->compatibility_mode == HOST_COMPATIBILITY_MODE) {
    // Host Mode does not verify PID
    for (i = 0; i < size_on_device; i++) {
      complete &= charge_process(used_memory, self_used, &pids_on_device[i], 1);
    }
  } else {
    LOGGER(FATAL, "unsupported environment compatibility mode: %d", g_vgpu_config->compatibility_mode);
  }

  return complete;
}

nvmlReturn_t _nvmlDeviceGetComputeRunningProcesses(nvmlDevice_t device, unsigned int *infoCount, nvmlProcessInfo_t *infos) {
  nvmlReturn_t ret = NVML_ERROR_FUNCTION_NOT_FOUND;
  if (likely(NVML_FIND_ENTRY(nvml_library_entry, nvmlDeviceGetComputeRunningProcesses_v3))) {
    ret = NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetComputeRunningProcesses_v3, device, infoCount, infos);
  } else if (likely(NVML_FIND_ENTRY(nvml_library_entry, nvmlDeviceGetComputeRunningProcesses_v2))) {
    ret = NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetComputeRunningProcesses_v2, device, infoCount, infos);
  } else if (likely(NVML_FIND_ENTRY(nvml_library_entry, nvmlDeviceGetComputeRunningProcesses))) {
    /* The v1 entry writes a shorter element than the caller's array holds, so
     * it cannot be handed that array: it would stride by the wrong size.
     * Translate through a correctly typed buffer, on the heap rather than a
     * VLA - infoCount is the caller's capacity and nothing bounds it, so a
     * generous one would size a stack frame to match. */
    const unsigned int capacity = *infoCount;
    nvmlProcessInfo_v1_t *infoTemps = capacity > 0
        ? (nvmlProcessInfo_v1_t *)malloc((size_t)capacity * sizeof(*infoTemps))
        : NULL;
    if (unlikely(capacity > 0 && infoTemps == NULL)) {
      ret = NVML_ERROR_MEMORY;
    } else {
      ret = NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetComputeRunningProcesses, device, infoCount, infoTemps);
      if (likely(ret == NVML_SUCCESS)) {
        /* Never read past what the buffer held, whatever the entry reports. */
        const unsigned int count = *infoCount < capacity ? *infoCount : capacity;
        for (unsigned int i = 0; i < count; i++) {
          infos[i].pid = infoTemps[i].pid;
          infos[i].usedGpuMemory = infoTemps[i].usedGpuMemory;
          infos[i].gpuInstanceId = 0;
          infos[i].computeInstanceId = 0;
        }
      }
    }
    free(infoTemps);
  }
  return ret;
}

nvmlReturn_t _nvmlDeviceGetGraphicsRunningProcesses(nvmlDevice_t device, unsigned int *infoCount, nvmlProcessInfo_t *infos) {
  nvmlReturn_t ret = NVML_ERROR_FUNCTION_NOT_FOUND;
  if (likely(NVML_FIND_ENTRY(nvml_library_entry, nvmlDeviceGetGraphicsRunningProcesses_v3))) {
    ret = NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetGraphicsRunningProcesses_v3, device, infoCount, infos);
  } else if (likely(NVML_FIND_ENTRY(nvml_library_entry, nvmlDeviceGetGraphicsRunningProcesses_v2))) {
    ret = NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetGraphicsRunningProcesses_v2, device, infoCount, infos);
  } else if (likely(NVML_FIND_ENTRY(nvml_library_entry, nvmlDeviceGetGraphicsRunningProcesses))) {
    /* The v1 entry writes a shorter element than the caller's array holds, so
     * it cannot be handed that array: it would stride by the wrong size.
     * Translate through a correctly typed buffer, on the heap rather than a
     * VLA - infoCount is the caller's capacity and nothing bounds it, so a
     * generous one would size a stack frame to match. */
    const unsigned int capacity = *infoCount;
    nvmlProcessInfo_v1_t *infoTemps = capacity > 0
        ? (nvmlProcessInfo_v1_t *)malloc((size_t)capacity * sizeof(*infoTemps))
        : NULL;
    if (unlikely(capacity > 0 && infoTemps == NULL)) {
      ret = NVML_ERROR_MEMORY;
    } else {
      ret = NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetGraphicsRunningProcesses, device, infoCount, infoTemps);
      if (likely(ret == NVML_SUCCESS)) {
        /* Never read past what the buffer held, whatever the entry reports. */
        const unsigned int count = *infoCount < capacity ? *infoCount : capacity;
        for (unsigned int i = 0; i < count; i++) {
          infos[i].pid = infoTemps[i].pid;
          infos[i].usedGpuMemory = infoTemps[i].usedGpuMemory;
          infos[i].gpuInstanceId = 0;
          infos[i].computeInstanceId = 0;
        }
      }
    }
    free(infoTemps);
  }
  return ret;
}

/* Bound a process count returned by NVML to what the array can actually
 * hold. Should never fire per the documented contract (writes at most the
 * given capacity, else INSUFFICIENT_SIZE), but the value comes from a
 * closed-source driver and then drives two loops indexing a fixed-size
 * array, so clamp rather than trust it. */
static unsigned int clamp_process_count(unsigned int count, const char *what) {
  if (unlikely(count > MAX_PIDS)) {
    LOGGER(WARNING, "NVML reported %u %s processes for a %d-entry buffer; clamping",
           count, what, MAX_PIDS);
    return MAX_PIDS;
  }
  return count;
}

/* Drop entries from `stale` whose PID also appears in `fresh`, and report
 * how many survive (packed to the front). NVML's usedGpuMemory is per
 * process, not per context: a process holding both a compute context (CUDA)
 * and a graphics context (Vulkan/OpenGL) shows up in both lists with the
 * SAME value, so without dedup `used` would inflate to ~2x reality -- a
 * real hazard for CUDA+render apps (Isaac Sim, Omniverse, etc). The two
 * lists come from two NVML calls at two instants, so the later enumeration
 * has the newer sample; the caller passes the earlier list as `stale`. */
static unsigned int drop_pids_present_in(nvmlProcessInfo_t *stale, unsigned int stale_count,
                                         const nvmlProcessInfo_t *fresh, unsigned int fresh_count) {
  unsigned int kept = 0;
  for (unsigned int i = 0; i < stale_count; i++) {
    int duplicate = 0;
    for (unsigned int j = 0; j < fresh_count; j++) {
      if (stale[i].pid == fresh[j].pid) {
        duplicate = 1;
        break;
      }
    }
    if (!duplicate) {
      if (kept != i) {
        stale[kept] = stale[i];
      }
      kept++;
      continue;
    }
    LOGGER(DETAIL, "process id %d owns both a compute and a graphics context; counted once, "
                   "from the later enumeration", stale[i].pid);
  }
  return kept;
}

/* nvmlDeviceGetMemoryInfo_v2 wants its struct version filled in. */
#define VGPU_NVML_MEMORY_V2 ((unsigned int)(sizeof(nvmlMemory_v2_t) | (2U << 24)))

/* Device memory in use as NVML reports it, unhooked. _v2 leaves the driver's
 * reserved memory out of `used`, which keeps the cap on orphans tight. */
static int device_used_bytes(nvmlDevice_t device, uint64_t *used) {
  nvmlMemory_v2_t v2;
  memset(&v2, 0, sizeof(v2));
  v2.version = VGPU_NVML_MEMORY_V2;
  if (NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetMemoryInfo_v2, device, &v2) ==
      NVML_SUCCESS) {
    *used = v2.used;
    return 0;
  }
  nvmlMemory_t v1;
  memset(&v1, 0, sizeof(v1));
  nvmlReturn_t ret = NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetMemoryInfo, device, &v1);
  if (ret != NVML_SUCCESS) {
    LOGGER(WARNING, "nvmlDeviceGetMemoryInfo call failed, return: %d, str: %s", ret,
           NVML_ERROR(nvml_library_entry, ret));
    return -1;
  }
  *used = v1.used;
  return 0;
}

static uint64_t attributed_bytes(const nvmlProcessInfo_t *pids, unsigned int count) {
  uint64_t sum = 0;
  for (unsigned int i = 0; i < count; i++) {
    /* all ones is NVML_VALUE_NOT_AVAILABLE */
    if (pids[i].usedGpuMemory != ~0ULL) {
      sum += pids[i].usedGpuMemory;
    }
  }
  return sum;
}

/* Memory held only through exported fds is charged to no process by NVML, so it
 * is added here, capped by what the device uses beyond all processes together
 * (include/orphan.h). The two lists are the deduplicated device-wide ones, not
 * filtered by ownership: the registry belongs to this accounting unit already,
 * and NVML is only asked what nobody is charged for. */
static void charge_orphaned_exports(size_t *used_memory, nvmlDevice_t device,
                                    const nvmlProcessInfo_t *compute, unsigned int compute_count,
                                    const nvmlProcessInfo_t *graphics, unsigned int graphics_count) {
  if (likely(!orphan_registry_active())) {
    return;
  }
  int host_index = get_host_device_index_by_nvml_device(device);
  if (host_index < 0) {
    return;
  }
  uint64_t orphan = orphan_released_bytes((uint32_t)host_index);
  if (orphan == 0) {
    return;
  }
  uint64_t device_used = 0, charge = orphan;
  /* without a device figure there is no cap: charging all of it can only
   * over-count */
  if (device_used_bytes(device, &device_used) == 0) {
    charge = orphan_cap(orphan, device_used,
                        attributed_bytes(compute, compute_count) +
                            attributed_bytes(graphics, graphics_count));
  }
  LOGGER(VERBOSE, "orphaned exports on host device %d: %llu bytes, charged %llu", host_index,
         (unsigned long long)orphan, (unsigned long long)charge);
  *used_memory += charge;
}

/* The container's usage of the device, and this process's own entry of the
 * same enumeration in *self_used when that is not NULL. */
static memory_sample_t used_memory_of_device(nvmlDevice_t device, size_t *used_memory, size_t *self_used) {
  nvmlProcessInfo_t compute_pids[MAX_PIDS];
  nvmlProcessInfo_t graphic_pids[MAX_PIDS];
  unsigned int compute_count = MAX_PIDS;
  unsigned int graphic_count = MAX_PIDS;
  /* Shared by both accumulation passes below and deliberately loaded only
   * after BOTH enumerations have run; see load_container_pids. */
  container_pid_cache_t container_pids = {.loaded = 0};

  /* Set, not accumulate. Every caller asks for one device's total and starts
   * from zero, and the failure paths below have to leave a defined value. */
  *used_memory = 0;
  if (self_used != NULL) {
    *self_used = 0;
  }

  nvmlReturn_t ret = _nvmlDeviceGetComputeRunningProcesses(device, &compute_count, compute_pids);
  int compute_ok = ret == NVML_SUCCESS && compute_count <= MAX_PIDS;
  if (unlikely(ret)) {
    /* Only this list is lost. Reporting zero for the whole device because the
     * compute enumeration failed would hide however much the graphics
     * processes are holding, and the memory limit is enforced against this
     * number -- under-reporting hands the container the rest of the card.
     * NVML also rewrites the count on failure (INSUFFICIENT_SIZE reports the
     * size it wanted), so it has to be reset rather than trusted. */
    LOGGER(ERROR, "nvmlDeviceGetComputeRunningProcesses call failed, return: %d, str: %s",
                   ret, NVML_ERROR(nvml_library_entry, ret));
    compute_count = 0;
  }
  compute_count = clamp_process_count(compute_count, "compute");

  ret = _nvmlDeviceGetGraphicsRunningProcesses(device, &graphic_count, graphic_pids);
  int graphics_ok = (ret == NVML_SUCCESS && graphic_count <= MAX_PIDS) ||
                    ret == NVML_ERROR_NOT_SUPPORTED || ret == NVML_ERROR_FUNCTION_NOT_FOUND;
  if (unlikely(ret)) {
    LOGGER(ERROR, "nvmlDeviceGetGraphicsRunningProcesses call failed, return: %d, str: %s",
                   ret, NVML_ERROR(nvml_library_entry, ret));
    graphic_count = 0;
  }
  graphic_count = clamp_process_count(graphic_count, "graphics");

  /* The graphics enumeration ran second, so for a process in both lists its
   * entry there is the newer sample. Keep that one. */
  compute_count = drop_pids_present_in(compute_pids, compute_count, graphic_pids, graphic_count);

  /* Both passes below share one pids.config snapshot, and it is loaded here --
   * after both enumerations -- rather than during the first pass. A process
   * that appears between the two NVML calls registers before this point, so
   * the snapshot that decides whether it is ours is newer than the list it
   * shows up in. Loading during the first pass would judge the second list
   * against a snapshot older than the list itself and could miss it. */
  compute_ok &= accumulate_used_memory(used_memory, self_used, compute_pids, compute_count, &container_pids);
  graphics_ok &= accumulate_used_memory(used_memory, self_used, graphic_pids, graphic_count, &container_pids);

  charge_orphaned_exports(used_memory, device, compute_pids, compute_count, graphic_pids,
                          graphic_count);

  LOGGER(VERBOSE, "total used memory: %zu", *used_memory);
  return compute_ok && graphics_ok ? MEMORY_SAMPLE_COMPLETE : MEMORY_SAMPLE_INCOMPLETE;
}

void get_used_gpu_memory_by_device(void *arg, nvmlDevice_t device) {
  (void)used_memory_of_device(device, (size_t *)arg, NULL);
}

/* The container's usage of the device NVML numbers nvml_index: 0, or -1 with
 * *used_memory 0 when NVML has no handle for it. */
static int get_used_gpu_memory_by_nvml_index(int nvml_index, size_t *used_memory, size_t *self_used,
                                           memory_sample_t *sample) {
  nvmlDevice_t dev;
  if (self_used != NULL) {
    *self_used = 0;
  }
  nvmlReturn_t ret = _nvmlDeviceGetHandleByIndex(nvml_index, &dev);
  if (unlikely(ret)) {
    *used_memory = 0;
    LOGGER(ERROR, "nvmlDeviceGetHandleByIndex call failed, nvml device: %d, return: %d, str: %s",
                   nvml_index, ret, NVML_ERROR(nvml_library_entry, ret));
    return -1;
  }

  memory_sample_t status = used_memory_of_device(dev, used_memory, self_used);
  if (sample != NULL) *sample = status;
  return 0;
}

static memory_sample_t get_used_gpu_memory(void *arg, CUdevice device) {
  size_t *used_memory = arg;

  int nvml_index = get_nvml_device_index_by_cuda_device(device);
  if (nvml_index < 0) {
    *used_memory = 0;
    LOGGER(ERROR, "cuda device %d cannot find the corresponding nvml devices", device);
    return MEMORY_SAMPLE_INCOMPLETE;
  }
  memory_sample_t sample = MEMORY_SAMPLE_INCOMPLETE;
  get_used_gpu_memory_by_nvml_index(nvml_index, used_memory, NULL, &sample);
  return sample;
}

/* For the Vulkan layer, which knows a device by its slot only. */
int get_used_gpu_memory_and_self_by_host_index(int host_index, size_t *used, size_t *self_used) {
  int nvml_index = get_nvml_device_index_by_host_index(host_index);
  if (nvml_index < 0) {
    *used = 0;
    if (self_used != NULL) {
      *self_used = 0;
    }
    LOGGER(ERROR, "host device %d cannot find the corresponding nvml device", host_index);
    return -1;
  }
  return get_used_gpu_memory_by_nvml_index(nvml_index, used, self_used, NULL);
}

int get_used_gpu_memory_by_host_index(int host_index, size_t *used) {
  return get_used_gpu_memory_and_self_by_host_index(host_index, used, NULL);
}

static memory_sample_t sample_gpu_budget_once(int index, nvmlDevice_t device, size_t *used, size_t *self_used) {
  if (device != NULL) return used_memory_of_device(device, used, self_used);
  memory_sample_t sample = MEMORY_SAMPLE_INCOMPLETE;
  get_used_gpu_memory_by_nvml_index(index, used, self_used, &sample);
  return sample;
}

static int sample_gpu_budget_complete(int host_index, nvmlDevice_t device, size_t *used, size_t *self_used) {
  int index = device == NULL ? get_nvml_device_index_by_host_index(host_index) : -1;
  if (device == NULL && index < 0) {
    *used = 0;
    if (self_used) *self_used = 0;
    return 0;
  }
  if (sample_gpu_budget_once(index, device, used, self_used) == MEMORY_SAMPLE_COMPLETE) return 1;
  size_t first_used = *used;
  size_t first_self = self_used ? *self_used : 0;
  if (sample_gpu_budget_once(index, device, used, self_used) == MEMORY_SAMPLE_COMPLETE) return 1;
  if (*used < first_used) {
    *used = first_used;
    if (self_used) *self_used = first_self;
  }
  return 0;
}

#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
/* Restricted Pascal experiment. All accesses require the real device lock. */
enum { HEAP_LEDGER_RESERVED = 1, HEAP_LEDGER_UNCERTAIN = 2 };
#define HEAP_LEDGER_LIMIT (512ULL << 20)
#define HEAP_LEDGER_BACKING (514ULL << 20)
#define HEAP_LEDGER_SLOTS 32

typedef struct {
  uint64_t context_id;
  uint64_t before_self;
  uint64_t memory_epoch;
  uint64_t start_ticks;
  uint64_t pid_namespace;
  pid_t pid;
  uint32_t phase;
} heap_ledger_entry_t;

static uint64_t g_heap_unfenced_epoch;
static unsigned int g_heap_unfenced_active;
/* Captured and otherwise untracked queued releases cannot be fenced. */
static int g_heap_async_untracked;
static uint64_t g_heap_async_sequence;
static void heap_ledger_release(const gpu_device_lock_t *lock, unsigned long long destroyed_id);
static int heap_ledger_destroy_host(void);

#define HEAP_ASYNC_STREAMS 32
typedef struct {
  CUstream stream;
  unsigned long long context_id;
  uint64_t sequence;
  int retired;
} heap_async_stream_t;

/* Entries are process-local and protected by the corresponding device lock. */
static heap_async_stream_t g_heap_async_streams[MAX_DEVICE_COUNT][HEAP_ASYNC_STREAMS];

#ifdef VGPU_TEST_HEAP_LEDGER
static void heap_async_test_status(const char *status) {
  if (getenv("VGPU_TEST_HEAP_ASYNC_TRACE")) printf("heap async: %s\n", status);
}
#else
#define heap_async_test_status(status) ((void)0)
#endif

#ifdef VGPU_TEST_HEAP_LEDGER
extern int vgpu_test_heap_mixed_publish(void) __attribute__((weak));
#endif

static int heap_ledger_enabled(void) {
  const char *value = getenv("VGPU_EXPERIMENTAL_HEAP_LEDGER");
  return value && strcmp(value, "1") == 0;
}

static int heap_ledger_open(int host, int create) {
  char path[PATH_MAX];
  int count = snprintf(path, sizeof(path), "%s/heap-reservation-v3-%d", session_path(SESSION_LOCK_DIR), host);
  if (count < 0 || (size_t)count >= sizeof(path)) {
    errno = ENAMETOOLONG;
    return -1;
  }
  return open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW | (create ? O_CREAT : 0), 0600);
}

static int heap_ledger_read(int fd, int slot, heap_ledger_entry_t *entry) {
  ssize_t bytes = pread(fd, entry, sizeof(*entry), (off_t)slot * sizeof(*entry));
  if (bytes == 0) {
    *entry = (heap_ledger_entry_t){0};
    return 1;
  }
  return bytes == sizeof(*entry) && entry->phase <= HEAP_LEDGER_UNCERTAIN;
}

static int heap_ledger_write(int fd, int slot, const heap_ledger_entry_t *entry) {
  return pwrite(fd, entry, sizeof(*entry), (off_t)slot * sizeof(*entry)) == sizeof(*entry);
}

/* 1 live and identified, 0 known dead, -1 unknown. A failed parse or
 * inaccessible procfs must never reclaim a live owner's promise. */
static int heap_process_identity(pid_t pid, uint64_t *ticks) {
  char path[64], contents[1024];
  snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    /* A procfs mount may hide a live process. Confirm ESRCH in our PID
     * namespace before treating a missing stat as proof of death. */
    return errno == ENOENT && kill(pid, 0) < 0 && errno == ESRCH ? 0 : -1;
  }
  ssize_t n = read(fd, contents, sizeof(contents) - 1);
  close(fd);
  if (n <= 0) return -1;
  contents[n] = '\0';
  char *fields = strrchr(contents, ')');
  if (!fields || fields[1] != ' ' || !fields[2] || fields[3] != ' ') return -1;
  if (fields[2] == 'Z' || fields[2] == 'X') return 0;
  fields += 4;
  for (int field = 4; field < 22; field++) {
    fields = strchr(fields, ' ');
    if (!fields) return -1;
    fields++;
  }
  char *end;
  errno = 0;
  *ticks = strtoull(fields, &end, 10);
  return errno || end == fields || *end != ' ' || !*ticks ? -1 : 1;
}

typedef struct {
  int owned;
  int empty;
  unsigned count;
  int uncertain;
  int same_pid_uncertain;
  heap_ledger_entry_t entry;
  uint64_t pid_namespace;
  uint64_t start_ticks;
} heap_ledger_view_t;

static int heap_ledger_scan(int fd, unsigned long long context_id, heap_ledger_view_t *view) {
  struct stat ns;
  pid_t self = getpid();
  *view = (heap_ledger_view_t){.owned = -1, .empty = -1};
  if (stat("/proc/self/ns/pid", &ns) != 0 || heap_process_identity(self, &view->start_ticks) != 1)
    return 0;
  view->pid_namespace = ns.st_ino;
  for (int slot = 0; slot < HEAP_LEDGER_SLOTS; slot++) {
    heap_ledger_entry_t entry;
    if (!heap_ledger_read(fd, slot, &entry)) return 0;
    if (entry.phase != 0) {
      if (entry.pid <= 0 || !entry.context_id || !entry.start_ticks || !entry.pid_namespace) return 0;
      if (entry.pid_namespace == view->pid_namespace) {
        uint64_t ticks = 0;
        int state = entry.pid == self ? 1 : heap_process_identity(entry.pid, &ticks);
        if (entry.pid == self) ticks = view->start_ticks;
        if (state == 0 || (state == 1 && ticks != entry.start_ticks)) {
          entry = (heap_ledger_entry_t){0};
          if (!heap_ledger_write(fd, slot, &entry)) return 0;
        }
      }
    }
    if (entry.phase == 0) {
      if (view->empty == -1) view->empty = slot;
      continue;
    }
    view->count++;
    int same_pid = entry.pid_namespace == view->pid_namespace && entry.pid == self;
    if (same_pid && context_id && entry.context_id == context_id) {
      if (view->owned >= 0) return 0;
      view->owned = slot;
      view->entry = entry;
    }
    if (entry.phase == HEAP_LEDGER_UNCERTAIN) {
      view->uncertain = 1;
      if (same_pid && entry.context_id != context_id) view->same_pid_uncertain = 1;
    }
  }
  return 1;
}

static unsigned long long heap_ledger_context_id(CUcontext ctx) {
  unsigned long long id = 0;
  if (ctx && CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetId, ctx, &id) == CUDA_SUCCESS) return id;
  return 0;
}

static unsigned long long heap_ledger_current_id(void) {
  CUcontext ctx = NULL;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &ctx) != CUDA_SUCCESS) return 0;
  return heap_ledger_context_id(ctx);
}

/* A successful query proves every previously enqueued operation in this
 * explicit stream has completed. It says nothing about pool residency. */
static int heap_async_ready(const gpu_device_lock_t *lock) {
  if (__atomic_load_n(&g_heap_async_untracked, __ATOMIC_ACQUIRE)) return 0;
  heap_async_stream_t *entries = g_heap_async_streams[lock->device_index];
  int pending = 0;
  for (int i = 0; i < HEAP_ASYNC_STREAMS; i++) pending |= entries[i].stream != NULL;
  if (!pending) return 1;
  if (pthread_rwlock_tryrdlock(&g_capture_gate) != 0) return 0;
  int ready = !capture_maybe_open();
  if (ready) {
    for (int i = 0; i < HEAP_ASYNC_STREAMS; i++) {
      heap_async_stream_t *entry = &entries[i];
      if (!entry->stream) continue;
      if (!entry->retired && entry->stream != CU_STREAM_LEGACY &&
          entry->stream != CU_STREAM_PER_THREAD &&
          CUDA_INTERNAL_CHECK(cuda_library_entry, cuStreamQuery, entry->stream) == CUDA_SUCCESS) {
        *entry = (heap_async_stream_t){0};
        heap_async_test_status("stream completed");
      } else {
        ready = 0;
        heap_async_test_status("stream pending");
      }
    }
  }
  pthread_rwlock_unlock(&g_capture_gate);
  return ready;
}

typedef struct {
  gpu_device_lock_t lock;
  heap_async_stream_t *slot;
  unsigned long long context_id;
  uint64_t capture_epoch;
  CUstream stream;
  int foreign_context;
} heap_async_free_t;

static void heap_async_begin(heap_async_free_t *pending, CUdeviceptr ptr, CUstream stream, int ptsz) {
  if (!ptr || !heap_ledger_enabled()) return;
  pending->capture_epoch = __atomic_load_n(&g_heap_capture_epoch, __ATOMIC_ACQUIRE);
  pending->stream = stream ? stream : (ptsz ? CU_STREAM_PER_THREAD : CU_STREAM_LEGACY);
  if (pthread_rwlock_tryrdlock(&g_capture_gate) == 0) {
    CUcontext current = NULL;
    if (!capture_maybe_open() && !stream_is_capturing(stream, ptsz) &&
        CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &current) == CUDA_SUCCESS && current) {
      CUcontext owner = pending->stream == CU_STREAM_LEGACY || pending->stream == CU_STREAM_PER_THREAD
                            ? current : stream_context(stream, ptsz);
      pending->context_id = heap_ledger_context_id(owner);
      pending->foreign_context = owner != current;
    }
    pthread_rwlock_unlock(&g_capture_gate);
  }
  /* Heap reservations are supported only with one visible device. */
  int host = pending->context_id ? heap_ledger_destroy_host() : -1;
  if (host >= 0 && lock_gpu_budget(&pending->lock, host)) {
    heap_async_stream_t *entries = g_heap_async_streams[host];
    for (int i = 0; i < HEAP_ASYNC_STREAMS; i++) {
      if (entries[i].stream == pending->stream && !entries[i].retired &&
          entries[i].context_id == pending->context_id) {
        pending->slot = &entries[i];
        break;
      }
      if (!entries[i].stream && !pending->slot) pending->slot = &entries[i];
    }
    if (pending->slot) return;
  }
  /* Captured frees and streams whose lifetime cannot be tracked may run
   * after any later sample. Preserve their native behavior and refuse to
   * infer first backing from process deltas in this process. */
  __atomic_store_n(&g_heap_async_untracked, 1, __ATOMIC_RELEASE);
  heap_async_test_status("untracked release");
}

static void heap_async_finish(heap_async_free_t *pending, CUresult result) {
  if (pending->slot && result == CUDA_SUCCESS) {
    if (!capture_maybe_open() &&
        pending->capture_epoch == __atomic_load_n(&g_heap_capture_epoch, __ATOMIC_ACQUIRE)) {
      *pending->slot = (heap_async_stream_t){
          .stream = pending->stream, .context_id = pending->context_id,
          .sequence = __atomic_add_fetch(&g_heap_async_sequence, 1, __ATOMIC_ACQ_REL),
      };
      heap_ledger_release(&pending->lock, 0);
      heap_async_test_status(pending->stream == CU_STREAM_LEGACY ? "legacy queued" :
                             pending->stream == CU_STREAM_PER_THREAD ? "PTDS queued" :
                             pending->foreign_context ? "foreign context queued" : "queued");
    } else {
      __atomic_store_n(&g_heap_async_untracked, 1, __ATOMIC_RELEASE);
      heap_async_test_status("untracked release");
    }
  }
  unlock_gpu_device(&pending->lock);
}

/* The application has already synchronized its context. A sequence snapshot
 * taken before that call excludes concurrent submissions that could have
 * missed the synchronization. No query of a retired or implicit stream. */
static void heap_async_context_synced(const gpu_device_lock_t *lock, unsigned long long id,
                                      uint64_t through) {
  if (!id || !through || lock->fd < 0) return;
  heap_async_stream_t *entries = g_heap_async_streams[lock->device_index];
  for (int i = 0; i < HEAP_ASYNC_STREAMS; i++) {
    heap_async_stream_t *entry = &entries[i];
    if (entry->context_id == id && entry->sequence <= through) {
      *entry = (heap_async_stream_t){0};
      heap_async_test_status("owner synchronization completed");
    }
  }
}

static int heap_ledger_profile(int host) {
  if (!heap_ledger_enabled() || get_device_snapshot(host).memory_oversold) return 0;
  int devices;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGetCount, &devices) != CUDA_SUCCESS ||
      devices != 1) return 0;
  nvmlDevice_t device;
  char name[96], driver[NVML_SYSTEM_DRIVER_VERSION_BUFFER_SIZE];
  int index = get_nvml_device_index_by_host_index(host);
  return index >= 0 && _nvmlDeviceGetHandleByIndex(index, &device) == NVML_SUCCESS &&
         NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetName, device, name, sizeof(name)) == NVML_SUCCESS &&
         NVML_INTERNAL_CALL(nvml_library_entry, nvmlSystemGetDriverVersion, driver, sizeof(driver)) == NVML_SUCCESS &&
         strcmp(name, "NVIDIA GeForce GTX 1050 Ti") == 0 && strcmp(driver, "580.196.07") == 0;
}

static CUresult heap_ledger_set(int host, size_t value) {
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  if (!lock_gpu_budget(&lock, host)) return CUDA_ERROR_OUT_OF_MEMORY;
  int fd = heap_ledger_open(host, 1);
  CUresult rc = CUDA_ERROR_OUT_OF_MEMORY;
  unsigned long long id = heap_ledger_current_id();
  heap_ledger_view_t view;
  if (fd < 0 || !id || !heap_ledger_scan(fd, id, &view)) goto out;
  heap_ledger_entry_t entry = view.entry;
  if (value > (8ULL << 20) && value != HEAP_LEDGER_LIMIT) {
    rc = CUDA_ERROR_NOT_SUPPORTED;
    goto out;
  }
  if (value != HEAP_LEDGER_LIMIT || entry.phase) {
    rc = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxSetLimit, CU_LIMIT_MALLOC_HEAP_SIZE, value);
    if (rc == CUDA_SUCCESS && entry.phase && value < HEAP_LEDGER_LIMIT) {
      size_t readback;
      if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetLimit, &readback,
                              CU_LIMIT_MALLOC_HEAP_SIZE) == CUDA_SUCCESS && readback < HEAP_LEDGER_LIMIT &&
          entry.phase == HEAP_LEDGER_RESERVED)
        (void)heap_ledger_write(fd, view.owned, &(heap_ledger_entry_t){0});
    }
    goto out;
  }
  size_t old;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetLimit, &old,
                          CU_LIMIT_MALLOC_HEAP_SIZE) != CUDA_SUCCESS) goto out;
  if (old >= value) {
    /* The limit is already set. Preserve the driver's result, including
     * INVALID_VALUE once backing exists, without reserving it again. */
    rc = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxSetLimit, CU_LIMIT_MALLOC_HEAP_SIZE, value);
    goto out;
  }
  if (!heap_async_ready(&lock)) {
    if (__atomic_load_n(&g_heap_async_untracked, __ATOMIC_ACQUIRE)) rc = CUDA_ERROR_NOT_SUPPORTED;
    goto out;
  }
  size_t used, vmem;
  if (view.empty < 0 || view.uncertain || !sample_gpu_budget_complete(host, NULL, &used, NULL)) goto out;
  get_used_gpu_virt_memory(&vmem, host);
  size_t total = get_device_snapshot(host).total_memory;
  if ((__uint128_t)used + vmem + HEAP_LEDGER_BACKING * (view.count + 1) > total) goto out;
  entry = (heap_ledger_entry_t){.context_id = id, .pid = getpid(), .phase = HEAP_LEDGER_RESERVED,
                               .pid_namespace = view.pid_namespace, .start_ticks = view.start_ticks};
  if (!heap_ledger_write(fd, view.empty, &entry)) goto out;
  rc = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxSetLimit, CU_LIMIT_MALLOC_HEAP_SIZE, value);
  if (rc != CUDA_SUCCESS) {
    (void)heap_ledger_write(fd, view.empty, &(heap_ledger_entry_t){0});
  } else {
    size_t actual;
    if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetLimit, &actual,
                            CU_LIMIT_MALLOC_HEAP_SIZE) != CUDA_SUCCESS || actual != value) {
      entry.before_self = UINT64_MAX;
      entry.phase = HEAP_LEDGER_UNCERTAIN;
      (void)heap_ledger_write(fd, view.empty, &entry);
    }
  }
out:
  if (fd >= 0) close(fd);
  unlock_gpu_device(&lock);
  return rc;
}

static int heap_ledger_transition(const gpu_device_lock_t *lock, int before) {
  if (lock->fd < 0 || !heap_ledger_enabled()) return 1;
  int host = lock->device_index;
  int fd = heap_ledger_open(host, 0);
  if (fd < 0) return errno == ENOENT;
  int ready = 1;
  heap_ledger_view_t view;
  if (!heap_ledger_scan(fd, heap_ledger_current_id(), &view)) {
    ready = 0;
    goto out;
  }
  heap_ledger_entry_t entry = view.entry;
  size_t used, self_used;
  if (before > 0) {
    if (view.same_pid_uncertain || entry.phase == HEAP_LEDGER_UNCERTAIN) {
      ready = 0;
      goto out;
    }
    if (entry.phase == HEAP_LEDGER_RESERVED) {
      uint64_t epoch = __atomic_load_n(&g_heap_unfenced_epoch, __ATOMIC_ACQUIRE);
      ready = heap_async_ready(lock) &&
              !__atomic_load_n(&g_heap_unfenced_active, __ATOMIC_ACQUIRE) &&
              sample_gpu_budget_complete(host, NULL, &used, &self_used) &&
              !__atomic_load_n(&g_heap_async_untracked, __ATOMIC_ACQUIRE) &&
              epoch == __atomic_load_n(&g_heap_unfenced_epoch, __ATOMIC_ACQUIRE);
      if (!ready) goto out;
      entry.before_self = self_used;
      entry.memory_epoch = epoch;
      entry.phase = HEAP_LEDGER_UNCERTAIN;
      ready = heap_ledger_write(fd, view.owned, &entry);
    }
    goto out;
  }
  if (entry.phase != HEAP_LEDGER_UNCERTAIN) goto out;
#ifdef VGPU_TEST_HEAP_LEDGER
  if (before == 0 && getenv("VGPU_TEST_HEAP_HANDOFF_SAMPLE_LOSS")) {
    puts("handoff: backing sample unavailable");
    fflush(stdout);
    goto out;
  }
#endif
  size_t limit;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetLimit, &limit, CU_LIMIT_MALLOC_HEAP_SIZE) != CUDA_SUCCESS ||
      limit != HEAP_LEDGER_LIMIT) goto out;
  CUresult signal = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxSetLimit, CU_LIMIT_MALLOC_HEAP_SIZE, limit);
  if (signal == CUDA_SUCCESS) {
    entry.phase = HEAP_LEDGER_RESERVED;
    (void)heap_ledger_write(fd, view.owned, &entry);
  } else if (signal == CUDA_ERROR_INVALID_VALUE &&
             heap_async_ready(lock) &&
             !__atomic_load_n(&g_heap_unfenced_active, __ATOMIC_ACQUIRE) &&
             sample_gpu_budget_complete(host, NULL, &used, &self_used) &&
             !__atomic_load_n(&g_heap_async_untracked, __ATOMIC_ACQUIRE) &&
             entry.memory_epoch == __atomic_load_n(&g_heap_unfenced_epoch, __ATOMIC_ACQUIRE) &&
             self_used >= entry.before_self && self_used - entry.before_self == HEAP_LEDGER_BACKING) {
#ifdef VGPU_TEST_HEAP_LEDGER
    if (getenv("VGPU_TEST_HEAP_MIXED") &&
        (!vgpu_test_heap_mixed_publish || vgpu_test_heap_mixed_publish() != 0)) {
      LOGGER(FATAL, "same-PID Vulkan peer did not wait for heap publication");
    }
    int pause = getenv("VGPU_TEST_HEAP_HANDOFF_PAUSE") != NULL;
    if (pause) {
      puts("handoff: driver returned");
      fflush(stdout);
      char command[16];
      if (!fgets(command, sizeof(command), stdin) || strcmp(command, "publish\n"))
        LOGGER(FATAL, "heap ledger test did not receive publish command");
    }
#endif
    if (!heap_ledger_write(fd, view.owned, &(heap_ledger_entry_t){0}))
      LOGGER(ERROR, "could not settle heap reservation on device %d", host);
#ifdef VGPU_TEST_HEAP_LEDGER
    if (pause) {
      puts("handoff: published");
      fflush(stdout);
    }
#endif
  }
out:
  close(fd);
  return ready;
}

static int heap_ledger_current_host(void) {
  CUdevice device;
  if (!heap_ledger_enabled() ||
      CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device) != CUDA_SUCCESS) return -1;
  return get_host_device_index_by_cuda_device(device);
}

static int heap_ledger_destroy_host(void) {
  if (!heap_ledger_enabled()) return -1;
  int devices;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGetCount, &devices) != CUDA_SUCCESS ||
      devices != 1) return -1;
  /* The destroyed context need not be current. The experiment reserves
   * heaps only when a single physical device is visible. */
  return get_host_device_index_by_cuda_device(0);
}

/* Releases can change PID usage even when there is no admission. If a
 * driver sample was lost, a later delta cannot span another such change. */
static void heap_ledger_release(const gpu_device_lock_t *lock, unsigned long long destroyed_id) {
  if (lock->fd < 0) return;
  int host = lock->device_index;
  if (destroyed_id) {
    for (int i = 0; i < HEAP_ASYNC_STREAMS; i++) {
      heap_async_stream_t *entry = &g_heap_async_streams[host][i];
      if (entry->context_id == destroyed_id) *entry = (heap_async_stream_t){0};
    }
  }
  int fd = heap_ledger_open(host, 0);
  if (fd >= 0) {
    heap_ledger_view_t view;
    if (heap_ledger_scan(fd, destroyed_id, &view)) {
      if (view.owned >= 0 && !heap_ledger_write(fd, view.owned, &(heap_ledger_entry_t){0}))
        LOGGER(ERROR, "could not remove destroyed context heap reservation on device %d", host);
      if (view.same_pid_uncertain) {
        for (int slot = 0; slot < HEAP_LEDGER_SLOTS; slot++) {
          heap_ledger_entry_t entry;
          if (!heap_ledger_read(fd, slot, &entry)) break;
          if (entry.phase == HEAP_LEDGER_UNCERTAIN && entry.pid == getpid() &&
              entry.pid_namespace == view.pid_namespace && entry.start_ticks == view.start_ticks) {
            entry.before_self = UINT64_MAX;
            if (!heap_ledger_write(fd, slot, &entry)) break;
          }
        }
      }
    }
    close(fd);
  }
}

int vgpu_heap_vulkan_release_begin(int host, gpu_device_lock_t *lock) {
  if (!heap_ledger_enabled()) return 0;
  if (host >= 0 && lock_gpu_budget(lock, host)) return 1;
  /* vkFreeMemory cannot return an error to the caller. Preserve its
   * release and invalidate affected in-process samples if the wait fails. */
  __atomic_add_fetch(&g_heap_unfenced_active, 1, __ATOMIC_ACQ_REL);
  __atomic_add_fetch(&g_heap_unfenced_epoch, 1, __ATOMIC_ACQ_REL);
  return 2;
}

void vgpu_heap_vulkan_release_end(gpu_device_lock_t *lock, int mode) {
  if (mode == 1) {
    heap_ledger_release(lock, 0);
    unlock_gpu_device(lock);
  } else if (mode == 2) {
    __atomic_add_fetch(&g_heap_unfenced_epoch, 1, __ATOMIC_ACQ_REL);
    __atomic_sub_fetch(&g_heap_unfenced_active, 1, __ATOMIC_ACQ_REL);
  }
}
#endif

int sample_gpu_budget_usage(int host_index, nvmlDevice_t device, size_t *used, size_t *self_used) {
  int complete = sample_gpu_budget_complete(host_index, device, used, self_used);
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  if (complete && heap_ledger_enabled()) {
    int fd = heap_ledger_open(host_index, 0);
    if (fd < 0) return errno == ENOENT;
    heap_ledger_view_t view;
    complete = heap_ledger_scan(fd, 0, &view) && !view.uncertain;
    close(fd);
    if (complete) {
      size_t pending = HEAP_LEDGER_BACKING * view.count;
      if (*used > SIZE_MAX - pending) return 0;
      *used += pending;
    }
  }
#endif
  return complete;
}

#ifdef VGPU_TEST_HEAP_TOKEN
/* Fixed-size fixture only. The record is owned by the test controller and
 * is not consulted by production allocation hooks. */
typedef struct {
  int state;
  size_t before;
} heap_token_test_t;

extern int vgpu_test_heap_before_publish(void) __attribute__((weak));

static void heap_token_test_begin(heap_token_test_t *test, const char *path,
                                  const gpu_device_lock_t *lock) {
  uint64_t pending;
  if (lock->fd < 0 || vgpu_test_heap_before_publish == NULL) {
    LOGGER(FATAL, "heap test requires an owned device lock and a publish callback");
    return;
  }
  test->state = open(path, O_RDWR | O_CLOEXEC);
  if (test->state < 0 || pread(test->state, &pending, sizeof(pending), 0) != sizeof(pending) ||
      pending != (514ULL << 20) ||
      !sample_gpu_budget_usage(lock->device_index, NULL, &test->before, NULL)) {
    LOGGER(FATAL, "heap test could not read its reservation and initial sample");
  }
}

static void heap_token_test_finish(heap_token_test_t *test, const gpu_device_lock_t *lock,
                                   CUresult result) {
  if (test->state < 0) return;
  size_t after;
  if (result != CUDA_SUCCESS ||
      !sample_gpu_budget_usage(lock->device_index, NULL, &after, NULL) ||
      after < test->before || after - test->before != (514ULL << 20) ||
      vgpu_test_heap_before_publish() != 0) {
    LOGGER(FATAL, "heap test did not observe isolated fixture backing");
  }
  uint64_t pending = 0;
  if (pwrite(test->state, &pending, sizeof(pending), 0) != sizeof(pending))
    LOGGER(FATAL, "heap test could not publish settlement");
  close(test->state);
}
#endif

static nvmlReturn_t get_process_utilization_samples(
  nvmlDevice_t device, nvmlProcessUtilizationSample_t *processes_sample,
  unsigned int *out_count, uint64_t last_seen) {

  unsigned int processes_num = *out_count;
  nvmlReturn_t res = NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetProcessUtilization,
                                        device, processes_sample, &processes_num, last_seen);
  if (res == NVML_SUCCESS) {
    *out_count = processes_num;
    return NVML_SUCCESS;
  }
  if (res != NVML_ERROR_NOT_SUPPORTED) {
    return res;
  }
  // Try using nvmlDeviceGetProcessesUtilizationInfo when nvmlDeviceGetProcessUtilization is not supported to improve compatibility.
  if (!NVML_FIND_ENTRY(nvml_library_entry, nvmlDeviceGetProcessesUtilizationInfo)){
    return res;
  }

  nvmlProcessUtilizationInfo_v1_t local_samples[*out_count];
  nvmlProcessesUtilizationInfo_v1_t info;
  info.version = nvmlProcessesUtilizationInfo_v1;
  info.processSamplesCount = 0;
  info.lastSeenTimeStamp = last_seen;
  info.procUtilArray = NULL;

  res = NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetProcessesUtilizationInfo, device, (nvmlProcessesUtilizationInfo_t *)&info);
  if (res == NVML_ERROR_INSUFFICIENT_SIZE) {
    info.procUtilArray = local_samples;
    info.processSamplesCount = *out_count;
    res = NVML_INTERNAL_CALL(nvml_library_entry, nvmlDeviceGetProcessesUtilizationInfo, device, (nvmlProcessesUtilizationInfo_t *)&info);
  }
  if (res != NVML_SUCCESS) {
    return res;
  }

  if (info.processSamplesCount > *out_count) {
    info.processSamplesCount = *out_count;
  }
  int i;
  for (i = 0; i < (int)info.processSamplesCount; i++) {
    processes_sample[i].pid = local_samples[i].pid;
    processes_sample[i].timeStamp = local_samples[i].timeStamp;
    processes_sample[i].smUtil = local_samples[i].smUtil;
    processes_sample[i].memUtil = local_samples[i].memUtil;
    processes_sample[i].encUtil = local_samples[i].encUtil;
    processes_sample[i].decUtil = local_samples[i].decUtil;
  }
  *out_count = info.processSamplesCount;
  return NVML_SUCCESS;
}

/* cuda_index is for logs only (-1 for a device attached without CUDA). */
static nvmlReturn_t get_gpu_process_from_local_nvml_driver(
  utilization_t *top_result, nvmlProcessUtilizationSample_t *processes_sample,
  unsigned int *processes_size, int cuda_index, int host_index, nvmlDevice_t dev) {
  struct timeval cur, prev;
  nvmlProcessInfo_t pids_on_device[MAX_PIDS];
  unsigned int running_processes = MAX_PIDS;

  // Only when the external SM watcher is enabled, will the nvml rollback log be output.
  if (g_vgpu_config->sm_watcher && g_device_util != NULL) {
    metrics_record_nvml_fallback(host_index);
  }

  nvmlReturn_t ret = _nvmlDeviceGetComputeRunningProcesses(dev, &running_processes, pids_on_device);
  if (unlikely(ret)) {
    LOGGER(VERBOSE, "nvmlDeviceGetComputeRunningProcesses can't get pids on cuda device %d, "
                    "return %d, str: %s", cuda_index, ret, NVML_ERROR(nvml_library_entry, ret));
    return ret;
  }

  top_result->sys_process_num = running_processes;

  if (running_processes == 0) {
    running_processes = MAX_PIDS;
    nvmlProcessInfo_t graphic_pids_on_device[MAX_PIDS];
    ret = _nvmlDeviceGetGraphicsRunningProcesses(dev, &running_processes, graphic_pids_on_device);
    if (likely(ret == NVML_SUCCESS)) {
      top_result->sys_process_num = running_processes;
    }
  }

  gettimeofday(&cur, NULL);
  struct timeval temp = {SM_UTIL_QUERY_WINDOW_MS / 1000, (SM_UTIL_QUERY_WINDOW_MS % 1000) * 1000};
  timersub(&cur, &temp, &prev);
  uint64_t microsec = (uint64_t)prev.tv_sec * 1000000ULL + prev.tv_usec;
  top_result->checktime = microsec;

  ret = get_process_utilization_samples(dev, processes_sample, processes_size, microsec);
  if (unlikely(ret)) {
    // Frequent calls to nvmlDeviceGetProcessUtilization may result in the return of NVML_ERROR_NOT_FOUND,
    // which is a normal phenomenon and should be avoided from printing these invalid logs.
    if (ret != NVML_ERROR_NOT_FOUND) {
      LOGGER(VERBOSE, "nvmlDeviceGetProcessUtilization can't get process utilization on cuda device %d, "
                      "return: %d, str: %s", cuda_index, ret, NVML_ERROR(nvml_library_entry, ret));
    }
    return ret;
  }

  // When using open source kernel modules, nvmlDeviceGetComputeRunningProcesses can only
  // query processes in the container namespace, while nvmlDeviceGetProcessUtilization
  // can query global processes, so it may need to be updated to the global process count here.
  if ((g_vgpu_config->compatibility_mode & OPEN_KERNEL_COMPATIBILITY_MODE) == OPEN_KERNEL_COMPATIBILITY_MODE) {
    if (*processes_size > running_processes) {
       top_result->sys_process_num = *processes_size;
    }
  }

  return NVML_SUCCESS;
}

int is_expired(unsigned long long lastTs) {
    struct timeval cur;
    gettimeofday(&cur, NULL);
    unsigned long long cur_us = cur.tv_sec * 1000000 + cur.tv_usec;
    if (cur_us <= lastTs) return 0;
    return (cur_us - lastTs) >= 5000000ULL; // 5,000,000 microsecond
}

static nvmlReturn_t get_gpu_process_from_external_watcher(
  utilization_t *top_result, nvmlProcessUtilizationSample_t *processes_sample,
  unsigned int *processes_size, int cuda_index, int host_index, nvmlDevice_t dev) {
  shared_file_t file = SHARED_FILE_INITIALIZER;
  int locked, expired = 0;
  pthread_cleanup_push(shared_file_close, &file);
  locked = device_util_read_lock(&file, host_index) >= 0;
  if (locked) {
    expired = is_expired(g_device_util->devices[host_index].lastSeenTimeStamp);
    if (!expired) {
      unsigned int actual_size = g_device_util->devices[host_index].process_util_samples_size;
      unsigned int copy_size = (*processes_size < actual_size) ? *processes_size : actual_size;
      if (copy_size > 0 && processes_sample != NULL) {
        memcpy(processes_sample, g_device_util->devices[host_index].process_util_samples,
               copy_size * sizeof(nvmlProcessUtilizationSample_t));
      }
      *processes_size = copy_size;

      if (g_device_util->devices[host_index].compute_processes_size >= g_device_util->devices[host_index].graphics_processes_size) {
        top_result->sys_process_num = g_device_util->devices[host_index].compute_processes_size;
      } else {
        top_result->sys_process_num = g_device_util->devices[host_index].graphics_processes_size;
      }
      top_result->checktime = (uint64_t)g_device_util->devices[host_index].lastSeenTimeStamp;
    }
  }
  pthread_cleanup_pop(1);
  if (!locked) {
    metrics_record_watcher_miss(host_index, METRICS_WATCHER_LOCK_MISS);
    LOGGER(WARNING, "failed to acquire read lock for host device %d, fallback to nvml driver", host_index);
    return get_gpu_process_from_local_nvml_driver(top_result, processes_sample, processes_size, cuda_index, host_index, dev);
  }
  if (expired) {
     metrics_record_watcher_miss(host_index, METRICS_WATCHER_EXPIRED);
     // Print tags for reuse utilization logs to prevent external SM Watcher from flashing logs after stopping.
     if ((g_util_log_tick[host_index]++ % WATCHER_UTIL_LOG_STRIDE) == 0) {
       LOGGER(WARNING, "host device %d process utilization time window timeout detected, fallback to nvml driver", host_index);
     }
     return get_gpu_process_from_local_nvml_driver(top_result, processes_sample, processes_size, cuda_index, host_index, dev);
  }
  return NVML_SUCCESS;
}

static nvmlReturn_t get_used_gpu_utilization(utilization_t *result, int cuda_index, int host_index, nvmlDevice_t dev) {
  utilization_t reading = {0};
  utilization_t *top_result = &reading;
  nvmlProcessUtilizationSample_t processes_sample[MAX_PIDS];
  unsigned int processes_num = MAX_PIDS;

  nvmlReturn_t ret;
  if (g_vgpu_config->sm_watcher && g_device_util != NULL) {
    ret = get_gpu_process_from_external_watcher(top_result, processes_sample, &processes_num, cuda_index, host_index, dev);
  } else {
    ret = get_gpu_process_from_local_nvml_driver(top_result, processes_sample, &processes_num, cuda_index, host_index, dev);
  }
  if (unlikely(ret != NVML_SUCCESS)) return ret;

  top_result->sample_ts = 0;
  for (unsigned int k = 0; k < processes_num; k++) {
    if (processes_sample[k].timeStamp > top_result->sample_ts) {
      top_result->sample_ts = processes_sample[k].timeStamp;
    }
  }
  top_result->user_current = 0;
  top_result->sys_current = 0;
  // In some versions of the driver, it is not possible to rely on nvmlDeviceGetComputeRunningProcesses
  // to obtain the number of processes in the entire namespace. Therefore, it is necessary to aggregate
  // the current container process number and calculate the difference with the global process number
  // top_result ->sys_process_num to obtain the accurate number of external processes.
  unsigned int current_processes_num = 0;

  int sm_util = 0;
  int codec_util = 0;

  int i;
  int matchOpenKernel = 0;
  int openKernelMode = (g_vgpu_config->compatibility_mode & OPEN_KERNEL_COMPATIBILITY_MODE) == OPEN_KERNEL_COMPATIBILITY_MODE;
  /* Read once for this whole device query instead of once per pid. Lazily
   * loaded, so a mode that never consults cgroups pays nothing. */
  self_cgroup_t self_cg;
  self_cgroup_init(&self_cg, (g_vgpu_config->compatibility_mode & CGROUPV1_COMPATIBILITY_MODE) ==
                                 CGROUPV1_COMPATIBILITY_MODE);

  if (processes_num == 0) {
    // If there are no processes running on the device, quickly skip them.
  } else if ((g_vgpu_config->compatibility_mode & SESSION_COMPATIBILITY_MODE) == SESSION_COMPATIBILITY_MODE) {
    /* sys_current counts everything on the card, user_current only this
     * session -- same split as the other modes, session membership deciding
     * which side a sample lands on. */
    int pids_size = MAX_PIDS;
    int pids_on_container[MAX_PIDS];
    get_container_pids_by_filepath(CONTAINER_PIDS_CONFIG_FILE_PATH, pids_on_container, &pids_size, 0);
    for (i = 0; i < processes_num; i++) {
      if (processes_sample[i].timeStamp < top_result->checktime) {
        continue;
      }
      top_result->valid = 1;
      sm_util = GET_VALID_VALUE(processes_sample[i].smUtil);
      codec_util = GET_VALID_VALUE(processes_sample[i].encUtil) + GET_VALID_VALUE(processes_sample[i].decUtil);
      codec_util = CODEC_NORMALIZE(codec_util);
      top_result->sys_current += sm_util + codec_util;
      if (pids_size > 0 &&
          check_device_pid_in_ordered_container_pids(processes_sample[i].pid, pids_on_container, pids_size) == 0) {
        top_result->user_current += sm_util + codec_util;
        current_processes_num++;
      }
    }
  } else if ((g_vgpu_config->compatibility_mode & CLIENT_COMPATIBILITY_MODE) == CLIENT_COMPATIBILITY_MODE) {
    int pids_size = MAX_PIDS;
    int pids_on_container[MAX_PIDS];
    // Normally, the server has already sorted the PID list during device registration, so there is no need to sort it again here.
    get_container_pids_by_filepath(CONTAINER_PIDS_CONFIG_FILE_PATH, pids_on_container, &pids_size, 0);
    if (likely(pids_size > 0)) {
      int matchClientMode = 0;
      for (i = 0; i < processes_num; i++) {
        if (processes_sample[i].timeStamp >= top_result->checktime) {
          top_result->valid = 1;
          sm_util = GET_VALID_VALUE(processes_sample[i].smUtil);
          codec_util = GET_VALID_VALUE(processes_sample[i].encUtil) + GET_VALID_VALUE(processes_sample[i].decUtil);
          codec_util = CODEC_NORMALIZE(codec_util);
          top_result->sys_current += sm_util + codec_util;
          if (!matchOpenKernel && check_device_pid_in_ordered_container_pids(processes_sample[i].pid, pids_on_container, pids_size) == 0) {
            matchClientMode = 1;
            top_result->user_current += sm_util + codec_util;
            current_processes_num++;
          } else if (!matchClientMode && openKernelMode && check_device_pid_in_local_container_pid(processes_sample[i].pid, &self_cg) == 0) {
            matchOpenKernel = 1;
            top_result->user_current += sm_util + codec_util;
            current_processes_num++;
          }
        }
      }
    }
  } else if ((g_vgpu_config->compatibility_mode & CGROUPV2_COMPATIBILITY_MODE) == CGROUPV2_COMPATIBILITY_MODE ||
             (g_vgpu_config->compatibility_mode & CGROUPV1_COMPATIBILITY_MODE) == CGROUPV1_COMPATIBILITY_MODE) {
    int matchCGroupMode = 0;
    for (i = 0; i < processes_num; i++) {
      if (processes_sample[i].timeStamp >= top_result->checktime) {
        top_result->valid = 1;
        sm_util = GET_VALID_VALUE(processes_sample[i].smUtil);
        codec_util = GET_VALID_VALUE(processes_sample[i].encUtil) + GET_VALID_VALUE(processes_sample[i].decUtil);
        codec_util = CODEC_NORMALIZE(codec_util);
        top_result->sys_current += sm_util + codec_util;
        if (!matchOpenKernel && check_device_pid_in_host_cgroup_container(processes_sample[i].pid, &self_cg) == 0) {
          matchCGroupMode = 1;
          top_result->user_current += sm_util + codec_util;
          current_processes_num++;
        } else if (!matchCGroupMode && openKernelMode && check_device_pid_in_local_container_pid(processes_sample[i].pid, &self_cg) == 0) {
          matchOpenKernel = 1;
          top_result->user_current += sm_util + codec_util;
          current_processes_num++;
        }
      }
    }
  } else if (openKernelMode) {
    for (i = 0; i < processes_num; i++) {
      if (processes_sample[i].timeStamp >= top_result->checktime) {
        top_result->valid = 1;
        sm_util = GET_VALID_VALUE(processes_sample[i].smUtil);
        codec_util = GET_VALID_VALUE(processes_sample[i].encUtil) + GET_VALID_VALUE(processes_sample[i].decUtil);
        codec_util = CODEC_NORMALIZE(codec_util);
        top_result->sys_current += sm_util + codec_util;
        if (check_device_pid_in_local_container_pid(processes_sample[i].pid, &self_cg) == 0) {
          matchOpenKernel = 1;
          top_result->user_current += sm_util + codec_util;
          current_processes_num++;
        }
      }
    }
  } else if (g_vgpu_config->compatibility_mode == HOST_COMPATIBILITY_MODE) {
    for (i = 0; i < processes_num; i++) {
      if (processes_sample[i].timeStamp >= top_result->checktime) {
        top_result->valid = 1;
        sm_util = GET_VALID_VALUE(processes_sample[i].smUtil);
        codec_util = GET_VALID_VALUE(processes_sample[i].encUtil) + GET_VALID_VALUE(processes_sample[i].decUtil);
        codec_util = CODEC_NORMALIZE(codec_util);
        top_result->sys_current += sm_util + codec_util;
        top_result->user_current += sm_util + codec_util;
        current_processes_num++;
      }
    }
  } else {
    LOGGER(FATAL, "unknown environment compatibility mode: %d", g_vgpu_config->compatibility_mode);
  }

  if (!top_result->valid) return NVML_ERROR_NOT_FOUND;
  top_result->external_process_num = current_processes_num >= top_result->sys_process_num ? 0 : top_result->sys_process_num - current_processes_num;
  *result = reading;
  if ((g_util_log_tick[host_index]++ % WATCHER_UTIL_LOG_STRIDE) == 0) {
    g_util_log_tick[host_index] = 1;
    LOGGER(VERBOSE, "cuda device: %d, host device: %d, sys util: %d, user util: %d (1/%d sampled)",
           cuda_index, host_index, top_result->sys_current, top_result->user_current,
           WATCHER_UTIL_LOG_STRIDE);
  }
  return NVML_SUCCESS;
}

/** hook entrypoint */
CUresult cuDriverGetVersion(int *driverVersion) {
  CUresult ret;

  load_necessary_data();
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuDriverGetVersion, driverVersion);
  if (unlikely(ret)) {
    goto DONE;
  }
  init_devices_mapping();
//  pthread_once(&g_init_set, initialization);
DONE:
  return ret;
}

CUresult cuInit(unsigned int flag) {
  CUresult ret;

  load_necessary_data();
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuInit, flag);
  if (unlikely(ret)) {
    goto DONE;
  }
  init_devices_mapping();
  pthread_once(&g_init_set, initialization);
DONE:
  return ret;
}

CUresult cuGetProcAddress(const char *symbol, void **pfn, int cudaVersion,
                          cuuint64_t flags) {
  CUresult ret;
  load_necessary_data();
  LOGGER(DETAIL, "cuGetProcAddress symbol: %s, version: %d", symbol, cudaVersion);
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGetProcAddress, symbol, pfn,
                         cudaVersion, flags);
  if (likely(ret == CUDA_SUCCESS && pfn != NULL && *pfn != NULL)) {
    init_devices_mapping();
    pthread_once(&g_init_set, initialization);

    /* Primary routing. *pfn is the entry point real libcuda chose from
     * `cudaVersion`/`flags`; naming it identifies that function exactly, so
     * the substituted hook carries its ABI by construction -- more accurate
     * than a name comparison, which can't see which version was picked. This
     * also covers the self-lookup case below. */
    const char *resolved = NULL;
    void *hook_fn = lookup_cuda_hook_ptr(*pfn, symbol, &resolved);
    if (hook_fn) {
      LOGGER(VERBOSE, "cuGetProcAddress: %s (v=%d) -> %s hook", symbol, cudaVersion, resolved);
      *pfn = hook_fn;
      goto DONE;
    }

    /* Self-lookup safety net, reached only when routing found no hook for
     * cuGetProcAddress itself. This one symbol can't be allowed to fall
     * through: handing back the driver's own resolver would make every
     * later lookup through it bypass cuda_hooks_entry[] entirely, going
     * quiet. Substituting our 4-arg wrapper keeps the chain alive. (5-arg
     * case is handled in cuGetProcAddress_v2 below.) */
    if (strcmp(symbol, "cuGetProcAddress") == 0) {
      LOGGER(VERBOSE, "cuGetProcAddress: substitute self-lookup with our "
                      "4-arg wrapper to preserve hook coverage");
      *pfn = (void *)cuGetProcAddress;
      goto DONE;
    }

    if (resolved) {
      /* Identified, and we hook no version of it. Keep the driver's pointer:
       * falling through would let a base-named hook be substituted for a
       * variant whose ABI it does not have. */
      note_unhooked_symbol(resolved);
      goto DONE;
    }

    /* Name-based fallback: the driver didn't hand back a pointer we
     * recognised, because it picked a different version, a flag selected a
     * variant, or the pointer just isn't in our table. The name alone can't
     * tell us the ABI here, so the more cautious rules below decide.
     *
     * ABI-conflict defense (must run before the lib_control/hooks_entry
     * substitution below). Real libcuda has already written an ABI-correct
     * pointer to *pfn based on cudaVersion (e.g. cuCtxCreate_v4 vs _v2).
     * Overwriting it with whatever we export under the unversioned base name
     * would bind a CUDA 13 caller to our 3-arg v2 wrapper (or vice versa),
     * misaligning the parameter frame on the next call. Keep the real pointer
     * if exact routing could not identify its ABI. */
    if (is_abi_conflict_base(symbol)) {
      LOGGER(VERBOSE, "cuGetProcAddress: keep libcuda pointer for ABI-conflict "
                      "family %s (cudaVersion=%d)", symbol, cudaVersion);
      goto DONE;
    }

    /* Version-aware substitution: cuGraphExecUpdate has two ABIs (4-arg v1
     * pre-12.0, 3-arg _v2 from 12.0+). We must substitute the hook matching
     * cudaVersion so the frame the caller pushes lines up with what our hook
     * pops -- the wrong ABI would corrupt the stack on the next call. Unlike
     * is_abi_conflict_base() we still want interception here, just routed to
     * the right hook. */
    if (strcmp(symbol, "cuGraphExecUpdate") == 0) {
      *pfn = (cudaVersion >= 12000)
               ? (void *)cuGraphExecUpdate_v2
               : (void *)cuGraphExecUpdate;
      LOGGER(VERBOSE, "cuGetProcAddress: cuGraphExecUpdate -> %s hook "
                      "(cudaVersion=%d)",
                      (cudaVersion >= 12000) ? "v2(3-arg)" : "v1(4-arg)",
                      cudaVersion);
      goto DONE;
    }

    if (lib_control) {
      hook_fn = real_dlsym(lib_control, symbol);
      if (likely(hook_fn)) {
        LOGGER(DETAIL, "cuGetProcAddress matched symbol: %s", symbol);
        *pfn = hook_fn;
        goto DONE;
      }
    } else {
      for (int i = 0; i < cuda_hook_nums; i++) {
        if (!strcmp(symbol, cuda_hooks_entry[i].name)) {
          LOGGER(VERBOSE, "cuGetProcAddress matched symbol: %s", symbol);
          *pfn = cuda_hooks_entry[i].fn_ptr;
          goto DONE;
        }
      }
    }

    /* Known symbol, no hook of ours: leave the driver pointer in place
     * and leave a trail, since this is how a version we do not intercept
     * shows up once a driver starts handing it out. */
    note_unhooked_symbol(symbol);
  }
DONE:
  return ret;
}

CUresult cuGetProcAddress_v2(const char *symbol, void **pfn, int cudaVersion,
                             cuuint64_t flags, void *symbolStatus) {
  CUresult ret;
  load_necessary_data();
  LOGGER(DETAIL, "cuGetProcAddress_v2 symbol: %s, version: %d", symbol, cudaVersion);
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGetProcAddress_v2, symbol, pfn,
                         cudaVersion, flags, symbolStatus);
  /* A successful lookup can report an unavailable ABI via a NULL pointer.
   * That pointer remains authoritative even when symbolStatus was omitted. */
  if (likely(ret == CUDA_SUCCESS && pfn != NULL && *pfn != NULL)) {
    init_devices_mapping();
    pthread_once(&g_init_set, initialization);

    /* Same driver-pointer routing as in cuGetProcAddress above, and for the
     * same reason it comes first: the driver's choice is more precise than any
     * name comparison we could make here. */
    const char *resolved = NULL;
    void *hook_fn = lookup_cuda_hook_ptr(*pfn, symbol, &resolved);
    if (hook_fn) {
      LOGGER(VERBOSE, "cuGetProcAddress_v2: %s (v=%d) -> %s hook", symbol, cudaVersion, resolved);
      *pfn = hook_fn;
      goto DONE;
    }

    /*
     * Self-lookup safety net - see cuGetProcAddress (4-arg hook) above for the
     * full rationale. Here the caller is in the 5-arg v2 hook, so their
     * PFN_cuGetProcAddress type has the v2 5-arg ABI (or they explicitly
     * declared 5-arg). Substitute our own v2 entry point so the caller's
     * subsequent indirect lookups re-enter our hook.
     */
    if (strcmp(symbol, "cuGetProcAddress") == 0 && cudaVersion >= 12000) {
      LOGGER(VERBOSE, "cuGetProcAddress_v2: substitute cuGetProcAddress "
                      "self-lookup with our 5-arg _v2 wrapper");
      *pfn = (void *)cuGetProcAddress_v2;
      goto DONE;
    }

    if (resolved) {
      note_unhooked_symbol(resolved);
      goto DONE;
    }

    /* Same ABI-conflict defense as in cuGetProcAddress above - must run
     * BEFORE the lib_control / hooks_entry substitution. See the comment
     * there for the full rationale. */
    if (is_abi_conflict_base(symbol)) {
      LOGGER(VERBOSE, "cuGetProcAddress_v2: keep libcuda pointer for "
                      "ABI-conflict family %s (cudaVersion=%d)", symbol, cudaVersion);
      goto DONE;
    }

    /* Same version-aware substitution as in cuGetProcAddress above -- see
     * the comment there for the full rationale. cuGraphExecUpdate's v1/v2
     * ABIs differ in arity (4 vs 3), so the substituted hook must match
     * the variant the real cuGetProcAddress_v2 selected by cudaVersion. */
    if (strcmp(symbol, "cuGraphExecUpdate") == 0) {
      *pfn = (cudaVersion >= 12000)
               ? (void *)cuGraphExecUpdate_v2
               : (void *)cuGraphExecUpdate;
      LOGGER(VERBOSE, "cuGetProcAddress_v2: cuGraphExecUpdate -> %s hook "
                      "(cudaVersion=%d)",
                      (cudaVersion >= 12000) ? "v2(3-arg)" : "v1(4-arg)",
                      cudaVersion);
      goto DONE;
    }

    if (lib_control) {
      hook_fn = real_dlsym(lib_control, symbol);
      if (likely(hook_fn)) {
        LOGGER(DETAIL, "cuGetProcAddress_v2 matched symbol: %s", symbol);
        *pfn = hook_fn;
        goto DONE;
      }
    } else {
      for (int i = 0; i < cuda_hook_nums; i++) {
        if (!strcmp(symbol, cuda_hooks_entry[i].name)) {
          LOGGER(VERBOSE, "cuGetProcAddress_v2 matched symbol: %s", symbol);
          *pfn = cuda_hooks_entry[i].fn_ptr;
          goto DONE;
        }
      }
    }

    /* Known symbol, no hook of ours: leave the driver pointer in place
     * and leave a trail, since this is how a version we do not intercept
     * shows up once a driver starts handing it out. */
    note_unhooked_symbol(symbol);
  }
DONE:
  return ret;
}

CUresult cuMemAllocManaged(CUdeviceptr *dptr, size_t bytesize, unsigned int flags) {
  CUresult ret;
  CUdevice device;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  int host_index = -1;
  memory_path_t path;
  /* NULL-arg fast path; same rationale as _cuMemAlloc above. */
  if (unlikely(dptr == NULL)) {
    goto CALL;
  }
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  path = prepare_memory_allocation(device, bytesize, 1, &host_index, &lock);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
  if (path == MEMORY_PATH_UVA) {
    flags = CU_MEM_ATTACH_GLOBAL;
  }
CALL:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemAllocManaged, dptr, bytesize, flags);
  if (likely(ret == CUDA_SUCCESS)) {
    if (flags == CU_MEM_ATTACH_GLOBAL) {
      malloc_gpu_virt_memory(*dptr, bytesize, MEMORY_TYPE_UVA_SYNC, host_index);
    }
  } else if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  }
DONE:
  unlock_gpu_device(&lock);
  return ret;
}

/* ---- Oversold managed memory: residency hint ---- *
 * Applied ONLY to allocations this library redirected to managed memory
 * because they didn't fit in physical memory -- an app that called
 * cuMemAllocManaged itself is expressing its own placement intent, which
 * isn't ours to second-guess. Off by default: the hint is free to issue and
 * can't fail the allocation, but it's a policy change whose sign depends on
 * the workload (helps a GPU-read-heavy buffer, can add migrations for one
 * the CPU also touches). Applied uniformly rather than above some
 * oversubscription ratio, since a ratio test would make the same buffer's
 * policy depend on unrelated allocation timing. */
/* -1 not yet read, 0 off, 1 on. Resolved lazily by whichever thread arrives
 * first. Deliberately not a pthread_once: this initialiser is just a getenv
 * into an int, so every thread derives the same value and racing is
 * idempotent -- no fork-reset obligation like g_init_set has. */
static int g_uva_advise_mode = -1;
static int g_uva_advise_logged = 0;

static int uva_advise_mode(void) {
  int mode = __atomic_load_n(&g_uva_advise_mode, __ATOMIC_RELAXED);
  if (unlikely(mode < 0)) {
    mode = 0;
    (void)get_uva_advise(&mode);
    __atomic_store_n(&g_uva_advise_mode, mode, __ATOMIC_RELAXED);
    /* Stated once so a run can be attributed to an arm of the A/B rather than
     * inferred from throughput. Exchange, not a plain flag: several threads can
     * be resolving this at the same moment. */
    if (mode && !__atomic_exchange_n(&g_uva_advise_logged, 1, __ATOMIC_RELAXED)) {
      LOGGER(INFO, "oversold managed allocations: advise mode %d (%s)", mode,
             mode >= 2 ? "prefer device, and read remotely rather than migrate back"
                       : "prefer device");
    }
  }
  return mode;
}

/* Per-device CU_DEVICE_ATTRIBUTE_CONCURRENT_MANAGED_ACCESS: 0 unknown, 1 yes,
 * -1 no. Relaxed atomics because several allocating threads may resolve it at
 * once; they all write the same value, but a plain int written from multiple
 * threads is a race whether or not the value agrees. */
static int g_managed_access[MAX_DEVICE_COUNT] = {0};
static int g_managed_access_warned[MAX_DEVICE_COUNT] = {0};

static int uva_device_has_concurrent_managed_access(CUdevice device, int host_index) {
  int cached = __atomic_load_n(&g_managed_access[host_index], __ATOMIC_RELAXED);
  if (cached != 0) {
    return cached > 0;
  }
  int supported = 0;
  /* CUDA_INTERNAL_CALL does not null-check the entry, so a missing symbol would
   * be a call through NULL. cuDeviceGetAttribute is a core symbol and the other
   * call site does not guard it either, but the guard costs nothing and removes
   * the class rather than trusting the symbol to always be present. */
  if (unlikely(!CUDA_FIND_ENTRY(cuda_library_entry, cuDeviceGetAttribute))) {
    return 0;
  }
  CUresult r = CUDA_INTERNAL_CALL(cuda_library_entry, cuDeviceGetAttribute, &supported,
                                  CU_DEVICE_ATTRIBUTE_CONCURRENT_MANAGED_ACCESS, device);
  if (r != CUDA_SUCCESS) {
    /* Unknown, not "no": leave the cache empty so a later call can resolve it,
     * and do not warn on what may be a transient failure. */
    return 0;
  }
  __atomic_store_n(&g_managed_access[host_index], supported ? 1 : -1, __ATOMIC_RELAXED);
  if (!supported && !__atomic_exchange_n(&g_managed_access_warned[host_index], 1, __ATOMIC_RELAXED)) {
    /* Worth saying out loud, independently of the hint. Without concurrent
     * managed access there is no demand paging: managed memory is migrated
     * wholesale at launch and an allocation larger than the card simply fails.
     * Oversubscription cannot work on such a device, and until now we neither
     * checked nor said so. */
    LOGGER(WARNING, "host device %d does not support concurrent managed access; "
                    "memory oversubscription cannot demand-page on this device",
                    host_index);
  }
  return supported != 0;
}

/* cuMemAdvise and cuMemAdvise_v2 are an ABI-conflict pair -- the last argument
 * is a CUdevice in one and a CUmemLocation struct in the other -- so they must
 * never fall through to each other (see cuda_originals.c). v2 is preferred
 * where the driver exports it; v1 is deprecated from CUDA 12.2. cuda_sym_t is
 * unprototyped, so nothing checks the arity below. */
static void uva_advise_one(CUdeviceptr ptr, size_t bytes, CUdevice device,
                           int host_index, CUmem_advise advice) {
  CUresult r;
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemAdvise_v2))) {
    CUmemLocation loc;
    memset(&loc, 0, sizeof(loc));
    loc.type = CU_MEM_LOCATION_TYPE_DEVICE;
    loc.id   = (int)device;
    r = CUDA_INTERNAL_CALL(cuda_library_entry, cuMemAdvise_v2, ptr, bytes, advice, loc);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemAdvise))) {
    r = CUDA_INTERNAL_CALL(cuda_library_entry, cuMemAdvise, ptr, bytes, advice, device);
  } else {
    return;
  }
  /* A refused hint changes nothing about an allocation that has already
   * succeeded -- log it and carry on rather than failing the caller. */
  if (unlikely(r != CUDA_SUCCESS)) {
    LOGGER(VERBOSE, "cuMemAdvise(%d) on host device %d returned %d: %s",
           (int)advice, host_index, r, CUDA_ERROR(cuda_library_entry, r));
  }
}

static void uva_apply_residency_hint(CUdeviceptr ptr, size_t bytes,
                                     CUdevice device, int host_index) {
  if (bytes == 0 || host_index < 0 || host_index >= MAX_DEVICE_COUNT) {
    return;
  }
  /* Resolved even when the hint is disabled: the warning above is about
   * oversubscription being impossible, not about this hint. */
  int can_page = uva_device_has_concurrent_managed_access(device, host_index);

  int mode = uva_advise_mode();
  if (mode == 0 || !can_page) {
    return;
  }

  uva_advise_one(ptr, bytes, device, host_index, CU_MEM_ADVISE_SET_PREFERRED_LOCATION);
  if (mode >= 2) {
    /* Establishes a device mapping so an evicted page is read over the
     * interconnect instead of faulting back in and evicting something else.
     * SET_ACCESSED_BY names the processor that gets the mapping -- passing the
     * device means the GPU, and says nothing about the CPU. The CPU variant
     * would be pointless here anyway: the caller asked for device memory, so in
     * its own model this pointer is not host-dereferenceable and it never
     * touches it from the host. */
    uva_advise_one(ptr, bytes, device, host_index, CU_MEM_ADVISE_SET_ACCESSED_BY);
  }
}

CUresult _cuMemAlloc(CUdeviceptr *dptr, size_t bytesize) {
  size_t hint_bytes = 0;   /* non-zero => advise after unlocking */
  CUresult ret;
  CUdevice device;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  int host_index = -1;
  size_t request_size = bytesize;
  memory_path_t path;
  /* NULL-arg fast path. Already structurally safe either way (the *dptr
   * deref via malloc_gpu_virt_memory is gated on ret==SUCCESS, which the
   * driver won't return for a NULL dptr), but forwarding immediately skips
   * the budget check and lock acquisition for what's always a probe,
   * fallback, or invalid call. */
  if (unlikely(dptr == NULL)) {
    goto ALLOCATED_TO_GPU;
  }
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  path = prepare_memory_allocation(device, request_size, 1, &host_index, &lock);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
  if (path == MEMORY_PATH_UVA) {
    goto ALLOCATED_TO_UVA;
  }
ALLOCATED_TO_GPU:
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemAlloc_v2))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemAlloc_v2, dptr, bytesize);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemAlloc))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemAlloc, dptr, bytesize);
  } else {
    ret = CUDA_ERROR_NOT_FOUND;
  }
  if (unlikely(ret == CUDA_ERROR_OUT_OF_MEMORY)) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
    if (host_index >= 0 && get_device_flag(host_index, memory_oversold)) {
      metrics_record_uva_fallback(host_index);
      LOGGER(VERBOSE, "cuMemAlloc OOM, try using unified memory allocation (oversold), size: %zu, ret: %d, str: %s",
                       request_size, ret, CUDA_ERROR(cuda_library_entry, ret));
    } else {
      goto DONE;
    }
  } else {
    goto DONE;
  }
ALLOCATED_TO_UVA:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemAllocManaged, dptr, bytesize, CU_MEM_ATTACH_GLOBAL);
  LOGGER(VERBOSE, "cuMemAllocManaged to allocate unified memory (oversold), size: %zu, ret: %d, str: %s",
                   request_size, ret, CUDA_ERROR(cuda_library_entry, ret));
  if (likely(ret == CUDA_SUCCESS)) {
    malloc_gpu_virt_memory(*dptr, bytesize, MEMORY_TYPE_UVA_SYNC, host_index);
    /* Deferred past the unlock below: cuMemAdvise is a driver call, and
     * holding the cross-process per-device lock across it would make every
     * other allocator in the container wait on it for no reason. */
    hint_bytes = bytesize;
  } else if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  }
DONE:
  unlock_gpu_device(&lock);
  if (hint_bytes) {
    uva_apply_residency_hint(*dptr, hint_bytes, device, host_index);
  }
  return ret;
}

CUresult cuMemAlloc_v2(CUdeviceptr *dptr, size_t bytesize) {
  return _cuMemAlloc(dptr, bytesize);
}

CUresult cuMemAlloc(CUdeviceptr *dptr, size_t bytesize) {
  return _cuMemAlloc(dptr, bytesize);
}

static CUresult real_mem_free(CUdeviceptr dptr) {
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemFree_v2))) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuMemFree_v2, dptr);
  }
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemFree))) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuMemFree, dptr);
  }
  return CUDA_ERROR_NOT_FOUND;
}

CUresult _cuMemAllocPitch(CUdeviceptr *dptr, size_t *pPitch, size_t WidthInBytes,
                          size_t Height, unsigned int ElementSizeBytes) {
  size_t hint_bytes = 0;   /* non-zero => advise after unlocking */
  CUresult ret;
  CUdevice device;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  int host_index = -1;
  size_t headroom = SIZE_MAX;
  size_t guess_pitch = 0, request_size = 0;
  memory_path_t path;
  /* NULL-arg fast path. The UVA fallback below dereferences *pPitch
   * unconditionally; *dptr deref is guarded by ret==SUCCESS but cheap
   * to short-circuit anyway. Forward to driver for INVALID_VALUE. */
  if (unlikely(dptr == NULL || pPitch == NULL || WidthInBytes == 0 || Height == 0 ||
               (ElementSizeBytes != 4 && ElementSizeBytes != 8 && ElementSizeBytes != 16) ||
               __builtin_mul_overflow((WidthInBytes - 1) / ElementSizeBytes + 1,
                                      ElementSizeBytes, &guess_pitch) ||
               __builtin_mul_overflow(guess_pitch, Height, &request_size))) {
    goto ALLOCATED_TO_GPU;
  }
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  path = prepare_allocation(device, request_size, 1, 0, NULL, 0, &host_index, &lock, &headroom, 0);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
  if (path == MEMORY_PATH_UVA) {
    goto ALLOCATED_TO_UVA;
  }
ALLOCATED_TO_GPU:
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemAllocPitch_v2))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemAllocPitch_v2, dptr, pPitch, WidthInBytes, Height, ElementSizeBytes);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemAllocPitch))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemAllocPitch, dptr, pPitch, WidthInBytes, Height, ElementSizeBytes);
  } else {
    ret = CUDA_ERROR_NOT_FOUND;
  }
  if (ret == CUDA_SUCCESS && headroom != SIZE_MAX && *pPitch > headroom / Height) {
    /* The driver's free can wait on device work. Drop the device lock before
     * rolling back, keeping cancellation deferred until the rollback ends. */
    int cancel_state;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
    if (lock.defer_cancel) {
      cancel_state = lock.cancel_state;
      lock.cancel_state = PTHREAD_CANCEL_DISABLE;
    }
    unlock_gpu_device(&lock);
    CUresult undone = real_mem_free(*dptr);
    if (undone == CUDA_SUCCESS) {
      *dptr = 0;
      *pPitch = 0;
      metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
      ret = CUDA_ERROR_OUT_OF_MEMORY;
    } else {
      LOGGER(WARNING, "could not free an over-limit pitched allocation, return: %d", undone);
    }
    pthread_setcancelstate(cancel_state, NULL);
    goto DONE;
  }
  if (unlikely(ret == CUDA_ERROR_OUT_OF_MEMORY)) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
    if (host_index >= 0 && get_device_flag(host_index, memory_oversold)) {
      metrics_record_uva_fallback(host_index);
      LOGGER(VERBOSE, "cuMemAllocPitch OOM, try using unified memory allocation (oversold), size: %zu, ret: %d, str: %s",
                       request_size, ret, CUDA_ERROR(cuda_library_entry, ret));
    } else {
      goto DONE;
    }
  } else {
    goto DONE;
  }
ALLOCATED_TO_UVA:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemAllocManaged, dptr, request_size, CU_MEM_ATTACH_GLOBAL);
  LOGGER(VERBOSE, "cuMemAllocManaged to allocate unified memory (oversold), size: %zu, ret: %d, str: %s",
                  request_size, ret, CUDA_ERROR(cuda_library_entry, ret));
  if (likely(ret == CUDA_SUCCESS)) {
    *pPitch = guess_pitch;
    malloc_gpu_virt_memory(*dptr, request_size, MEMORY_TYPE_UVA_SYNC, host_index);
    /* Deferred past the unlock below: cuMemAdvise is a driver call, and
     * holding the cross-process per-device lock across it would make every
     * other allocator in the container wait on it for no reason. */
    hint_bytes = request_size;
  } else if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  }
DONE:
  unlock_gpu_device(&lock);
  if (hint_bytes) {
    uva_apply_residency_hint(*dptr, hint_bytes, device, host_index);
  }
  return ret;
}


CUresult cuMemAllocPitch_v2(CUdeviceptr *dptr, size_t *pPitch, size_t WidthInBytes,
                            size_t Height, unsigned int ElementSizeBytes) {
  return _cuMemAllocPitch(dptr, pPitch, WidthInBytes, Height, ElementSizeBytes);
}

CUresult cuMemAllocPitch(CUdeviceptr *dptr, size_t *pPitch, size_t WidthInBytes,
                         size_t Height, unsigned int ElementSizeBytes) {
  return _cuMemAllocPitch(dptr, pPitch, WidthInBytes, Height, ElementSizeBytes);
}

CUresult cuMemAllocAsync(CUdeviceptr *dptr, size_t bytesize, CUstream hStream) {
  size_t hint_bytes = 0;   /* non-zero => advise after unlocking */
  CUresult ret;
  CUdevice device;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  int host_index = -1;
  size_t request_size = bytesize;
  memory_path_t path;
  /* NULL-arg fast path; same rationale as _cuMemAlloc above. */
  if (unlikely(dptr == NULL)) {
    goto ALLOCATED_TO_GPU;
  }
  ret = async_alloc_device(hStream, __CUDA_API_IS_PTSZ, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  path = prepare_async_allocation(device, request_size, 1, hStream, __CUDA_API_IS_PTSZ, &host_index, &lock);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
  // TODO Do not disrupt graph capture due to UVA path destruction
  if (path == MEMORY_PATH_UVA && !stream_is_capturing(hStream, __CUDA_API_IS_PTSZ)) {
    goto ALLOCATED_TO_UVA;
  }
ALLOCATED_TO_GPU:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, __CUDA_API_PTSZ(cuMemAllocAsync), dptr, bytesize, hStream);
  if (unlikely(ret == CUDA_ERROR_OUT_OF_MEMORY)) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
    // TODO Do not disrupt graph capture due to UVA path destruction
    if (host_index >= 0 && get_device_flag(host_index, memory_oversold) && !stream_is_capturing(hStream, __CUDA_API_IS_PTSZ)) {
      metrics_record_uva_fallback(host_index);
      LOGGER(VERBOSE, "cuMemAllocAsync OOM, try using unified memory allocation (oversold), size: %zu, ret: %d, str: %s",
                    request_size, ret, CUDA_ERROR(cuda_library_entry, ret));
    } else {
      goto DONE;
    }
  } else if (ret == CUDA_SUCCESS && lock.fd >= 0) {
    /* Outside a capture nothing is charged: the driver has the memory by the time the
     * call returns, however busy the stream, and NVML reports it (docs 6.16). */
    if (stream_is_capturing(hStream, __CUDA_API_IS_PTSZ)) {
      /* Charge the capture so that several allocations inside one capture
       * accumulate against the limit. Chargeable only while the owning graph is
       * known, because that is what lets cuStreamEndCapture retire it. */
      CUgraph graph = stream_capture_graph(hStream, __CUDA_API_IS_PTSZ);
      if (graph != NULL) {
        malloc_gpu_virt_memory_captured(*dptr, bytesize, graph, host_index);
      }
    }
    goto DONE;
  } else {
    goto DONE;
  }
ALLOCATED_TO_UVA:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemAllocManaged, dptr, bytesize, CU_MEM_ATTACH_GLOBAL);
  LOGGER(VERBOSE, "cuMemAllocManaged to allocate unified memory (oversold), size: %zu, ret: %d, str: %s",
                  request_size, ret, CUDA_ERROR(cuda_library_entry, ret));
  if (likely(ret == CUDA_SUCCESS)) {
    malloc_gpu_virt_memory(*dptr, bytesize, MEMORY_TYPE_UVA_ASYNC, host_index);
    /* Deferred past the unlock below: cuMemAdvise is a driver call, and
     * holding the cross-process per-device lock across it would make every
     * other allocator in the container wait on it for no reason. */
    hint_bytes = bytesize;
  } else if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  }
DONE:
  unlock_gpu_device(&lock);
  if (hint_bytes) {
    uva_apply_residency_hint(*dptr, hint_bytes, device, host_index);
  }
  return ret;
}

CUresult cuMemAllocAsync_ptsz(CUdeviceptr *dptr, size_t bytesize, CUstream hStream) {
  size_t hint_bytes = 0;   /* non-zero => advise after unlocking */
  CUresult ret;
  CUdevice device;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  int host_index = -1;
  size_t request_size = bytesize;
  memory_path_t path;
  /* NULL-arg fast path; same rationale as _cuMemAlloc above. */
  if (unlikely(dptr == NULL)) {
    goto ALLOCATED_TO_GPU;
  }
  ret = async_alloc_device(hStream, 1, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  path = prepare_async_allocation(device, request_size, 1, hStream, 1, &host_index, &lock);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
  if (path == MEMORY_PATH_UVA && !stream_is_capturing(hStream, 1)) {
    goto ALLOCATED_TO_UVA;
  }
ALLOCATED_TO_GPU:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemAllocAsync_ptsz, dptr, bytesize, hStream);
  if (unlikely(ret == CUDA_ERROR_OUT_OF_MEMORY)) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
    // TODO Do not disrupt graph capture due to UVA path destruction
    if (host_index >= 0 && get_device_flag(host_index, memory_oversold) && !stream_is_capturing(hStream, 1)) {
      metrics_record_uva_fallback(host_index);
      LOGGER(VERBOSE, "cuMemAllocAsync_ptsz OOM, try using unified memory allocation (oversold), size: %zu, ret: %d, str: %s",
                    request_size, ret, CUDA_ERROR(cuda_library_entry, ret));
    } else {
      goto DONE;
    }
  } else if (ret == CUDA_SUCCESS && lock.fd >= 0) {
    /* Outside a capture nothing is charged: the driver has the memory by the time the
     * call returns, however busy the stream, and NVML reports it (docs 6.16). */
    if (stream_is_capturing(hStream, 1)) {
      /* Charge the capture so that several allocations inside one capture
       * accumulate against the limit. Chargeable only while the owning graph is
       * known, because that is what lets cuStreamEndCapture retire it. */
      CUgraph graph = stream_capture_graph(hStream, 1);
      if (graph != NULL) {
        malloc_gpu_virt_memory_captured(*dptr, bytesize, graph, host_index);
      }
    }
    goto DONE;
  } else {
    goto DONE;
  }
ALLOCATED_TO_UVA:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemAllocManaged, dptr, bytesize, CU_MEM_ATTACH_GLOBAL);
  LOGGER(VERBOSE, "cuMemAllocManaged to allocate unified memory (oversold), size: %zu, ret: %d, str: %s",
                  request_size, ret, CUDA_ERROR(cuda_library_entry, ret));
  if (likely(ret == CUDA_SUCCESS)) {
    malloc_gpu_virt_memory(*dptr, request_size, MEMORY_TYPE_UVA_ASYNC, host_index);
    /* Deferred past the unlock below: cuMemAdvise is a driver call, and
     * holding the cross-process per-device lock across it would make every
     * other allocator in the container wait on it for no reason. */
    hint_bytes = request_size;
  } else if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  }
DONE:
  unlock_gpu_device(&lock);
  if (hint_bytes) {
    uva_apply_residency_hint(*dptr, hint_bytes, device, host_index);
  }
  return ret;
}


/* Reconcile the driver backing for dense arrays after the layout precheck. */
static CUresult array_create_finish(CUresult ret, CUarray *handle, CUdevice device,
                                   int host_index, gpu_device_lock_t *lock) {
  if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  } else if (ret == CUDA_SUCCESS && handle != NULL && lock->fd >= 0 &&
             prepare_memory_allocation(device, 0, 0, &host_index, lock) == MEMORY_PATH_OOM) {
    /* Keep cancellation deferred until the new array is destroyed or returned. */
    int cancel_state = lock->cancel_state;
    lock->cancel_state = PTHREAD_CANCEL_DISABLE;
    unlock_gpu_device(lock);
    CUresult undo = CUDA_INTERNAL_CHECK(cuda_library_entry, cuArrayDestroy, *handle);
    if (undo == CUDA_SUCCESS) {
      *handle = NULL;
      metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
      ret = CUDA_ERROR_OUT_OF_MEMORY;
    } else {
      LOGGER(WARNING, "could not destroy an over-limit CUDA array, return: %d", undo);
    }
    pthread_setcancelstate(cancel_state, NULL);
  }
  return ret;
}

CUresult _cuArrayCreate(CUarray *pHandle, const CUDA_ARRAY_DESCRIPTOR *pAllocateArray) {
  CUresult ret;
  CUdevice device = -1;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  memory_path_t path;
  /* Declared before the NULL-arg `goto CALL` below: that jump skips any
   * initializer between it and the label, and the driver-OOM metric at CALL
   * reads host_index. */
  int host_index = -1;
  size_t request_size = 0;
  /* NULL-arg fast path: forward to the driver so the caller sees the
   * canonical CUDA_ERROR_INVALID_VALUE. NVIDIA OptiX/Aftermath fallback init
   * paths probe with NULL during early init; without this guard,
   * libvgpu-control.so crashed Isaac Sim Kit at startup back when the sizing
   * helper dereferenced the descriptor unchecked. vgpu_array_size() now
   * handles NULL itself, but the fast path stays: it is also what keeps the
   * canonical driver error for a probe, rather than one of ours. */
  if (unlikely(pAllocateArray == NULL)) {
    goto CALL;
  }
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  /* An unsizable descriptor (malformed, or a product that would overflow)
   * forwards unchecked rather than being rejected here: the driver owns the
   * verdict on a bad descriptor, and nothing it refuses can consume memory.
   * See include/array_size.h for why one slipped request cannot accumulate. */
  if (unlikely(!vgpu_array_size(pAllocateArray, &request_size))) {
    note_unsized_array("cuArrayCreate", (int)pAllocateArray->Format, 0);
    goto CALL;
  }
  if (unlikely(!vgpu_array_format_is_known((int)pAllocateArray->Format))) {
    note_unsized_array("cuArrayCreate", (int)pAllocateArray->Format, 1);
  }
  path = prepare_memory_allocation(device, request_size, 0, &host_index, &lock);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
CALL:
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuArrayCreate_v2))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuArrayCreate_v2, pHandle, pAllocateArray);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuArrayCreate))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuArrayCreate, pHandle, pAllocateArray);
  } else {
    ret = CUDA_ERROR_NOT_FOUND;
  }
  ret = array_create_finish(ret, pHandle, device, host_index, &lock);
DONE:
  unlock_gpu_device(&lock);
  return ret;
}

CUresult cuArrayCreate_v2(CUarray *pHandle, const CUDA_ARRAY_DESCRIPTOR *pAllocateArray) {
  return _cuArrayCreate(pHandle, pAllocateArray);
}

CUresult cuArrayCreate(CUarray *pHandle, const CUDA_ARRAY_DESCRIPTOR *pAllocateArray) {
  return _cuArrayCreate(pHandle, pAllocateArray);
}

CUresult _cuArray3DCreate(CUarray *pHandle, const CUDA_ARRAY3D_DESCRIPTOR *pAllocateArray) {
  CUresult ret;
  CUdevice device = -1;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  memory_path_t path;
  /* Declared before `goto CALL`; see _cuArrayCreate. */
  int host_index = -1;
  size_t request_size = 0;
  /* NULL-arg fast path; same rationale as _cuArrayCreate above. */
  if (unlikely(pAllocateArray == NULL)) {
    goto CALL;
  }
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  /* Unsizable forwards unchecked; see _cuArrayCreate. */
  if (unlikely(!vgpu_array3d_size(pAllocateArray, &request_size))) {
    note_unsized_array("cuArray3DCreate", (int)pAllocateArray->Format, 0);
    goto CALL;
  }
  if (unlikely(!vgpu_array_format_is_known((int)pAllocateArray->Format))) {
    note_unsized_array("cuArray3DCreate", (int)pAllocateArray->Format, 1);
  }
  path = prepare_memory_allocation(device, request_size, 0, &host_index, &lock);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
CALL:
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuArray3DCreate_v2))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuArray3DCreate_v2, pHandle, pAllocateArray);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuArray3DCreate))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuArray3DCreate, pHandle, pAllocateArray);
  } else {
    ret = CUDA_ERROR_NOT_FOUND;
  }
  if (pAllocateArray != NULL &&
      !(pAllocateArray->Flags & (CUDA_ARRAY3D_SPARSE | CUDA_ARRAY3D_DEFERRED_MAPPING))) {
    ret = array_create_finish(ret, pHandle, device, host_index, &lock);
  } else if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  }
DONE:
  unlock_gpu_device(&lock);
  return ret;
}

CUresult cuArray3DCreate_v2(CUarray *pHandle, const CUDA_ARRAY3D_DESCRIPTOR *pAllocateArray) {
  return _cuArray3DCreate(pHandle, pAllocateArray);
}

CUresult cuArray3DCreate(CUarray *pHandle, const CUDA_ARRAY3D_DESCRIPTOR *pAllocateArray) {
  return _cuArray3DCreate(pHandle, pAllocateArray);
}

CUresult cuMipmappedArrayCreate(CUmipmappedArray *pHandle,
                                const CUDA_ARRAY3D_DESCRIPTOR *pMipmappedArrayDesc,
                                unsigned int numMipmapLevels) {
  CUresult ret;
  CUdevice device = -1;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  memory_path_t path;
  /* Declared before `goto CALL`; see _cuArrayCreate. */
  int host_index = -1;
  size_t request_size = 0;
  /* NULL-arg fast path; same rationale as _cuArrayCreate above. */
  if (unlikely(pMipmappedArrayDesc == NULL)) {
    goto CALL;
  }
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  /* Base level only, and unsizable forwards unchecked; see _cuArrayCreate and
   * the vgpu_array3d_size() comment on the mip tail. */
  if (unlikely(!vgpu_array3d_size(pMipmappedArrayDesc, &request_size))) {
    note_unsized_array("cuMipmappedArrayCreate", (int)pMipmappedArrayDesc->Format, 0);
    goto CALL;
  }
  if (unlikely(!vgpu_array_format_is_known((int)pMipmappedArrayDesc->Format))) {
    note_unsized_array("cuMipmappedArrayCreate", (int)pMipmappedArrayDesc->Format, 1);
  }
  path = prepare_memory_allocation(device, request_size, 0, &host_index, &lock);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
CALL:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMipmappedArrayCreate, pHandle,
                         pMipmappedArrayDesc, numMipmapLevels);
  if (ret == CUDA_SUCCESS && pHandle != NULL && lock.fd >= 0 &&
      !(pMipmappedArrayDesc->Flags & (CUDA_ARRAY3D_SPARSE | CUDA_ARRAY3D_DEFERRED_MAPPING))) {
    path = prepare_allocation(device, 0, 0, 0, NULL, 0, &host_index, &lock, NULL, 1);
    if (path == MEMORY_PATH_GPU) goto DONE;
    /* The precheck only sized the base level. Compare the committed chain
     * before returning it, with the same rollback rules as a dense array. */
    int cancel_state = lock.cancel_state;
    lock.cancel_state = PTHREAD_CANCEL_DISABLE;
    unlock_gpu_device(&lock);
    CUresult undo = CUDA_INTERNAL_CHECK(cuda_library_entry, cuMipmappedArrayDestroy, *pHandle);
    if (undo == CUDA_SUCCESS) {
      *pHandle = NULL;
      if (path == MEMORY_PATH_OOM) {
        metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
        ret = CUDA_ERROR_OUT_OF_MEMORY;
      } else {
        ret = CUDA_ERROR_UNKNOWN;
      }
    } else {
      LOGGER(WARNING, "could not roll back CUDA mipmapped array admission, return: %d", undo);
    }
    pthread_setcancelstate(cancel_state, NULL);
  } else if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  }
DONE:
  unlock_gpu_device(&lock);
  return ret;
}

CUresult cuMemCreate(CUmemGenericAllocationHandle *handle, size_t size,
                    const CUmemAllocationProp *prop, unsigned long long flags) {
  CUresult ret;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  memory_path_t path;
  /* Declared before the `goto CALL`s below: a jump skips any initializer
   * between it and the label, and the driver-OOM metric at CALL reads
   * host_index. Both bypasses (NULL handle, host-typed allocation) leave it
   * at -1, which metrics_record_oom() correctly ignores as out-of-range. */
  int host_index = -1;

  /* NULL-arg fast path: same rationale as _cuMemAlloc above (forward
   * to driver so the caller sees its canonical INVALID_VALUE instead
   * of crashing inside our hook). */
  if (unlikely(handle == NULL)) {
    goto CALL;
  }

  /* Host locations belong to the pod's memory cgroup. */
  CUdevice device;
  if (prop == NULL || !memory_location_device(&prop->location, &device)) {
    goto CALL;
  }
  if (prop->location.type == CU_MEM_LOCATION_TYPE_DEVICE_LOCALITY_DOMAIN &&
      (size == 0 || flags != 0 || prop->type != CU_MEM_ALLOCATION_TYPE_PINNED ||
       !locality_domain_valid(&prop->location, device))) goto CALL;

  size_t request_size = size;
  path = prepare_memory_allocation(device, request_size, 0, &host_index, &lock);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
CALL:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemCreate, handle, size, prop, flags);
  if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  }
  /* Exportable as a POSIX fd: remembered, so that an export of it can be
   * watched and its release can turn the live exports into orphans. Device
   * memory only -- host_index is -1 on every other path to here -- and only
   * where a memory limit applies: elsewhere no orphan could get past one. */
  if (ret == CUDA_SUCCESS && host_index >= 0 && get_device_flag(host_index, memory_limit) &&
      (prop->requestedHandleTypes & CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR) != 0) {
    (void)orphan_track(ORPHAN_KIND_CUDA, (uint64_t)*handle, (uint32_t)host_index, size);
  }
DONE:
  unlock_gpu_device(&lock);
  return ret;
}

/* An export of tracked memory as a POSIX fd is watched (orphan.h); one that
 * cannot be watched is refused, its fd closed, when the fd itself is the
 * problem; when the registry is, it is let through (R-2, Q-28). */
CUresult cuMemExportToShareableHandle(void *shareableHandle, CUmemGenericAllocationHandle handle,
                                      CUmemAllocationHandleType handleType, unsigned long long flags) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemExportToShareableHandle, shareableHandle,
                                  handle, handleType, flags);
  if (ret == CUDA_SUCCESS && handleType == CU_MEM_HANDLE_TYPE_POSIX_FILE_DESCRIPTOR &&
      shareableHandle != NULL) {
    if (orphan_export_refused(ORPHAN_KIND_CUDA, (uint64_t)handle, *(int *)shareableHandle)) {
      *(int *)shareableHandle = -1;
      ret = CUDA_ERROR_OPERATING_SYSTEM;
    }
  }
  return ret;
}

/* Released: whatever was exported of it and is still open is an orphan now. */
CUresult cuMemRelease(CUmemGenericAllocationHandle handle) {
  /* Marked before the driver frees it: the other way round leaves a moment
   * in which the memory is off the process (NVML) and not yet an orphan, and
   * an allocation checked then misses it. Marked early it is counted twice
   * for a moment, which the unattributed cap bounds. A failed release keeps
   * the mark for the same reason: it costs at most that bounded excess, while
   * unmarking would reopen the window for a release that did take effect. */
  orphan_track_released(ORPHAN_KIND_CUDA, (uint64_t)handle);
  return CUDA_ENTRY_CHECK(cuda_library_entry, cuMemRelease, handle);
}

CUresult _cuDeviceTotalMem(size_t *bytes, CUdevice dev) {
  CUresult ret = CUDA_ERROR_NOT_FOUND;
  /* Ask the driver first, with the caller's own pointer: a NULL `bytes` is
   * then handled by whatever policy the driver has, and a device the driver
   * would refuse (lost, not initialised) produces the driver's error instead
   * of us reporting a configured size for a device that isn't answering. */
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuDeviceTotalMem_v2))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuDeviceTotalMem_v2, bytes, dev);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuDeviceTotalMem))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuDeviceTotalMem, bytes, dev);
  }
  if (unlikely(ret != CUDA_SUCCESS)) {
    return ret;
  }
  /* Before the index lookup, since get_host_device_index_by_cuda_device
   * resolves via UUID against g_vgpu_config->devices[] on a cold cache.
   * load_necessary_data() only -- deliberately not init_devices_mapping(),
   * whose nvmlInit failure path is LOGGER(FATAL) and would turn a memory
   * query into an exit(1). */
  load_necessary_data();
  int host_index = get_host_device_index_by_cuda_device(dev);
  if (unlikely(host_index < 0)) {
    return ret;
  }
  device_t dsnap = get_device_snapshot(host_index);
  if (dsnap.memory_limit && bytes != NULL) {
    size_t configured = dsnap.total_memory;
    if (dsnap.memory_oversold) {
      *bytes = configured;
    } else {
      CUresult sub = CUDA_ERROR_NOT_FOUND;
      size_t real_total = 0, real_free_unused = 0;
      if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemGetInfo_v2))) {
        sub = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemGetInfo_v2, &real_free_unused, &real_total);
      } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemGetInfo))) {
        sub = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemGetInfo, &real_free_unused, &real_total);
      }
      *bytes = (sub == CUDA_SUCCESS && real_total > 0 && real_total < configured) ? real_total : configured;
    }
  }
  return ret;
}

CUresult cuDeviceTotalMem_v2(size_t *bytes, CUdevice dev) {
  return _cuDeviceTotalMem(bytes, dev);
}

CUresult cuDeviceTotalMem(size_t *bytes, CUdevice dev) {
  return _cuDeviceTotalMem(bytes, dev);
}

CUresult _cuMemGetInfo(size_t *free, size_t *total) {
  CUdevice device;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  CUresult ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemGetInfo_v2))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemGetInfo_v2, free, total);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemGetInfo))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemGetInfo, free, total);
  } else {
    ret = CUDA_ERROR_NOT_FOUND;
  }
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  /* Before the index lookup, since get_host_device_index_by_cuda_device
   * resolves via UUID against g_vgpu_config->devices[] on a cold cache.
   * load_necessary_data() only -- deliberately not init_devices_mapping(),
   * whose nvmlInit failure path is LOGGER(FATAL) and would turn a memory
   * query into an exit(1). */
  load_necessary_data();
  int host_index = -1;
  size_t used = 0, vmem_used = 0;
  int view = load_limited_memory_view(device, &host_index, &lock, &used, &vmem_used);
  if (view != 0) {
    device_t dsnap = get_device_snapshot(host_index);
    size_t configured = dsnap.total_memory;
    size_t actual_total = 0, actual_free = 0;
    if (dsnap.memory_oversold) {
      actual_total = configured;
      actual_free  = (used + vmem_used) >= actual_total ? 0 : (actual_total - used - vmem_used);
    } else {
      if (total != NULL) {
        actual_total = (*total > 0 && *total < configured) ? *total : configured;
      } else if (free != NULL) {
        CUresult sub = CUDA_ERROR_NOT_FOUND;
        size_t real_total = 0, real_free_unused = 0;
        if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemGetInfo_v2))) {
          sub = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemGetInfo_v2, &real_free_unused, &real_total);
        } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemGetInfo))) {
          sub = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemGetInfo, &real_free_unused, &real_total);
        }
        actual_total = (sub == CUDA_SUCCESS && real_total > 0 && real_total < configured) ? real_total : configured;
      }
      actual_free  = (used + vmem_used) >= actual_total ? 0 : (actual_total - used - vmem_used);
    }
    if (total != NULL) *total = actual_total;
    if (free != NULL) *free = view > 0 ? actual_free : 0;
  }
DONE:
  unlock_gpu_device(&lock);
  return ret;
}

CUresult cuMemGetInfo_v2(size_t *free, size_t *total) {
  return _cuMemGetInfo(free, total);
}

CUresult cuMemGetInfo(size_t *free, size_t *total) {
  return _cuMemGetInfo(free, total);
}

typedef struct {
  CUcontext context;
  int host_index;
  int cancel_state;
  int raised;
  size_t old_limit;
} launch_stack_t;

typedef struct {
  slot_header_t h;
  size_t old_limit;
} launch_stack_debt_t;

/* Reserve the record before growing the stack. A refused raise must remain
 * visible even if capture or a driver error prevents immediate restoration.
 * The table lock never covers a CUDA call. The context-limit mutex serializes
 * consumers with the transaction that reserved the record. */
static slot_table_t g_launch_stack_debts = SLOT_TABLE_INIT(launch_stack_debt_t, 16, 1u << 16);
static pthread_mutex_t g_launch_stack_debt_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned int g_launch_stack_debt_count;

static int launch_stack_debt_get(CUcontext ctx, size_t *old_limit) {
  if (!__atomic_load_n(&g_launch_stack_debt_count, __ATOMIC_ACQUIRE)) return 0;
  pthread_mutex_lock(&g_launch_stack_debt_lock);
  const launch_stack_debt_t *entry = slot_table_find(&g_launch_stack_debts, (uintptr_t)ctx, 0);
  int found = entry != NULL;
  if (found) *old_limit = entry->old_limit;
  pthread_mutex_unlock(&g_launch_stack_debt_lock);
  return found;
}

static int launch_stack_debt_reserve(CUcontext ctx, size_t old_limit) {
  int created = 0;
  pthread_mutex_lock(&g_launch_stack_debt_lock);
  launch_stack_debt_t *entry = slot_table_insert(&g_launch_stack_debts, (uintptr_t)ctx, 0, &created);
  if (entry != NULL && created) {
    entry->old_limit = old_limit;
    __atomic_add_fetch(&g_launch_stack_debt_count, 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&g_launch_stack_debt_lock);
  return created;
}

static void launch_stack_debt_forget(CUcontext ctx) {
  if (!__atomic_load_n(&g_launch_stack_debt_count, __ATOMIC_ACQUIRE)) return;
  pthread_mutex_lock(&g_launch_stack_debt_lock);
  void *entry = slot_table_find(&g_launch_stack_debts, (uintptr_t)ctx, 0);
  if (entry != NULL) {
    slot_table_remove(&g_launch_stack_debts, entry);
    __atomic_sub_fetch(&g_launch_stack_debt_count, 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&g_launch_stack_debt_lock);
}

/* Caller owns the context-limit lock and has the target context current. */
static int launch_stack_restore(size_t old_limit) {
  if (pthread_rwlock_tryrdlock(&g_capture_gate) != 0) {
    LOGGER(WARNING, "could not acquire capture gate to restore launch context stack");
    return 0;
  }
  CUresult restore = CUDA_ERROR_UNKNOWN;
  if (capture_maybe_open()) {
    LOGGER(WARNING, "could not restore launch context stack during stream capture");
  } else {
    restore = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxSetLimit, CU_LIMIT_STACK_SIZE, old_limit);
    if (restore != CUDA_SUCCESS) LOGGER(WARNING, "could not restore launch context stack: %d", restore);
  }
  pthread_rwlock_unlock(&g_capture_gate);
  return restore == CUDA_SUCCESS;
}

/* Called with the context-limit mutex held and ctx current. A verified lower
 * limit also resolves the record, for example after an explicit stack decrease. */
static int launch_stack_debt_recover(CUcontext ctx, size_t old_limit) {
  size_t current_limit;
  if ((CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetLimit, &current_limit,
                           CU_LIMIT_STACK_SIZE) != CUDA_SUCCESS || current_limit > old_limit) &&
      !launch_stack_restore(old_limit)) return 0;
  launch_stack_debt_forget(ctx);
  return 1;
}

static CUresult launch_stack_begin(launch_stack_t *stack, CUfunction function,
                                   const CUlaunchConfig *config, int ptsz, int cooperative,
                                   void **params, void **extra);
static void launch_stack_end(launch_stack_t *stack, CUresult result);

static void launch_stack_restore_cancel(const launch_stack_t *stack) {
  if (stack->context != NULL) pthread_setcancelstate(stack->cancel_state, NULL);
}

#define LAUNCH_CONFIG(stream) {gridDimX, gridDimY, gridDimZ, blockDimX, blockDimY, \
                               blockDimZ, sharedMemBytes, stream, NULL, 0}

CUresult cuLaunchKernel_ptsz(CUfunction f, unsigned int gridDimX,
                             unsigned int gridDimY, unsigned int gridDimZ,
                             unsigned int blockDimX, unsigned int blockDimY,
                             unsigned int blockDimZ,
                             unsigned int sharedMemBytes, CUstream hStream,
                             void **kernelParams, void **extra) {
  CUresult ret;
  CUdevice device;
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  int host_index = get_host_device_index_by_cuda_device(device);
  launch_rate_limiter(sm_launch_tokens(gridDimX, gridDimY, gridDimZ,
                                blockDimX, blockDimY, blockDimZ), host_index, hStream, 1);
  const CUlaunchConfig config = LAUNCH_CONFIG(hStream);
  launch_stack_t stack;
  ret = launch_stack_begin(&stack, f, &config, 1, 0, kernelParams, extra);
  if (ret != CUDA_SUCCESS) return ret;
  int gap = gap_begin(host_index, hStream, 1);
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLaunchKernel_ptsz, f, gridDimX,
                         gridDimY, gridDimZ, blockDimX, blockDimY, blockDimZ,
                         sharedMemBytes, hStream, kernelParams, extra);
  launch_stack_end(&stack, ret);
  if (gap) gap_end(host_index, hStream, 1, ret);
  launch_stack_restore_cancel(&stack);
DONE:
  return ret;
}

CUresult cuLaunchKernel(CUfunction f, unsigned int gridDimX,
                        unsigned int gridDimY, unsigned int gridDimZ,
                        unsigned int blockDimX, unsigned int blockDimY,
                        unsigned int blockDimZ, unsigned int sharedMemBytes,
                        CUstream hStream, void **kernelParams, void **extra) {
  CUresult ret;
  CUdevice device;
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  int host_index = get_host_device_index_by_cuda_device(device);
  launch_rate_limiter(sm_launch_tokens(gridDimX, gridDimY, gridDimZ,
                                blockDimX, blockDimY, blockDimZ), host_index, hStream, __CUDA_API_IS_PTSZ);
  const CUlaunchConfig config = LAUNCH_CONFIG(hStream);
  launch_stack_t stack;
  ret = launch_stack_begin(&stack, f, &config, __CUDA_API_IS_PTSZ, 0, kernelParams, extra);
  if (ret != CUDA_SUCCESS) return ret;
  int gap = gap_begin(host_index, hStream, __CUDA_API_IS_PTSZ);
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  gpu_device_lock_t heap_lock = GPU_DEVICE_LOCK_INITIALIZER;
  if (hStream == NULL && host_index >= 0 && heap_ledger_enabled()) {
    if (!lock_gpu_budget(&heap_lock, host_index) || !heap_ledger_transition(&heap_lock, 1)) {
      ret = CUDA_ERROR_OUT_OF_MEMORY;
      unlock_gpu_device(&heap_lock);
      launch_stack_end(&stack, ret);
      if (gap) gap_end(host_index, hStream, __CUDA_API_IS_PTSZ, ret);
      launch_stack_restore_cancel(&stack);
      return ret;
    }
  }
#endif
#ifdef VGPU_TEST_HEAP_TOKEN
  gpu_device_lock_t heap_test_lock = GPU_DEVICE_LOCK_INITIALIZER;
  heap_token_test_t heap_test = {.state = -1};
  const char *heap_test_path = getenv("VGPU_TEST_HEAP_TOKEN_FILE");
  if (heap_test_path && hStream == NULL) {
    if (!lock_gpu_budget(&heap_test_lock, host_index))
      LOGGER(FATAL, "heap test could not take launch device lock");
    heap_token_test_begin(&heap_test, heap_test_path, &heap_test_lock);
  }
#endif
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, __CUDA_API_PTSZ(cuLaunchKernel), f, gridDimX,
                         gridDimY, gridDimZ, blockDimX, blockDimY, blockDimZ,
                         sharedMemBytes, hStream, kernelParams, extra);
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  heap_ledger_transition(&heap_lock, 0);
  unlock_gpu_device(&heap_lock);
#endif
#ifdef VGPU_TEST_HEAP_TOKEN
  heap_token_test_finish(&heap_test, &heap_test_lock, ret);
  unlock_gpu_device(&heap_test_lock);
#endif
  launch_stack_end(&stack, ret);
  if (gap) gap_end(host_index, hStream, __CUDA_API_IS_PTSZ, ret);
  launch_stack_restore_cancel(&stack);
DONE:
  return ret;
}

CUresult cuLaunchKernelEx(CUlaunchConfig *config, CUfunction f, 
                           void **kernelParams, void **extra) {
  CUresult ret;
  CUdevice device;
  launch_stack_t stack = {0};
  int gap = 0;
  int host_index = -1;
  if (unlikely(config == NULL)) {
    goto CALL;
  }
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  host_index = get_host_device_index_by_cuda_device(device);
  launch_rate_limiter(sm_launch_tokens(config->gridDimX, config->gridDimY, config->gridDimZ,
                                config->blockDimX, config->blockDimY, config->blockDimZ),
               host_index, config->hStream, __CUDA_API_IS_PTSZ);
  ret = launch_stack_begin(&stack, f, config, __CUDA_API_IS_PTSZ, 0, kernelParams, extra);
  if (ret != CUDA_SUCCESS) return ret;
  gap = gap_begin(host_index, config->hStream, __CUDA_API_IS_PTSZ);
CALL:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, __CUDA_API_PTSZ(cuLaunchKernelEx),
                         config, f, kernelParams, extra);
  launch_stack_end(&stack, ret);
  if (gap) gap_end(host_index, config->hStream, __CUDA_API_IS_PTSZ, ret);
  launch_stack_restore_cancel(&stack);
DONE:
  return ret;
}

CUresult cuLaunchKernelEx_ptsz(CUlaunchConfig *config, CUfunction f, 
                               void **kernelParams, void **extra) {
  CUresult ret; 
  CUdevice device;
  launch_stack_t stack = {0};
  int gap = 0;
  int host_index = -1;
  if (unlikely(config == NULL)) {
    goto CALL;
  }
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  host_index = get_host_device_index_by_cuda_device(device);
  launch_rate_limiter(sm_launch_tokens(config->gridDimX, config->gridDimY, config->gridDimZ,
                                config->blockDimX, config->blockDimY, config->blockDimZ),
               host_index, config->hStream, 1);
  ret = launch_stack_begin(&stack, f, config, 1, 0, kernelParams, extra);
  if (ret != CUDA_SUCCESS) return ret;
  gap = gap_begin(host_index, config->hStream, 1);
CALL:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLaunchKernelEx_ptsz,
                         config, f, kernelParams, extra);
  launch_stack_end(&stack, ret);
  if (gap) gap_end(host_index, config->hStream, 1, ret);
  launch_stack_restore_cancel(&stack);
DONE:
  return ret;
}

CUresult cuLaunch(CUfunction f) {
  CUresult ret; 
  CUdevice device;
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  int host_index = get_host_device_index_by_cuda_device(device);
  if (host_index >= 0) {
    cuda_rate_limiter(sm_launch_tokens(1, 1, 1, g_block_x[host_index], g_block_y[host_index],
                                  g_block_z[host_index]), host_index);
  }
  int gap = gap_begin(host_index, CU_STREAM_LEGACY, 0);
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLaunch, f);
  if (gap) gap_end(host_index, CU_STREAM_LEGACY, 0, ret);
DONE:
  return ret;
}

CUresult cuLaunchCooperativeKernel_ptsz(
    CUfunction f, unsigned int gridDimX, unsigned int gridDimY,
    unsigned int gridDimZ, unsigned int blockDimX, unsigned int blockDimY,
    unsigned int blockDimZ, unsigned int sharedMemBytes, CUstream hStream,
    void **kernelParams) {
  CUdevice device;
  CUresult ret;
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  int host_index = get_host_device_index_by_cuda_device(device);
  launch_rate_limiter(sm_launch_tokens(gridDimX, gridDimY, gridDimZ,
                                blockDimX, blockDimY, blockDimZ), host_index, hStream, 1);
  const CUlaunchConfig config = LAUNCH_CONFIG(hStream);
  launch_stack_t stack;
  ret = launch_stack_begin(&stack, f, &config, 1, 1, kernelParams, NULL);
  if (ret != CUDA_SUCCESS) return ret;
  int gap = gap_begin(host_index, hStream, 1);
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLaunchCooperativeKernel_ptsz, f,
                         gridDimX, gridDimY, gridDimZ, blockDimX, blockDimY,
                         blockDimZ, sharedMemBytes, hStream, kernelParams);
  launch_stack_end(&stack, ret);
  if (gap) gap_end(host_index, hStream, 1, ret);
  launch_stack_restore_cancel(&stack);
DONE:
  return ret;
}

CUresult cuLaunchCooperativeKernel(CUfunction f,
    unsigned int gridDimX, unsigned int gridDimY, unsigned int gridDimZ,
    unsigned int blockDimX, unsigned int blockDimY, unsigned int blockDimZ,
    unsigned int sharedMemBytes, CUstream hStream, void **kernelParams) {
  CUdevice device;
  CUresult ret; 
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }    
  int host_index = get_host_device_index_by_cuda_device(device);
  launch_rate_limiter(sm_launch_tokens(gridDimX, gridDimY, gridDimZ,
                                blockDimX, blockDimY, blockDimZ), host_index, hStream, __CUDA_API_IS_PTSZ);
  const CUlaunchConfig config = LAUNCH_CONFIG(hStream);
  launch_stack_t stack;
  ret = launch_stack_begin(&stack, f, &config, __CUDA_API_IS_PTSZ, 1, kernelParams, NULL);
  if (ret != CUDA_SUCCESS) return ret;
  int gap = gap_begin(host_index, hStream, __CUDA_API_IS_PTSZ);
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, __CUDA_API_PTSZ(cuLaunchCooperativeKernel), f,
                         gridDimX, gridDimY, gridDimZ, blockDimX, blockDimY,
                         blockDimZ, sharedMemBytes, hStream, kernelParams);
  launch_stack_end(&stack, ret);
  if (gap) gap_end(host_index, hStream, __CUDA_API_IS_PTSZ, ret);
  launch_stack_restore_cancel(&stack);
DONE:
  return ret;
}

#undef LAUNCH_CONFIG

CUresult cuLaunchGrid(CUfunction f, int grid_width, int grid_height) {
  CUresult ret;  
  CUdevice device;
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  int host_index = get_host_device_index_by_cuda_device(device);
  if (host_index >= 0) {
    cuda_rate_limiter(sm_launch_tokens(grid_width > 0 ? grid_width : 0, grid_height > 0 ? grid_height : 0, 1,
                                       g_block_x[host_index], g_block_y[host_index], g_block_z[host_index]),
                      host_index);
  }
  int gap = gap_begin(host_index, CU_STREAM_LEGACY, 0);
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLaunchGrid, f, grid_width,grid_height);
  if (gap) gap_end(host_index, CU_STREAM_LEGACY, 0, ret);
DONE:
  return ret;
}

CUresult cuLaunchGridAsync(CUfunction f, int grid_width, int grid_height, CUstream hStream) {
  CUresult ret;  
  CUdevice device;
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  int host_index = get_host_device_index_by_cuda_device(device);
  if (host_index >= 0) {
    cuda_rate_limiter(sm_launch_tokens(grid_width > 0 ? grid_width : 0, grid_height > 0 ? grid_height : 0, 1,
                                       g_block_x[host_index], g_block_y[host_index], g_block_z[host_index]),
                      host_index);
  }
  int gap = gap_begin(host_index, hStream, 0);
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLaunchGridAsync, f, grid_width, grid_height, hStream);
  if (gap) gap_end(host_index, hStream, 0, ret);
DONE:
  return ret;
}

/* Multi-device cooperative launch: applies the per-device throttle by
 * extracting host_index from each entry's stream context. Rare API; we keep
 * the simple approach of throttling per entry rather than aggregating, so
 * each per-device token bucket sees its own portion of the work. */
CUresult cuLaunchCooperativeKernelMultiDevice(CUDA_LAUNCH_PARAMS *launchParamsList,
                                              unsigned int numDevices,
                                              unsigned int flags) {
  if (likely(launchParamsList != NULL)) {
    for (unsigned int i = 0; i < numDevices; i++) {
      CUDA_LAUNCH_PARAMS *p = &launchParamsList[i];
      CUresult ret;
      CUcontext sctx = NULL;
      /* CUDA_INTERNAL_CHECK doesn't null-check the entry, hence the explicit
       * guards below. cuStreamGetCtx_v2 is preferred where available (also
       * reports a green context, which we don't need, but keeps this working
       * if the older entry is ever retired); the two take a different
       * argument count and cuda_sym_t is unprototyped, so the arity below is
       * load-bearing. */
      if (likely(CUDA_FIND_ENTRY(cuda_library_entry, __CUDA_API_PTSZ(cuStreamGetCtx_v2)))) {
        ret = CUDA_INTERNAL_CHECK(cuda_library_entry, __CUDA_API_PTSZ(cuStreamGetCtx_v2),
                                  p->hStream, &sctx, NULL);
      } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, __CUDA_API_PTSZ(cuStreamGetCtx)))) {
        ret = CUDA_INTERNAL_CHECK(cuda_library_entry, __CUDA_API_PTSZ(cuStreamGetCtx),
                                  p->hStream, &sctx);
      } else {
        ret = CUDA_ERROR_NOT_FOUND;
      }
      if (unlikely(ret != CUDA_SUCCESS || sctx == NULL)) {
        continue;
      }
      CUcontext prev = NULL;
      ret = _cuCtxPushCurrent(sctx);
      if (unlikely(ret != CUDA_SUCCESS)) {
        continue;
      }
      CUdevice device;
      ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
      if (likely(ret == CUDA_SUCCESS)) {
        /* cppcheck-suppress uninitvar ; device is the out-param of the
         * cuCtxGetDevice call above, which CUDA_INTERNAL_CHECK hides from
         * cppcheck, and it is only read when that call returned SUCCESS. */
        int host_index = get_host_device_index_by_cuda_device(device);
        cuda_rate_limiter(sm_launch_tokens(p->gridDimX, p->gridDimY, p->gridDimZ,
                                      p->blockDimX, p->blockDimY, p->blockDimZ), host_index);
      }
      _cuCtxPopCurrent(&prev);
    }
  }
  return CUDA_ENTRY_CHECK(cuda_library_entry, cuLaunchCooperativeKernelMultiDevice,
                          launchParamsList, numDevices, flags);
}

/* ---- CUDA Graph throttling ---- *
 * cuLaunchKernel-style hooks consult rate_limiter per launch, but a graph
 * batches many kernels into one cuGraphLaunch call, so without special
 * handling every kernel inside it bypasses the token bucket. Walking the
 * graph on every launch would defeat graphs' whole latency win (PyTorch 2.x
 * replays them hundreds of times per second).
 *
 * Walk the source graph at instantiation and update, and cache the kernel
 * costs and their enabled total by CUgraphExec. Recompute that total after
 * a successful node enable/disable. Launch reads the total without walking
 * nodes or calling the driver for their state. Destroy frees the slot.
 *
 * Known limitations, accepted as imprecision: cuGraphExecKernelNodeSetParams
 * (and _v2) can replace a node's grid/block after instantiation without us
 * updating the cached cost -- correctly delta-updating would need either a
 * per-exec shadow copy of every node's params or invalidating the entry
 * outright, neither appealing for a rarely-used API. Similarly not hooked:
 * ExecChildGraphNodeSetParams and the non-kernel Exec*SetParams variants
 * (they don't affect kernel cost), plus conditional/batched-memop nodes. */

/* A graph's allocations (alloc nodes), which the driver maps from the graph
 * pool of the device they reside on at upload or launch: see graph_mem_admit().
 * Only the devices the graph actually allocates on are listed, so a graph
 * without alloc nodes has n == 0 and the usual single-device graph n == 1.
 * dev is the CUDA ordinal selected by the allocation node's pool location. */
typedef struct {
  int dev;          /* CUDA ordinal, 0 <= dev < MAX_DEVICE_COUNT */
  size_t need;      /* what they take from the pool: include/graph_pool_sim.h */
  size_t kept;      /* of which allocated and never freed by the graph: held after a launch */
  size_t own_held;  /* of those, held now (graph_cost_lookup): the exec relaunched gets them back */
} graph_mem_dev_t;
typedef struct {
  int n;                                  /* entries in use in d[] */
  int side;                               /* its record has a graph_side_t */
  graph_mem_dev_t d[MAX_DEVICE_COUNT];    /* one per device, distinct dev */
} graph_mem_t;

/* What a launch changes in what the process holds from the pools: the allocations the
 * graph leaves allocated, and the ones from elsewhere its free nodes give back. Only
 * graphs that have either carry one. */
typedef struct {
  CUdeviceptr dptr;
  size_t bytes;
  int dev;
} graph_kept_t;
typedef struct {
  size_t nkept;
  graph_kept_t *kept;
  size_t nforeign;
  CUdeviceptr *foreign;
} graph_side_t;

static void graph_side_free(graph_side_t *side) {
  if (side == NULL) return;
  free(side->kept);
  free(side->foreign);
  free(side);
}

/* Which nodes depend on which, for the pool model: per node, a bit for each free node
 * it depends on, directly or not. Built for the top-level graph when it frees
 * anything; when the bit matrix would pass GRAPH_DEPS_MAX_WORDS 64-bit words (8 MiB),
 * the model goes by node order alone. */
#define GRAPH_DEPS_MAX_WORDS ((size_t)1 << 20)
typedef struct {
  size_t n, words;
  int *free_index;      /* per node: its number among the free nodes, -1 for others */
  uint64_t *bits;       /* n rows of `words` */
} graph_deps_t;

static int graph_deps_depends(void *ctx, int earlier, int later) {
  const graph_deps_t *d = (const graph_deps_t *)ctx;
  if (earlier < 0 || later < 0 || (size_t)earlier >= d->n || (size_t)later >= d->n) return 0;
  int f = d->free_index[earlier];
  if (f < 0) return 0;
  return (int)((d->bits[(size_t)later * d->words + (size_t)f / 64] >> ((unsigned)f % 64)) & 1);
}

typedef struct {
  CUgraphNode node;
  size_t index;
} graph_node_index_t;

static int graph_node_index_cmp(const void *a, const void *b) {
  uintptr_t x = (uintptr_t)((const graph_node_index_t *)a)->node;
  uintptr_t y = (uintptr_t)((const graph_node_index_t *)b)->node;
  return x < y ? -1 : x > y;
}

static long graph_node_lookup(const graph_node_index_t *sorted, size_t n, CUgraphNode node) {
  size_t lo = 0, hi = n;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if ((uintptr_t)sorted[mid].node < (uintptr_t)node) lo = mid + 1;
    else hi = mid;
  }
  return lo < n && sorted[lo].node == node ? (long)sorted[lo].index : -1;
}

/* One entry point's go at the graph's edges. */
static int graph_edges_with(CUgraph graph, int v2, CUgraphNode **from, CUgraphNode **to, size_t *nedges) {
  size_t count = 0;
  CUresult r = v2 ? CUDA_INTERNAL_CALL(cuda_library_entry, cuGraphGetEdges_v2, graph, NULL, NULL, NULL, &count)
                  : CUDA_INTERNAL_CALL(cuda_library_entry, cuGraphGetEdges, graph, NULL, NULL, &count);
  if (r != CUDA_SUCCESS) return 0;
  if (count == 0) return 1;
  *from = (CUgraphNode *)malloc(count * sizeof(**from));
  *to = (CUgraphNode *)malloc(count * sizeof(**to));
  CUgraphEdgeData *data = v2 ? (CUgraphEdgeData *)malloc(count * sizeof(*data)) : NULL;
  size_t got = count;
  if (*from == NULL || *to == NULL || (v2 && data == NULL)) {
    r = CUDA_ERROR_OUT_OF_MEMORY;
  } else if (v2) {
    r = CUDA_INTERNAL_CALL(cuda_library_entry, cuGraphGetEdges_v2, graph, *from, *to, data, &got);
  } else {
    r = CUDA_INTERNAL_CALL(cuda_library_entry, cuGraphGetEdges, graph, *from, *to, &got);
  }
  free(data);
  if (r != CUDA_SUCCESS || got > count) {
    free(*from);
    free(*to);
    *from = *to = NULL;
    return 0;
  }
  *nedges = got;
  return 1;
}

/* The graph's edges, from[i] -> to[i], *nedges of them. The original entry point first,
 * which refuses with CUDA_ERROR_LOSSY_QUERY a graph with non-default edge data; _v2
 * then. 0 if they could not be had, which is not the same as a graph without edges. */
static int graph_edges(CUgraph graph, CUgraphNode **from, CUgraphNode **to, size_t *nedges) {
  *from = *to = NULL;
  *nedges = 0;
  if (CUDA_FIND_ENTRY(cuda_library_entry, cuGraphGetEdges) && graph_edges_with(graph, 0, from, to, nedges)) {
    return 1;
  }
  return CUDA_FIND_ENTRY(cuda_library_entry, cuGraphGetEdges_v2) && graph_edges_with(graph, 1, from, to, nedges);
}

/* 0 if the dependencies could not be worked out: the model then goes by node order. */
static int graph_deps_build(CUgraph graph, const CUgraphNode *nodes, const CUgraphNodeType *types,
                            size_t n, graph_deps_t *deps) {
  memset(deps, 0, sizeof(*deps));
  size_t nfree = 0;
  for (size_t i = 0; i < n; i++) nfree += types[i] == CU_GRAPH_NODE_TYPE_MEM_FREE;
  if (nfree == 0) return 0;
  size_t words = (nfree + 63) / 64;
  if (n > GRAPH_DEPS_MAX_WORDS / words) return 0;
  CUgraphNode *from = NULL, *to = NULL;
  size_t nedges = 0;
  if (!graph_edges(graph, &from, &to, &nedges)) return 0;
  graph_node_index_t *sorted = (graph_node_index_t *)malloc(n * sizeof(*sorted));
  size_t *indeg = (size_t *)calloc(n, sizeof(*indeg));
  size_t *first = (size_t *)calloc(n + 1, sizeof(*first));   /* CSR by source */
  size_t *succ = (size_t *)malloc((nedges ? nedges : 1) * sizeof(*succ));
  size_t *queue = (size_t *)malloc(n * sizeof(*queue));
  long *src = (long *)malloc((nedges ? nedges : 1) * sizeof(*src));
  long *dst = (long *)malloc((nedges ? nedges : 1) * sizeof(*dst));
  deps->free_index = (int *)malloc(n * sizeof(*deps->free_index));
  deps->bits = (uint64_t *)calloc(n * words, sizeof(*deps->bits));
  int ok = sorted && indeg && first && succ && queue && src && dst && deps->free_index && deps->bits;
  size_t done = 0;
  if (ok) {
    for (size_t i = 0; i < n; i++) {
      sorted[i].node = nodes[i];
      sorted[i].index = i;
    }
    qsort(sorted, n, sizeof(*sorted), graph_node_index_cmp);
    for (size_t e = 0; e < nedges && ok; e++) {
      src[e] = graph_node_lookup(sorted, n, from[e]);
      dst[e] = graph_node_lookup(sorted, n, to[e]);
      if (src[e] < 0 || dst[e] < 0) ok = 0;
      else first[src[e] + 1]++;
    }
  }
  if (ok) {
    for (size_t i = 0; i < n; i++) first[i + 1] += first[i];
    size_t *fill = queue;   /* borrowed as the write cursor per source */
    for (size_t i = 0; i < n; i++) fill[i] = first[i];
    for (size_t e = 0; e < nedges; e++) {
      succ[fill[src[e]]++] = (size_t)dst[e];
      indeg[dst[e]]++;
    }
    int f = 0;
    for (size_t i = 0; i < n; i++) {
      deps->free_index[i] = types[i] == CU_GRAPH_NODE_TYPE_MEM_FREE ? f++ : -1;
    }
    /* Kahn: a node's bits are final once all it depends on have passed theirs on. */
    size_t head = 0, tail = 0;
    for (size_t i = 0; i < n; i++) {
      if (indeg[i] == 0) queue[tail++] = i;
    }
    while (head < tail) {
      size_t u = queue[head++];
      done++;
      uint64_t *bu = &deps->bits[u * words];
      int fu = deps->free_index[u];
      if (fu >= 0) bu[(size_t)fu / 64] |= 1ull << ((unsigned)fu % 64);
      for (size_t k = first[u]; k < first[u + 1]; k++) {
        size_t v = succ[k];
        uint64_t *bv = &deps->bits[v * words];
        for (size_t w = 0; w < words; w++) bv[w] |= bu[w];
        if (--indeg[v] == 0) queue[tail++] = v;
      }
    }
    ok = done == n;
  }
  free(from);
  free(to);
  free(sorted);
  free(indeg);
  free(first);
  free(succ);
  free(queue);
  free(src);
  free(dst);
  if (!ok) {
    free(deps->free_index);
    free(deps->bits);
    memset(deps, 0, sizeof(*deps));
    return 0;
  }
  deps->n = n;
  deps->words = words;
  return 1;
}

/* One walk of one graph: the model per device, the dependencies, and the frees of
 * memory from elsewhere. */
typedef struct {
  graph_pool_sim_t sims[MAX_DEVICE_COUNT];   /* with mem->d[] */
  graph_deps_t deps;
  int have_deps;
  int complete;
  CUdeviceptr *foreign;
  size_t nforeign, cap_foreign;
} graph_walk_t;

/* An alloc node on dev, node its index. Devices outside the library's range are
 * ignored, as cuMemAlloc on them is not limited either. */
static void graph_mem_alloc(graph_mem_t *mem, graph_walk_t *w, int dev, CUdeviceptr dptr, size_t bytes, int node) {
  if (dev < 0 || dev >= MAX_DEVICE_COUNT) return;
  int i = 0;
  while (i < mem->n && mem->d[i].dev != dev) i++;
  if (i == mem->n) {
    if (mem->n >= MAX_DEVICE_COUNT) return;   /* unreachable: dev values are distinct */
    mem->d[i].dev = dev;
    mem->d[i].need = 0;
    mem->d[i].kept = 0;
    mem->d[i].own_held = 0;
    graph_pool_sim_init(&w->sims[i]);
    if (w->have_deps) graph_pool_sim_set_depends(&w->sims[i], graph_deps_depends, &w->deps);
    mem->n++;
  }
  graph_pool_sim_alloc(&w->sims[i], (uint64_t)dptr, bytes, node);
  mem->d[i].need = w->sims[i].top;
}

/* A free node. Of memory allocated elsewhere it makes nothing available to this graph,
 * but gives it back to the process when the graph runs. */
static void graph_mem_free(const graph_mem_t *mem, graph_walk_t *w, CUdeviceptr dptr, int node) {
  for (int i = 0; i < mem->n; i++) {
    if (graph_pool_sim_free(&w->sims[i], (uint64_t)dptr, node)) return;
  }
  if (w->nforeign == w->cap_foreign) {
    size_t cap = w->cap_foreign ? w->cap_foreign * 2 : 8;
    CUdeviceptr *grown = (CUdeviceptr *)realloc(w->foreign, cap * sizeof(*grown));
    if (grown == NULL) return;   /* the block stays held in our books: a little too much */
    w->foreign = grown;
    w->cap_foreign = cap;
  }
  w->foreign[w->nforeign++] = dptr;
}

typedef struct {
  CUgraphNode node;         /* handle accepted by the driver for this exec */
  int64_t tokens;
  unsigned int disabled;
} graph_kernel_cost_t;

typedef struct {
  graph_kernel_cost_t *nodes;
  size_t count;
  size_t capacity;
  int incomplete;
} graph_kernels_t;

/* One live exec. Growable (include/slot_table.h), because vLLM's default piecewise
 * mode alone captures a graph per submodule per batch size, into the thousands, and
 * an exec that does not fit goes unthrottled and unchecked. Consulted on every
 * cuGraphLaunch, so the usual graph (at most one device) stays inline; a graph
 * allocating on several devices keeps its list on the heap. */
typedef struct {
  slot_header_t h;        /* the exec */
  int64_t tokens;         /* enabled kernel cost, ready for replay */
  graph_kernels_t kernels;
  int64_t full_tokens;    /* conservative charge if update-node pairing is unknown */
  int uncertain_pairing;
  CUcontext ctx;          /* current at instantiation: its teardown takes the exec along */
  int launch_dev;         /* that context's device, what the tokens are charged to; -1 unknown */
  int mem_n;              /* devices allocated on, as graph_mem_t.n */
  graph_mem_dev_t mem1;   /* mem_n == 1 */
  graph_mem_dev_t *mem_more;  /* mem_n > 1: mem_n entries */
  graph_side_t *side;     /* NULL unless the graph keeps or frees memory from elsewhere */
} graph_cost_entry_t;
static slot_table_t g_graph_cost = SLOT_TABLE_INIT(graph_cost_entry_t, 4096, 1u << 20);
static pthread_mutex_t g_graph_cost_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_graph_cost_full_warned = 0;

/* Called from child_after_fork. Reinit the lock (POSIX leaves inherited
 * mutex state undefined) and wipe the cache -- parent CUgraphExec handles
 * are invalid here because CUDA contexts don't survive fork. */
static void graph_cost_after_fork(void) {
  pthread_mutex_init(&g_graph_cost_lock, NULL);
  slot_table_abandon(&g_graph_cost);
  g_graph_cost_full_warned = 0;
}

extern CUresult _cuGraphKernelNodeGetParams(CUgraphNode hNode, CUDA_KERNEL_NODE_PARAMS *nodeParams);

static void graph_kernel_append(graph_kernels_t *kernels, CUgraphNode node, int64_t tokens) {
  if (kernels == NULL || kernels->incomplete) return;
  if (kernels->count == kernels->capacity) {
    if (kernels->capacity > SIZE_MAX / sizeof(*kernels->nodes) / 2) {
      kernels->incomplete = 1;
      return;
    }
    size_t cap = kernels->capacity ? kernels->capacity * 2 : 4;
    graph_kernel_cost_t *nodes = realloc(kernels->nodes, cap * sizeof(*nodes));
    if (nodes == NULL) {
      kernels->incomplete = 1;
      return;
    }
    kernels->nodes = nodes;
    kernels->capacity = cap;
  }
  kernels->nodes[kernels->count++] = (graph_kernel_cost_t){.node = node, .tokens = tokens};
}

/* Copy the driver-owned body list for a conditional node. The tracking table is
 * declared with the conditional admission code below; this helper keeps the
 * graph cost walker independent of that declaration order. */
static int graph_cond_copy_bodies(CUgraphNode node, CUgraph **bodies, unsigned int *count);

static int walk_graph_nodes(CUgraph graph, int64_t *tokens, graph_mem_t *mem,
                            graph_walk_t *w, int as_node, graph_kernels_t *kernels) {
  if (unlikely(!graph)) return 0;
  /* Enumeration is needed for both models. Kernel metadata is optional and
   * is queried only when estimating replay cost. */
  if (unlikely(!CUDA_FIND_ENTRY(cuda_library_entry, cuGraphGetNodes) ||
               !CUDA_FIND_ENTRY(cuda_library_entry, cuGraphNodeGetType))) {
    return 0;
  }
  int kernel_api = CUDA_FIND_ENTRY(cuda_library_entry, cuGraphKernelNodeGetParams) ||
                   CUDA_FIND_ENTRY(cuda_library_entry, cuGraphKernelNodeGetParams_v2);
  size_t num_nodes = 0;
  CUresult r = CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphGetNodes,
                                   graph, NULL, &num_nodes);
  if (r != CUDA_SUCCESS) return 0;
  if (num_nodes == 0) return 1;
  CUgraphNode *nodes = (CUgraphNode*)malloc(num_nodes * sizeof(CUgraphNode));
  /* cppcheck-suppress memleak ; false positive: nodes is NULL on this path */
  if (unlikely(!nodes)) return 0;
  r = CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphGetNodes,
                          graph, nodes, &num_nodes);
  /* Types first: whether the dependencies are worth working out depends on them. */
  if (r != CUDA_SUCCESS) {
    free(nodes);
    return 0;
  }
  CUgraphNodeType *types = (CUgraphNodeType *)malloc(num_nodes * sizeof(*types));
  int complete = types != NULL;
  if (types != NULL) {
    int allocs = 0, frees = 0;
    for (size_t i = 0; i < num_nodes; i++) {
      if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphNodeGetType, nodes[i], &types[i]) != CUDA_SUCCESS) {
        types[i] = CU_GRAPH_NODE_TYPE_EMPTY;
        complete = 0;
      }
      allocs |= types[i] == CU_GRAPH_NODE_TYPE_MEM_ALLOC;
      frees |= types[i] == CU_GRAPH_NODE_TYPE_MEM_FREE;
    }
    if (as_node < 0 && allocs && frees && !w->have_deps) {
      w->have_deps = graph_deps_build(graph, nodes, types, num_nodes, &w->deps);
    }
    for (size_t i = 0; i < num_nodes; i++) {
      CUgraphNodeType type = types[i];
      /* A child graph's nodes count as the child node itself, in the parent's order. */
      int node = as_node >= 0 ? as_node : (int)(i > INT32_MAX ? INT32_MAX : i);
      if (type == CU_GRAPH_NODE_TYPE_KERNEL) {
        if (kernels == NULL) continue;
        CUDA_KERNEL_NODE_PARAMS params = {0};
        if (!kernel_api || _cuGraphKernelNodeGetParams(nodes[i], &params) != CUDA_SUCCESS) {
          complete = 0;
          continue;
        }
        int64_t t = sm_launch_tokens(params.gridDimX, params.gridDimY, params.gridDimZ,
                                     params.blockDimX, params.blockDimY, params.blockDimZ);
        graph_kernel_append(kernels, nodes[i], t);
        *tokens = *tokens > SM_LAUNCH_TOKENS_MAX - t ? SM_LAUNCH_TOKENS_MAX : *tokens + t;
      } else if (type == CU_GRAPH_NODE_TYPE_GRAPH) {
        if (unlikely(!CUDA_FIND_ENTRY(cuda_library_entry, cuGraphChildGraphNodeGetGraph))) {
          complete = 0;
          continue;
        }
        CUgraph child = NULL;
        if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphChildGraphNodeGetGraph,
                                nodes[i], &child) == CUDA_SUCCESS) {
          if (!walk_graph_nodes(child, tokens, mem, w, node, kernels)) complete = 0;
        } else {
          complete = 0;
        }
      } else if (type == CU_GRAPH_NODE_TYPE_MEM_ALLOC &&
                  CUDA_FIND_ENTRY(cuda_library_entry, cuGraphMemAllocNodeGetParams)) {
        CUDA_MEM_ALLOC_NODE_PARAMS params;
        memset(&params, 0, sizeof(params));
        if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphMemAllocNodeGetParams,
                                nodes[i], &params) != CUDA_SUCCESS) {
          complete = 0;
          continue;
        }
        CUdevice device;
        if (memory_location_device(&params.poolProps.location, &device)) {
          graph_mem_alloc(mem, w, device, params.dptr, params.bytesize, node);
        }
      } else if (type == CU_GRAPH_NODE_TYPE_MEM_ALLOC) {
        complete = 0;
      } else if (type == CU_GRAPH_NODE_TYPE_MEM_FREE) {
        CUdeviceptr dptr = 0;
        if (CUDA_FIND_ENTRY(cuda_library_entry, cuGraphMemFreeNodeGetParams) &&
            CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphMemFreeNodeGetParams,
                                 nodes[i], &dptr) == CUDA_SUCCESS) {
          graph_mem_free(mem, w, dptr, node);
        } else {
          complete = 0;
        }
      } else if (type == CU_GRAPH_NODE_TYPE_CONDITIONAL) {
        /* Conditional bodies are driver-created graphs and are recorded by
         * graph_cond_store when the node is added. Walk every possible body:
         * the condition value is runtime state, so admission must account for
         * a body that may execute even when its current value is zero. */
        CUgraph *bodies = NULL;
        unsigned int body_count = 0;
        int copied = graph_cond_copy_bodies(nodes[i], &bodies, &body_count);
        if (!copied) {
          complete = 0;
        } else {
          for (unsigned int b = 0; b < body_count; b++) {
            if (!walk_graph_nodes(bodies[b], tokens, mem, w, node, kernels))
              complete = 0;
          }
          free(bodies);
        }
      } else if (type == CU_GRAPH_NODE_TYPE_MEMCPY ||
                 type == CU_GRAPH_NODE_TYPE_MEMSET ||
                 type == CU_GRAPH_NODE_TYPE_HOST ||
                 type == CU_GRAPH_NODE_TYPE_WAIT_EVENT ||
                 type == CU_GRAPH_NODE_TYPE_EVENT_RECORD ||
                 type == CU_GRAPH_NODE_TYPE_EXT_SEMAS_SIGNAL ||
                 type == CU_GRAPH_NODE_TYPE_EXT_SEMAS_WAIT ||
                 type == CU_GRAPH_NODE_TYPE_BATCH_MEM_OP ||
                 type == CU_GRAPH_NODE_TYPE_EMPTY) {
        /* These nodes may do work, but they do not have an SM kernel estimate
         * in this model. They are known graph node types, so do not discard a
         * valid alloc/side model merely because they are present. */
      } else {
        /* Do not call an unrecognised executable node a known zero-cost graph.
         * The conservative fallback still applies to newer node types. */
        complete = 0;
      }
    }
  }
  free(types);
  free(nodes);
  return complete;
}

/* Node by node in the order cuGraphGetNodes gives, the creation order, which is the
 * driver's: see include/graph_pool_sim.h. *side, if asked for, gets what a launch
 * changes in what the process holds, or NULL. */
static void walk_graph_cost(CUgraph graph, int64_t *tokens, graph_mem_t *mem,
                           graph_side_t **side, graph_kernels_t *kernels) {
  graph_walk_t *w = (graph_walk_t *)calloc(1, sizeof(*w));
  if (side != NULL) *side = NULL;
  if (w == NULL) {
    if (kernels != NULL) kernels->incomplete = 1;
    return;
  }
  w->complete = walk_graph_nodes(graph, tokens, mem, w, -1, kernels);
  if (!w->complete && kernels != NULL) {
    kernels->incomplete = 1;
  }
  size_t nkept = 0;
  for (int i = 0; i < mem->n; i++) {
    mem->d[i].kept = w->sims[i].live_bytes;
    if (!w->sims[i].degraded) nkept += w->sims[i].nlive;
  }
  if (side != NULL && (nkept > 0 || w->nforeign > 0)) {
    graph_side_t *sd = (graph_side_t *)calloc(1, sizeof(*sd));
    if (sd != NULL && nkept > 0) sd->kept = (graph_kept_t *)malloc(nkept * sizeof(*sd->kept));
    if (sd != NULL && (nkept == 0 || sd->kept != NULL)) {
      for (int i = 0; i < mem->n; i++) {
        if (w->sims[i].degraded) continue;
        for (size_t k = 0; k < w->sims[i].nlive; k++) {
          sd->kept[sd->nkept].dptr = (CUdeviceptr)w->sims[i].live[k].key;
          sd->kept[sd->nkept].bytes = w->sims[i].live[k].size;
          sd->kept[sd->nkept].dev = mem->d[i].dev;
          sd->nkept++;
        }
      }
      sd->foreign = w->foreign;
      sd->nforeign = w->nforeign;
      w->foreign = NULL;
      *side = sd;
    } else {
      graph_side_free(sd);
    }
  }
  for (int i = 0; i < mem->n; i++) graph_pool_sim_destroy(&w->sims[i]);
  free(w->deps.free_index);
  free(w->deps.bits);
  free(w->foreign);
  int complete = w->complete;
  free(w);
  if (kernels != NULL && !complete) kernels->incomplete = 1;
}

static void graph_cost_store_mem(graph_cost_entry_t *e, const graph_mem_t *mem) {
  free(e->mem_more);
  e->mem_more = NULL;
  e->mem_n = mem->n;
  if (mem->n == 0) return;
  e->mem1 = mem->d[0];
  if (mem->n == 1) return;
  e->mem_more = (graph_mem_dev_t *)malloc((size_t)mem->n * sizeof(*e->mem_more));
  if (e->mem_more == NULL) {
    LOGGER(WARNING, "out of memory: a graph allocating on %d devices is only checked on device %d",
           mem->n, mem->d[0].dev);
    e->mem_n = 1;
    return;
  }
  memcpy(e->mem_more, mem->d, (size_t)mem->n * sizeof(*e->mem_more));
}

static void graph_kernel_recount(graph_cost_entry_t *e) {
  int64_t total = 0;
  for (size_t i = 0; i < e->kernels.count; i++) {
    graph_kernel_cost_t *node = &e->kernels.nodes[i];
    if (!node->disabled) {
      int64_t cost = node->tokens;
      total = total > SM_LAUNCH_TOKENS_MAX - cost ? SM_LAUNCH_TOKENS_MAX : total + cost;
    }
  }
  e->tokens = e->uncertain_pairing && total > 0 ? e->full_tokens : total;
}

/* Updates keep the enable bits and the original node handles. For a replacement
 * graph with one kernel, its corresponding original kernel is unambiguous.
 * Match original or cloned handles when available. Never infer correspondence
 * from enumeration order: CUDA pairs by topology and dependency order. If we cannot pair all
 * nodes, retain the original handles, and charge the full new cost if any
 * kernel is still enabled. */
static void graph_kernel_update(graph_cost_entry_t *e, const graph_kernels_t *next, CUgraph graph) {
  graph_kernels_t *old = &e->kernels;
  if (next->incomplete || next->count != old->count || old->incomplete) {
    old->incomplete = 1;
    return;
  }
  if (next->count == 1) {
    old->nodes[0].tokens = next->nodes[0].tokens;
    e->uncertain_pairing = 0;
    return;
  }
  e->uncertain_pairing = 0;
  for (size_t i = 0; i < old->count; i++) {
    CUgraphNode node = old->nodes[i].node;
    size_t j = 0;
    while (j < next->count && next->nodes[j].node != node) j++;
    if (j == next->count && CUDA_FIND_ENTRY(cuda_library_entry, cuGraphNodeFindInClone) &&
        CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphNodeFindInClone, &node,
                            old->nodes[i].node, graph) == CUDA_SUCCESS) {
      j = 0;
      while (j < next->count && next->nodes[j].node != node) j++;
    }
    if (j == next->count) {
      e->uncertain_pairing = 1;
    } else {
      old->nodes[i].tokens = next->nodes[j].tokens;
    }
  }
}

/* An update changes what the exec does, not whose it is: its context and device stay
 * as they were, whatever is current now. A new exec overwrites all of a record: one
 * at that address belongs to an exec long gone. */
static void graph_cost_remember(CUgraphExec exec, int64_t tokens, const graph_mem_t *mem,
                                graph_side_t *side, graph_kernels_t *kernels, CUgraph graph, int update) {
  CUcontext ctx = NULL;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &ctx) != CUDA_SUCCESS) {
    ctx = NULL;   /* never swept by context: cuGraphExecDestroy still clears it */
  }
  CUdevice device;
  int launch_dev = -1;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device) == CUDA_SUCCESS) {
    /* cppcheck-suppress uninitvar ; out-param of the call above, read only on success */
    launch_dev = (int)device;
  }
  int created;
  pthread_mutex_lock(&g_graph_cost_lock);
  graph_cost_entry_t *e = (graph_cost_entry_t *)slot_table_insert(&g_graph_cost, (uintptr_t)exec, 0, &created);
  if (e != NULL) {
    if (!created && update) {
      graph_kernel_update(e, kernels, graph);
    } else {
      if (!created) free(e->kernels.nodes);
      e->kernels = *kernels;
      kernels->nodes = NULL;
      e->uncertain_pairing = 0;
    }
    e->full_tokens = tokens;
    e->tokens = tokens;
    if (!e->kernels.incomplete) graph_kernel_recount(e);
    if (created || !update) {
      e->ctx = ctx;
      e->launch_dev = launch_dev;
    }
    graph_cost_store_mem(e, mem);
    if (created) e->side = NULL;
    graph_side_free(e->side);
    e->side = side;
    side = NULL;
  } else if (!g_graph_cost_full_warned) {
    g_graph_cost_full_warned = 1;
    LOGGER(WARNING, "graph cost table full (%zu entries); newly-instantiated "
                    "graphs will not be throttled, nor their graph memory "
                    "checked, at cuGraphLaunch", g_graph_cost.count);
  }
  pthread_mutex_unlock(&g_graph_cost_lock);
  graph_side_free(side);
  free(kernels->nodes);
}

static void graph_own_held(const graph_side_t *side, graph_mem_t *mem);

/* mem and launch_dev may be NULL; outputs are left untouched when exec is not cached. */
static int graph_cost_lookup(CUgraphExec exec, int64_t *tokens, graph_mem_t *mem, int *launch_dev) {
  if (unlikely(!exec)) return 0;
  pthread_mutex_lock(&g_graph_cost_lock);
  const graph_cost_entry_t *e = (const graph_cost_entry_t *)slot_table_find(&g_graph_cost, (uintptr_t)exec, 0);
  if (e != NULL) {
    *tokens = e->tokens;
    if (launch_dev != NULL) *launch_dev = e->launch_dev;
    if (mem != NULL) {
      mem->n = e->mem_n;
      mem->side = e->side != NULL;
      if (e->mem_n == 1) {
        mem->d[0] = e->mem1;
      } else if (e->mem_n > 1) {
        memcpy(mem->d, e->mem_more, (size_t)e->mem_n * sizeof(mem->d[0]));
      }
      for (int i = 0; i < mem->n; i++) mem->d[i].own_held = 0;
      if (e->side != NULL && e->side->nkept > 0) graph_own_held(e->side, mem);
    }
  }
  pthread_mutex_unlock(&g_graph_cost_lock);
  return e != NULL;
}

static void graph_cost_forget(CUgraphExec exec) {
  if (unlikely(!exec)) return;
  pthread_mutex_lock(&g_graph_cost_lock);
  graph_cost_entry_t *e = (graph_cost_entry_t *)slot_table_find(&g_graph_cost, (uintptr_t)exec, 0);
  if (e != NULL) {
    free(e->mem_more);
    free(e->kernels.nodes);
    graph_side_free(e->side);
    slot_table_remove(&g_graph_cost, e);
  }
  pthread_mutex_unlock(&g_graph_cost_lock);
}

static int graph_cost_of_ctx(void *cell, void *arg) {
  graph_cost_entry_t *e = (graph_cost_entry_t *)cell;
  if (e->ctx != (CUcontext)arg) return 0;
  free(e->kernels.nodes);
  free(e->mem_more);
  graph_side_free(e->side);
  return 1;
}

/* A context going takes its execs with it, with no cuGraphExecDestroy for us to
 * see: without this, a process cycling contexts fills the table with dead execs. */
static void graph_cost_forget_ctx(CUcontext ctx) {
  if (ctx == NULL) return;
  pthread_mutex_lock(&g_graph_cost_lock);
  slot_table_retire_if(&g_graph_cost, graph_cost_of_ctx, ctx);
  pthread_mutex_unlock(&g_graph_cost_lock);
}

static void capture_graph_cost(CUgraphExec exec, CUgraph src_graph, int update) {
  if (unlikely(!exec || !src_graph)) return;
  int64_t total = 0;
  graph_mem_t mem;
  mem.n = 0;
  mem.side = 0;
  graph_side_t *side = NULL;
  graph_kernels_t kernels = {0};
  walk_graph_cost(src_graph, &total, &mem, &side, &kernels);
  /* An incomplete SM estimate keeps the historical one-token/GAP fallback only
   * when no kernel cost was established. Preserve any positive cost already
   * read before the estimate failed; replacing it with one token would make a
   * graph containing a known large kernel cheaper than the evidence supports.
   * The memory and side models are independent and remain usable either way. */
  if (kernels.incomplete && total == 0) total = 1;
  graph_cost_remember(exec, total, &mem, side, &kernels, src_graph, update);
}

CUresult cuGraphNodeSetEnabled(CUgraphExec exec, CUgraphNode node, unsigned int enabled) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphNodeSetEnabled, exec, node, enabled);
  if (ret != CUDA_SUCCESS || node == NULL) return ret;

  pthread_mutex_lock(&g_graph_cost_lock);
  graph_cost_entry_t *e = slot_table_find(&g_graph_cost, (uintptr_t)exec, 0);
  if (e != NULL && !e->kernels.incomplete) {
    for (size_t i = 0; i < e->kernels.count; i++) {
      graph_kernel_cost_t *kernel = &e->kernels.nodes[i];
      if (kernel->node == node) {
        kernel->disabled = !enabled;
        graph_kernel_recount(e);
        break;
      }
    }
  }
  pthread_mutex_unlock(&g_graph_cost_lock);
  return ret;
}

/* What of the graph pools this process cannot reuse, though they have it reserved
 * (drivers 580, 595; docs/library_graph_memory_accounting.md 6.15):
 *
 *   held     blocks a graph allocated and left allocated. They stay the process's after
 *            the exec, the graph and even the context are gone (a primary-context reset
 *            too), until cuMemFree / cuMemFreeAsync from any context, or a graph whose
 *            free node names them runs. Counted from a launch: an upload maps them, but
 *            the pool still lends them out.
 *   running  the pool memory of a graph on another stream that has not finished on the
 *            GPU: the driver lends it to nobody else, whether or not the host waited.
 *            One record per stream (a default stream per context, the per-thread one
 *            per context and thread), with the memory of every device the graph uses,
 *            claimed at the launch's admission. While a device has seen graphs
 *            launched on one stream only, nothing more is done (the usual case pays no
 *            event); from the second stream on, an event of the stream's context goes
 *            behind each launch. What ran before that counts as finished: a little
 *            short at that one moment, never asked of the application's stream. A
 *            synchronize of the stream or its context settles what it waited for.
 *            Nothing of it is done while any capture is open in the process --
 *            querying an event then breaks another thread's global capture (901,
 *            driver 595); recording one is left out with it.
 *
 * Without these a launch was checked against the pool's whole reservation, and a
 * process could keep adding to it: launch a graph that leaves its block allocated, and
 * the next one sees the reservation already big enough. */
typedef struct {
  slot_header_t h;   /* the block's address */
  int dev;
  size_t bytes;
} graph_held_t;
static slot_table_t g_graph_held = SLOT_TABLE_INIT(graph_held_t, 64, 1u << 20);
static size_t g_graph_held_bytes[MAX_DEVICE_COUNT];
static size_t g_graph_held_count;   /* also read without the lock, by the free hooks */

/* One record per stream, keyed as graph_stream_key() says. Records are kept while their
 * graph may run; past GRAPH_RUNNING_KEEP of them, an idle one is recycled for a new stream
 * rather than the table growing, but one still running is never dropped. */
#define GRAPH_RUNNING_KEEP 64
typedef struct {
  slot_header_t h;     /* the stream: see graph_stream_key() */
  CUcontext ctx;       /* the event's; without one, the context current at the last launch */
  CUevent ev;
  CUgraphExec exec;    /* the last launched, whose own memory it does not count against */
  uint64_t seq;        /* claim order */
  uint64_t submitted;  /* when its last launch returned, for the synchronize hooks */
  int active;          /* GRAPH_RUN_* */
  size_t need[MAX_DEVICE_COUNT];   /* pool memory in use, per device, until the event completes */
} graph_running_t;
#define GRAPH_RUN_DONE 0       /* nothing of it running, or not known to be */
#define GRAPH_RUN_EVENT 1      /* an event behind its last launch */
#define GRAPH_RUN_NO_EVENT 2   /* no event: its devices have seen one stream only so far */
#define GRAPH_RUN_PENDING 3    /* claimed, its launch or its event under way: counts as running */
static slot_table_t g_graph_running = SLOT_TABLE_INIT(graph_running_t, 32, 1u << 16);
static size_t g_graph_running_count;   /* also read without the lock, by the synchronize hooks */
static uint64_t g_graph_running_seq;
static uint64_t g_graph_submitted;     /* read without the lock before a synchronize */
/* Per device: the stream of the last launch, and whether another one was ever seen. */
static struct {
  uintptr_t key, key2;
  int seen, several;
} g_graph_streams[MAX_DEVICE_COUNT];
/* Taken alone, inside g_graph_cost_lock or inside g_capture_gate (read), never the other
 * way round. The only driver call made under it is cuEventQuery, which returns at once;
 * cuEventRecord / Create / Destroy can wait on another thread's enqueue (see
 * g_capture_gate), so they are made off it. */
static pthread_mutex_t g_graph_use_lock = PTHREAD_MUTEX_INITIALIZER;
/* Read around destroying a record's event off g_graph_use_lock, written around
 * forgetting a context's records: an event is destroyed only while its context is known
 * alive. A destroy can wait on another thread's enqueue; read, it holds off no other
 * destroy, so a launch giving an event back never waits for an unrelated one, only a
 * context being destroyed does. Taken before g_graph_use_lock. */
static pthread_rwlock_t g_graph_ev_lock = PTHREAD_RWLOCK_INITIALIZER;
/* Bumped whenever a context's records are forgotten, under both locks. */
static uint64_t g_graph_ctx_gen;
/* Numbers threads for their per-thread default stream. Never reused, unlike thread ids,
 * so a thread that exits leaves a record no new thread can be taken for. */
static uint64_t g_graph_threads;
static __thread uint64_t t_graph_thread;

/* Which stream a launch goes to, as a record key. A named stream is its handle. The
 * legacy default stream is one per context, and the per-thread one one per context and
 * thread: those go by the context current at the call, which is theirs by definition,
 * and key2 tells them apart from a handle (1 legacy, 2 and up a thread). */
typedef struct {
  uintptr_t key, key2;
} graph_skey_t;

static void graph_stream_key(CUstream stream, int ptsz, CUcontext ctx, graph_skey_t *k) {
  if (stream == CU_STREAM_PER_THREAD || (stream == NULL && ptsz)) {
    if (t_graph_thread == 0) t_graph_thread = __atomic_add_fetch(&g_graph_threads, 1, __ATOMIC_RELAXED);
    k->key = (uintptr_t)ctx;
    k->key2 = (uintptr_t)(t_graph_thread + 1);
  } else if (stream == NULL || stream == CU_STREAM_LEGACY) {
    k->key = (uintptr_t)ctx;
    k->key2 = 1;
  } else {
    k->key = (uintptr_t)stream;
    k->key2 = 0;
  }
}

/* A default stream's key without a context is no key: such a launch is not tracked. */
static int graph_skey_valid(const graph_skey_t *k) { return k->key != 0; }

/* A launch's claim on its stream's record, taken at its admission, before the driver maps
 * anything: from then on other launches count it as running (docs 6.17). */
typedef struct {
  int claimed;
  int created;             /* the record is new: a launch that does not happen removes it */
  int several;             /* an event goes behind the launch */
  CUcontext ctx;           /* current at the launch */
  graph_skey_t k;
  graph_running_t saved;   /* the record as it was, for a launch that does not happen */
  uint64_t seq, gen;
  CUevent ev;              /* the record's event, taken out to record */
  CUcontext ev_ctx;        /* its context */
  CUevent dropped;         /* a recycled record's event of another context, to destroy */
} graph_run_ticket_t;

static void graph_held_drop_locked(graph_held_t *e) {
  size_t *b = &g_graph_held_bytes[e->dev];
  *b = *b > e->bytes ? *b - e->bytes : 0;
}

static void graph_held_add_locked(CUdeviceptr dptr, int dev, size_t bytes) {
  if (dev < 0 || dev >= MAX_DEVICE_COUNT || dptr == 0) return;
  int created;
  graph_held_t *e = (graph_held_t *)slot_table_insert(&g_graph_held, (uintptr_t)dptr, 0, &created);
  if (e == NULL) return;   /* out of memory: counted short, NVML has it */
  if (!created) graph_held_drop_locked(e);
  e->dev = dev;
  e->bytes = bytes;
  g_graph_held_bytes[dev] = graph_pool_add_sat(g_graph_held_bytes[dev], bytes);
  __atomic_store_n(&g_graph_held_count, g_graph_held.count, __ATOMIC_RELAXED);
}

static void graph_held_remove_locked(CUdeviceptr dptr) {
  graph_held_t *e = (graph_held_t *)slot_table_find(&g_graph_held, (uintptr_t)dptr, 0);
  if (e == NULL) return;
  graph_held_drop_locked(e);
  slot_table_remove(&g_graph_held, e);
  __atomic_store_n(&g_graph_held_count, g_graph_held.count, __ATOMIC_RELAXED);
}

/* Of the blocks side's graph keeps, those held now, per device of mem. Called with
 * g_graph_cost_lock held. */
static void graph_own_held(const graph_side_t *side, graph_mem_t *mem) {
  pthread_mutex_lock(&g_graph_use_lock);
  for (size_t k = 0; k < side->nkept; k++) {
    const graph_held_t *h =
        (const graph_held_t *)slot_table_find(&g_graph_held, (uintptr_t)side->kept[k].dptr, 0);
    if (h == NULL) continue;
    for (int i = 0; i < mem->n; i++) {
      if (mem->d[i].dev == h->dev) mem->d[i].own_held = graph_pool_add_sat(mem->d[i].own_held, h->bytes);
    }
  }
  pthread_mutex_unlock(&g_graph_use_lock);
}

/* Held blocks on dev, which no allocation in a graph can take. */
static size_t graph_held_on(int dev) {
  if (dev < 0 || dev >= MAX_DEVICE_COUNT) return 0;
  pthread_mutex_lock(&g_graph_use_lock);
  size_t held = g_graph_held_bytes[dev];
  pthread_mutex_unlock(&g_graph_use_lock);
  return held;
}

/* A block freed outside any graph. Free calls pay a relaxed load when nothing is held. */
static void graph_held_release(CUdeviceptr dptr) {
  if (likely(__atomic_load_n(&g_graph_held_count, __ATOMIC_RELAXED) == 0)) return;
  pthread_mutex_lock(&g_graph_use_lock);
  graph_held_remove_locked(dptr);
  pthread_mutex_unlock(&g_graph_use_lock);
}

static void graph_event_destroy(CUevent ev, uint64_t gen);

static void graph_running_count_locked(void) {
  __atomic_store_n(&g_graph_running_count, g_graph_running.count, __ATOMIC_RELAXED);
}

/* A record of ctx: its event is ctx's, or its key is one of ctx's default streams. */
static int graph_running_of_ctx(void *cell, void *arg) {
  const graph_running_t *r = (const graph_running_t *)cell;
  return r->ctx == (CUcontext)arg || (r->h.key2 != 0 && r->h.key == (uintptr_t)arg);
}

/* The context's events went with it: forgotten, not destroyed. Its held blocks did not. */
static void graph_use_forget_ctx(CUcontext ctx) {
  if (ctx == NULL) return;
  pthread_rwlock_wrlock(&g_graph_ev_lock);
  pthread_mutex_lock(&g_graph_use_lock);
  slot_table_retire_if(&g_graph_running, graph_running_of_ctx, ctx);
  graph_running_count_locked();
  g_graph_ctx_gen++;
  pthread_mutex_unlock(&g_graph_use_lock);
  pthread_rwlock_unlock(&g_graph_ev_lock);
}

/* A stream gone: its record must not be matched by a new stream at the same address.
 * Its event is destroyed, off the lock: still of a live context, since the stream's
 * context outlived it. A launch still claiming the record finds it gone. */
static void graph_use_forget_stream(CUstream stream) {
  CUevent ev = NULL;
  uint64_t gen;
  pthread_mutex_lock(&g_graph_use_lock);
  graph_running_t *r = (graph_running_t *)slot_table_find(&g_graph_running, (uintptr_t)stream, 0);
  if (r != NULL) {
    ev = r->ev;
    slot_table_remove(&g_graph_running, r);
    graph_running_count_locked();
  }
  gen = g_graph_ctx_gen;
  pthread_mutex_unlock(&g_graph_use_lock);
  graph_event_destroy(ev, gen);
}

static void graph_use_forget_exec(CUgraphExec exec) {
  pthread_mutex_lock(&g_graph_use_lock);
  for (size_t i = 0; i < g_graph_running.capacity; i++) {
    graph_running_t *r = (graph_running_t *)slot_table_cell(&g_graph_running, i);
    if (r->h.key != 0 && r->exec == exec) r->exec = NULL;
  }
  pthread_mutex_unlock(&g_graph_use_lock);
}

/* Nothing of it is valid in a child, and the lock may have been held at fork. */
static void graph_use_reset_after_fork(void) {
  slot_table_abandon(&g_graph_held);
  memset(g_graph_held_bytes, 0, sizeof(g_graph_held_bytes));
  slot_table_abandon(&g_graph_running);
  memset(g_graph_streams, 0, sizeof(g_graph_streams));
  g_graph_held_count = 0;
  g_graph_running_count = 0;
  pthread_mutex_init(&g_graph_use_lock, NULL);
  pthread_rwlock_init(&g_graph_ev_lock, NULL);
}

/* cuEventQuery with this thread switched to RELAXED around it, for while a capture is
 * open: under its default mode the query breaks another thread's GLOBAL capture (and
 * this thread's own), switched it does not, and the switch back restores the rule
 * (driver 550, docs 6.20). Only the query: RELAXED does not stop a call blocking, nor a
 * record landing in a capture. CUDA_ERROR_NOT_SUPPORTED when it cannot switch. */
static CUresult graph_event_query_relaxed(CUevent ev) {
  CUstreamCaptureMode mode = CU_STREAM_CAPTURE_MODE_RELAXED;
  if (CUDA_INTERNAL_CALL(cuda_library_entry, cuThreadExchangeStreamCaptureMode, &mode) != CUDA_SUCCESS) {
    return CUDA_ERROR_NOT_SUPPORTED;
  }
  CUresult q = CUDA_INTERNAL_CALL(cuda_library_entry, cuEventQuery, ev);
  CUDA_INTERNAL_CALL(cuda_library_entry, cuThreadExchangeStreamCaptureMode, &mode);
  return q;
}

/* 1 while the record's last launch has not finished on the GPU. With a capture open
 * (quiet), queried switched to RELAXED; an answer other than done or not ready then
 * counts it finished for now and leaves the record as it is, as before the switch. */
static int graph_running_busy_locked(graph_running_t *r, int quiet) {
  if (r->active == GRAPH_RUN_PENDING) return 1;
  if (r->active != GRAPH_RUN_EVENT) return 0;
  CUresult q = quiet ? graph_event_query_relaxed(r->ev)
                     : CUDA_INTERNAL_CALL(cuda_library_entry, cuEventQuery, r->ev);
  if (q == CUDA_ERROR_NOT_READY) return 1;
  if (quiet && q != CUDA_SUCCESS) return 0;
  r->active = GRAPH_RUN_DONE;
  if (q != CUDA_SUCCESS) r->ev = NULL;   /* not ours to destroy any more */
  return 0;
}

/* A launch on stream k: from a device's second stream on, the launches get events. */
static void graph_streams_note_locked(int dev, const graph_skey_t *k) {
  if (dev < 0 || dev >= MAX_DEVICE_COUNT) return;
  if (g_graph_streams[dev].seen && !g_graph_streams[dev].several &&
      (g_graph_streams[dev].key != k->key || g_graph_streams[dev].key2 != k->key2)) {
    g_graph_streams[dev].several = 1;
    /* What ran before counts as finished: see the comment above graph_held_t. */
    for (size_t i = 0; i < g_graph_running.capacity; i++) {
      graph_running_t *r = (graph_running_t *)slot_table_cell(&g_graph_running, i);
      if (r->h.key != 0 && r->active == GRAPH_RUN_NO_EVENT && r->need[dev] != 0) r->active = GRAPH_RUN_DONE;
    }
  }
  g_graph_streams[dev].seen = 1;
  g_graph_streams[dev].key = k->key;
  g_graph_streams[dev].key2 = k->key2;
}

/* The record a launch goes to: its stream's, or a new one -- taking the place of an
 * idle record once GRAPH_RUNNING_KEEP are kept, and its event if that is of ctx, the
 * current context. One of another context goes to *dropped, to be destroyed off the
 * locks: that context may be destroyed by another thread meanwhile, and the handle of
 * an event recorded then could already be a new one of the application's. NULL if the
 * table can hold no more (the launch then goes untracked). Called with the gate (read)
 * and g_graph_use_lock held. */
static graph_running_t *graph_running_slot_locked(const graph_skey_t *k, CUcontext ctx, int *created,
                                                  CUevent *dropped) {
  graph_running_t *r = (graph_running_t *)slot_table_find(&g_graph_running, k->key, k->key2);
  *created = 0;
  if (r != NULL) return r;
  CUevent ev = NULL;
  CUcontext ev_ctx = NULL;
  if (g_graph_running.count >= GRAPH_RUNNING_KEEP) {
    for (size_t i = 0; i < g_graph_running.capacity; i++) {
      graph_running_t *idle = (graph_running_t *)slot_table_cell(&g_graph_running, i);
      if (idle->h.key == 0 || idle->active == GRAPH_RUN_PENDING || graph_running_busy_locked(idle, 0)) continue;
      ev = idle->ev;
      ev_ctx = idle->ctx;
      slot_table_remove(&g_graph_running, idle);
      break;
    }
  }
  /* After a removal the insert always finds room: NULL means nothing was removed. */
  r = (graph_running_t *)slot_table_insert(&g_graph_running, k->key, k->key2, created);
  if (r == NULL) return NULL;
  memset((char *)r + sizeof(r->h), 0, sizeof(*r) - sizeof(r->h));
  if (ev != NULL && ev_ctx != ctx) {
    *dropped = ev;
  } else {
    r->ev = ev;
    r->ctx = ev_ctx;
  }
  graph_running_count_locked();
  return r;
}

/* Marks the record of a launch on stream k of a graph using mem's pool memory, with
 * t->ctx current: pending (counted as running) once one of its devices has seen several
 * streams, its event taken out to be recorded off the locks; otherwise no event, as
 * before. Called with the gate (read) and g_graph_use_lock held, no capture open. */
static void graph_running_claim_locked(const graph_mem_t *mem, const graph_skey_t *k,
                                       CUgraphExec exec, graph_run_ticket_t *t) {
  int created;
  t->dropped = NULL;
  graph_running_t *r = graph_running_slot_locked(k, t->ctx, &created, &t->dropped);
  if (r == NULL) return;
  t->k = *k;
  t->created = created;
  t->saved = *r;
  t->ev = NULL;
  t->ev_ctx = NULL;
  t->gen = g_graph_ctx_gen;
  /* On one stream the driver reuses what the earlier launches use: the larger counts,
   * until a look from another stream finds them done, or the stream is synchronized. */
  if (!r->active) memset(r->need, 0, sizeof(r->need));
  int several = 0;
  for (int i = 0; i < mem->n; i++) {
    int dev = mem->d[i].dev;
    size_t need = mem->d[i].need > mem->d[i].kept ? mem->d[i].need - mem->d[i].kept : 0;
    if (dev < 0 || dev >= MAX_DEVICE_COUNT || need == 0) continue;
    if (r->need[dev] < need) r->need[dev] = need;
    graph_streams_note_locked(dev, k);
    several |= g_graph_streams[dev].several;
  }
  r->exec = exec;
  r->seq = ++g_graph_running_seq;
  t->seq = r->seq;
  t->several = several;
  t->claimed = 1;
  if (!several) {
    if (r->ev == NULL || r->ctx == t->ctx) r->ctx = t->ctx;   /* an event stays with its own */
    r->active = GRAPH_RUN_NO_EVENT;
    return;
  }
  /* The event leaves the record while it is recorded, so nothing else queries or
   * destroys it. Whose context it is, recording it tells. */
  t->ev = r->ev;
  t->ev_ctx = r->ctx;
  r->ev = NULL;
  if (t->ev == NULL) r->ctx = t->ctx;
  r->active = GRAPH_RUN_PENDING;
}

/* Destroys ev, of a context alive when gen was read, unless one has gone since: then it
 * may have been this one, and its events went with it. Off g_graph_use_lock. */
static void graph_event_destroy(CUevent ev, uint64_t gen) {
  if (ev == NULL) return;
  pthread_rwlock_rdlock(&g_graph_ev_lock);
  if (g_graph_ctx_gen == gen) {
    if (CUDA_FIND_ENTRY(cuda_library_entry, cuEventDestroy_v2)) {
      CUDA_INTERNAL_CALL(cuda_library_entry, cuEventDestroy_v2, ev);
    } else {
      CUDA_INTERNAL_CALL(cuda_library_entry, cuEventDestroy, ev);
    }
  }
  pthread_rwlock_unlock(&g_graph_ev_lock);
}

static CUresult graph_event_record(CUevent ev, CUstream stream, int ptsz) {
  return ptsz ? CUDA_INTERNAL_CALL(cuda_library_entry, cuEventRecord_ptsz, ev, stream)
              : CUDA_INTERNAL_CALL(cuda_library_entry, cuEventRecord, ev, stream);
}

/* An event of ctx, made with ctx pushed if it is not the current one. */
static CUevent graph_event_create(CUcontext ctx, CUcontext current) {
  CUevent ev = NULL;
  CUcontext popped = NULL;
  if (ctx == NULL || (ctx != current && _cuCtxPushCurrent(ctx) != CUDA_SUCCESS)) return NULL;
  if (CUDA_INTERNAL_CALL(cuda_library_entry, cuEventCreate, &ev, CU_EVENT_DISABLE_TIMING) != CUDA_SUCCESS) {
    ev = NULL;
  }
  if (ctx != current) _cuCtxPopCurrent(&popped);
  return ev;
}

/* After the launch went through: the event is recorded off the locks, then put back,
 * unless another launch took the record meanwhile. An event that does not take (none
 * yet, or of another context than the stream's) is replaced by one of the stream's
 * context, which may not be the current one. */
static void graph_running_finish(graph_run_ticket_t *t, CUstream stream, int ptsz) {
  if (t == NULL || !t->claimed) return;
  t->claimed = 0;
  graph_event_destroy(t->dropped, t->gen);
  if (!t->several) return;
  CUevent ev = t->ev;
  CUcontext ev_ctx = t->ev_ctx;
  int recorded = ev != NULL && graph_event_record(ev, stream, ptsz) == CUDA_SUCCESS;
  if (!recorded) {
    graph_event_destroy(ev, t->gen);
    /* A default stream is the current context's; a named one says whose it is. */
    ev_ctx = t->k.key2 != 0 ? t->ctx : stream_context(stream, ptsz);
    ev = graph_event_create(ev_ctx, t->ctx);
    recorded = ev != NULL && graph_event_record(ev, stream, ptsz) == CUDA_SUCCESS;
  }
  pthread_mutex_lock(&g_graph_use_lock);
  graph_running_t *r = (graph_running_t *)slot_table_find(&g_graph_running, t->k.key, t->k.key2);
  if (r != NULL && r->seq == t->seq && r->active == GRAPH_RUN_PENDING) {
    r->ev = ev;
    if (ev != NULL) r->ctx = ev_ctx;
    r->active = recorded ? GRAPH_RUN_EVENT : GRAPH_RUN_DONE;
    /* Release: a synchronize that reads this count began after the launch returned. */
    r->submitted = __atomic_add_fetch(&g_graph_submitted, 1, __ATOMIC_RELEASE);
    ev = NULL;
  }
  pthread_mutex_unlock(&g_graph_use_lock);
  graph_event_destroy(ev, t->gen);   /* the record went to another launch meanwhile */
}

/* The launch did not happen (refused, or the driver failed it): the record goes back to
 * what it was, or away if the claim made it, unless another launch took it meanwhile. */
static void graph_running_cancel(graph_run_ticket_t *t) {
  if (t == NULL || !t->claimed) return;
  t->claimed = 0;
  graph_event_destroy(t->dropped, t->gen);
  CUevent ev = t->ev, dropped = NULL;
  pthread_mutex_lock(&g_graph_use_lock);
  graph_running_t *r = (graph_running_t *)slot_table_find(&g_graph_running, t->k.key, t->k.key2);
  if (r != NULL && r->seq == t->seq) {
    if (t->created) {
      dropped = r->ev;   /* an idle record's, taken over */
      slot_table_remove(&g_graph_running, r);
      graph_running_count_locked();
    } else {
      *r = t->saved;     /* its event, taken out, goes back with it */
      ev = NULL;
      /* Claimed over another launch still under way on the stream, which may have found
       * the record taken and dropped its event already: nothing would settle a pending
       * record again. Not counted, rather than counted for good. */
      if (r->active == GRAPH_RUN_PENDING) r->active = GRAPH_RUN_DONE;
    }
  }
  pthread_mutex_unlock(&g_graph_use_lock);
  graph_event_destroy(ev, t->gen);
  graph_event_destroy(dropped, t->gen);
}

/* The part of reserved this process could reuse for exec launched on stream k. With t,
 * the launch's record is claimed in the same hold, so that a launch admitted after this
 * one counts it, from before the driver maps anything. */
static size_t graph_pool_available(int dev, size_t reserved, const graph_skey_t *k,
                                   CUgraphExec exec, size_t own_held, graph_run_ticket_t *t,
                                   const graph_mem_t *mem) {
  size_t unavailable = 0;
  pthread_rwlock_rdlock(&g_capture_gate);
  int quiet = capture_reg_any();   /* a capture open: queries only switched, no records */
  pthread_mutex_lock(&g_graph_use_lock);
  if (dev >= 0 && dev < MAX_DEVICE_COUNT) {
    size_t held = g_graph_held_bytes[dev];
    unavailable = held > own_held ? held - own_held : 0;
    if (!quiet && graph_skey_valid(k)) graph_streams_note_locked(dev, k);
  }
  /* With a capture open the launches already running still count, queried switched to
   * RELAXED; nothing new is noted or claimed, which would take event records. */
  for (size_t i = 0; i < g_graph_running.capacity && dev >= 0 && dev < MAX_DEVICE_COUNT; i++) {
    graph_running_t *r = (graph_running_t *)slot_table_cell(&g_graph_running, i);
    if (r->h.key == 0 || !r->active || r->need[dev] == 0) continue;
    if ((r->h.key == k->key && r->h.key2 == k->key2) || (exec != NULL && r->exec == exec)) continue;
    if (graph_running_busy_locked(r, quiet)) unavailable = graph_pool_add_sat(unavailable, r->need[dev]);
  }
  if (t != NULL && !t->claimed && !quiet) graph_running_claim_locked(mem, k, exec, t);
  pthread_mutex_unlock(&g_graph_use_lock);
  pthread_rwlock_unlock(&g_capture_gate);
  return reserved > unavailable ? reserved - unavailable : 0;
}

/* The part of dev's pool no graph is using or holding: what a trim could give back. No
 * stream is the asker's own, so every running launch counts. */
static size_t graph_pool_idle(int dev, size_t reserved) {
  const graph_skey_t none = {0, 0};
  return graph_pool_available(dev, reserved, &none, NULL, 0, NULL, NULL);
}

/* After a launch on stream k of a graph using mem's pool memory, with ctx current, that
 * claimed nothing at its admission (its devices' limits off, or a capture open then). */
static void graph_running_note(const graph_mem_t *mem, const graph_skey_t *k, CUstream stream, int ptsz,
                               CUgraphExec exec, CUcontext ctx) {
  graph_run_ticket_t t;
  t.claimed = 0;
  t.ctx = ctx;
  pthread_rwlock_rdlock(&g_capture_gate);
  if (capture_reg_any()) {   /* the slot search queries events: see g_capture_gate */
    pthread_rwlock_unlock(&g_capture_gate);
    return;
  }
  pthread_mutex_lock(&g_graph_use_lock);
  graph_running_claim_locked(mem, k, exec, &t);
  pthread_mutex_unlock(&g_graph_use_lock);
  pthread_rwlock_unlock(&g_capture_gate);
  graph_running_finish(&t, stream, ptsz);
}

/* Whether a launch of a graph using mem is tracked as running at all: some of its pool
 * memory is not left allocated for good. */
static int graph_mem_runs(const graph_mem_t *mem) {
  for (int i = 0; i < mem->n; i++) {
    if (mem->d[i].need > mem->d[i].kept) return 1;
  }
  return 0;
}

/* After a successful launch of an exec with alloc nodes or frees from elsewhere. A launch
 * into a capture is refused by the driver (900, drivers 580 and 595); should one ever
 * succeed, it maps nothing now, so nothing is recorded. */
static void graph_launched(CUgraphExec exec, const graph_mem_t *mem, CUstream stream, int ptsz,
                           graph_run_ticket_t *t) {
  if (stream_is_capturing(stream, ptsz)) {
    graph_running_cancel(t);
    return;
  }
  if (mem->side) {
    pthread_mutex_lock(&g_graph_cost_lock);
    graph_cost_entry_t *e = (graph_cost_entry_t *)slot_table_find(&g_graph_cost, (uintptr_t)exec, 0);
    if (e != NULL && e->side != NULL) {
      pthread_mutex_lock(&g_graph_use_lock);
      for (size_t i = 0; i < e->side->nforeign; i++) graph_held_remove_locked(e->side->foreign[i]);
      for (size_t i = 0; i < e->side->nkept; i++) {
        graph_held_add_locked(e->side->kept[i].dptr, e->side->kept[i].dev, e->side->kept[i].bytes);
      }
      pthread_mutex_unlock(&g_graph_use_lock);
    }
    pthread_mutex_unlock(&g_graph_cost_lock);
  }
  if (t == NULL) return;
  if (t->claimed) {
    graph_running_finish(t, stream, ptsz);
  } else {
    graph_running_note(mem, &t->k, stream, ptsz, exec, t->ctx);
  }
}

/* Graph-memory admission (window B).
 *
 * A graph's alloc nodes are mapped from the device's graph pool inside
 * cuGraphUpload / cuGraphLaunch -- when the call returns NVML already reports
 * them, even with the stream parked so the graph has not run (RTX 3080, driver
 * 595); never at the node or at instantiate. Nothing is charged ahead of that:
 * graphs reuse the pool, so N captured graphs each needing X map about X in
 * total when replayed in sequence, and holding a charge per graph until its
 * first launch would refuse a vLLM-style capture of dozens of graphs.
 *
 * So the check happens at the mapping itself, on each device the allocations
 * reside on (their pool location, not the current context), like cuMemAlloc.
 * The pool grows by about need - available: need is what the graph's allocations take
 * with their reuse (include/graph_pool_sim.h, dependencies included), available what
 * of CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT the process can reuse -- not blocks graphs
 * left allocated, nor the memory of graphs still running on other streams (see
 * graph_pool_available). Where the model is unsure it errs low, on purpose: NVML counts
 * the overshoot once mapped, while over-estimating refuses a graph that fits.
 *
 * The pool is queried on every upload/launch (~10 ns, RTX 2080 Ti) rather than
 * trusting an earlier one: besides cuDeviceGraphMemTrim, the driver itself
 * hands idle pool pages back when a cuMemAlloc outgrows the free device
 * memory, without any notification, and the next launch maps them again.
 * A steady-state replay estimates zero growth and takes no lock. Devices whose
 * memory limit is off return before the query (the flag is read per call, so
 * a limit switched on by a config update applies from the next launch).
 *
 * At most ONE device lock is held at any time, so no lock order exists to get
 * wrong and no deadlock is possible:
 *  - a single-device graph (the usual case) keeps the lock of a positive check
 *    across the upload/launch, so a concurrent allocator sees the mapping in
 *    NVML -- the cuMemAlloc pattern;
 *  - a graph allocating on several devices checks them one by one, releasing
 *    each lock right after its check. Another process may then allocate on a
 *    checked device before the launch maps it (a known boundary, narrow: only
 *    the first mapping of a multi-device graph). */

/* One device: CUDA_SUCCESS may return with lock held. On
 * CUDA_ERROR_OUT_OF_MEMORY the lock is released. exec relaunched with its blocks still held
 * gets them back first (AUTO_FREE_ON_LAUNCH; otherwise the driver refuses it). With t,
 * the launch's record is claimed with the check (see graph_pool_available), and given
 * back if refused. */
static CUresult graph_mem_admit_dev(const graph_mem_dev_t *d, const graph_mem_t *mem, const graph_skey_t *k,
                                    CUgraphExec exec, gpu_device_lock_t *lock, graph_run_ticket_t *t) {
  if (d->need == 0) return CUDA_SUCCESS;
  int host_index = get_host_device_index_by_cuda_device((CUdevice)d->dev);
  if (!get_device_flag(host_index, memory_limit)) return CUDA_SUCCESS;
  cuuint64_t reserved = 0;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGetGraphMemAttribute, (CUdevice)d->dev,
                          CU_GRAPH_MEM_ATTR_RESERVED_MEM_CURRENT, &reserved) != CUDA_SUCCESS) {
    reserved = 0;   /* unknown: assume the whole need is new */
  }
  size_t available = graph_pool_available(d->dev, (size_t)reserved, k, exec, d->own_held, t, mem);
  size_t growth = d->need > available ? d->need - available : 0;
  if (growth == 0) return CUDA_SUCCESS;
  if (prepare_allocation((CUdevice)d->dev, growth, 0, 3, NULL, 0, &host_index, lock, NULL, 0) == MEMORY_PATH_OOM) {
    graph_running_cancel(t);
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    LOGGER(VERBOSE, "graph upload/launch refused: device %d pool would grow by %zu bytes",
           d->dev, growth);
    unlock_gpu_device(lock);
    return CUDA_ERROR_OUT_OF_MEMORY;
  }
  return CUDA_SUCCESS;
}

/* Only a successful single-device admission can return with lock held.
 * On CUDA_ERROR_OUT_OF_MEMORY the claim is also released.
 * t (a launch's, or NULL) claims the stream's record at the first device checked, with
 * the pool memory of every device the graph uses. */
static CUresult graph_mem_admit(const graph_mem_t *mem, const graph_skey_t *k, CUgraphExec exec,
                                gpu_device_lock_t *lock, graph_run_ticket_t *t) {
  if (likely(mem->n == 0)) return CUDA_SUCCESS;
  if (likely(mem->n == 1)) return graph_mem_admit_dev(&mem->d[0], mem, k, exec, lock, t);
  for (int i = 0; i < mem->n; i++) {
    gpu_device_lock_t device_lock = GPU_DEVICE_LOCK_INITIALIZER;
    CUresult r = graph_mem_admit_dev(&mem->d[i], mem, k, exec, &device_lock, t);
    unlock_gpu_device(&device_lock);   /* released at once: never two locks held */
    if (r != CUDA_SUCCESS) {
      graph_running_cancel(t);   /* a later device refused: the claim goes */
      return r;
    }
  }
  return CUDA_SUCCESS;
}

/* The stream key of an upload or launch on stream (see graph_stream_key()); the context
 * is asked for only for a default stream. */
static void graph_skey_of(CUstream stream, int ptsz, graph_skey_t *k) {
  CUcontext ctx = NULL;
  int named = !(stream == NULL || stream == CU_STREAM_PER_THREAD || stream == CU_STREAM_LEGACY);
  if (!named && CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &ctx) != CUDA_SUCCESS) ctx = NULL;
  graph_stream_key(stream, ptsz, ctx, k);
}

/* The ticket a launch claims its stream's record with, or NULL when it is not tracked as
 * running: no pool memory of it is given back, or no context is current. */
static graph_run_ticket_t *graph_run_ticket(graph_run_ticket_t *t, const graph_mem_t *mem,
                                            CUstream stream, int ptsz) {
  t->claimed = 0;
  t->ctx = NULL;
  memset(&t->k, 0, sizeof(t->k));
  if (!graph_mem_runs(mem)) return NULL;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &t->ctx) != CUDA_SUCCESS || t->ctx == NULL) {
    return NULL;
  }
  graph_stream_key(stream, ptsz, t->ctx, &t->k);
  return t;
}

/* cuGraphInstantiate and cuGraphInstantiate_v2 share an identical body:
 * dispatch via the internal _cuGraphInstantiate helper in cuda_originals.c
 * (which already does the "_v2 preferred, fall back to v1" probe), then
 * capture the graph cost on success. We keep two distinct exported symbols
 * because the dynamic linker treats them as separate dlsym targets -- a
 * framework calling either name has to be intercepted on the right symbol. */
extern CUresult _cuGraphInstantiate(CUgraphExec *phGraphExec, CUgraph hGraph,
                                    CUgraphNode *phErrorNode, char *logBuffer,
                                    size_t bufferSize);

/* A conditional node's body graphs are created by the driver inside
 * cuGraphAddNode and returned through nodeParams->conditional.phGraph_out.
 * Stack growth from kernels inside those bodies happens at instantiation, so
 * admission has to follow the body graphs. The handle array is driver-owned
 * and valid only for the node's lifetime: copy it on creation and drop the
 * record whenever the node, its graph/context, or the fork ends it. A
 * conditional node whose record is missing is refused at instantiate, never
 * admitted without checking. */
typedef struct {
  slot_header_t h;        /* conditional node handle */
  CUgraph owner;          /* graph that owns the node */
  CUcontext ctx;          /* context the conditional node runs on */
  CUgraph *bodies;        /* copy of phGraph_out, size entries */
  unsigned int size;
} graph_cond_entry_t;

static slot_table_t g_graph_cond = SLOT_TABLE_INIT(graph_cond_entry_t, 1024, 1u << 20);
static pthread_mutex_t g_graph_cond_lock = PTHREAD_MUTEX_INITIALIZER;

static int graph_cond_copy_bodies(CUgraphNode node, CUgraph **bodies, unsigned int *count) {
  if (bodies == NULL || count == NULL) return 0;
  *bodies = NULL;
  *count = 0;
  pthread_mutex_lock(&g_graph_cond_lock);
  const graph_cond_entry_t *entry =
      (const graph_cond_entry_t *)slot_table_find(&g_graph_cond, (uintptr_t)node, 0);
  if (entry != NULL && entry->bodies != NULL && entry->size > 0 &&
      (size_t)entry->size <= SIZE_MAX / sizeof(**bodies)) {
    CUgraph *copy = malloc((size_t)entry->size * sizeof(*copy));
    if (copy != NULL) {
      memcpy(copy, entry->bodies, (size_t)entry->size * sizeof(*copy));
      *bodies = copy;
      *count = entry->size;
    }
  }
  pthread_mutex_unlock(&g_graph_cond_lock);
  return *bodies != NULL;
}

/* Called from child_after_fork, like graph_cost_after_fork(). */
static void graph_cond_after_fork(void) {
  pthread_mutex_init(&g_graph_cond_lock, NULL);
  slot_table_abandon(&g_graph_cond);
}

static void graph_cond_store(CUgraph owner, CUgraphNode node, CUgraphNodeParams *params,
                             unsigned int size) {
  if (owner == NULL || node == NULL || params == NULL) return;
  CUgraph *bodies = params->conditional.phGraph_out;
  if (bodies == NULL || size == 0 || (size_t)size > SIZE_MAX / sizeof(*bodies)) {
    LOGGER(WARNING, "conditional node has no usable body graph list; instantiate will refuse it");
    return;
  }
  CUgraph *copy = malloc((size_t)size * sizeof(*copy));
  if (copy == NULL) {
    LOGGER(WARNING, "out of memory: conditional body graphs are not tracked; "
                    "instantiate will refuse the node");
    return;
  }
  memcpy(copy, bodies, (size_t)size * sizeof(*copy));
  CUcontext ctx = params->conditional.ctx;
  if (ctx == NULL &&
      CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &ctx) != CUDA_SUCCESS) {
    ctx = NULL;
  }
  pthread_mutex_lock(&g_graph_cond_lock);
  int created = 0;
  graph_cond_entry_t *e = (graph_cond_entry_t *)slot_table_insert(&g_graph_cond, (uintptr_t)node, 0, &created);
  if (e == NULL) {
    pthread_mutex_unlock(&g_graph_cond_lock);
    free(copy);
    LOGGER(WARNING, "conditional node tracking table full; instantiate will refuse the node");
    return;
  }
  if (!created) free(e->bodies);   /* the node handle was reused without our seeing its end */
  e->owner = owner;
  e->ctx = ctx;
  e->bodies = copy;
  e->size = size;
  pthread_mutex_unlock(&g_graph_cond_lock);
}

/* Retire records owned by graph and, recursively, by the bodies of its
 * conditional nodes. Caller holds g_graph_cond_lock. */
static void graph_cond_purge_owned_locked(CUgraph graph) {
  for (;;) {
    graph_cond_entry_t *found = NULL;
    for (size_t i = 0; i < g_graph_cond.capacity; i++) {
      slot_header_t *h = slot_table_cell(&g_graph_cond, i);
      if (h->key == 0) continue;
      graph_cond_entry_t *e = (graph_cond_entry_t *)h;
      if (e->owner == graph) { found = e; break; }
    }
    if (found == NULL) return;
    CUgraph *bodies = found->bodies;
    unsigned int size = found->size;
    slot_table_remove(&g_graph_cond, found);
    for (unsigned int i = 0; i < size; i++) graph_cond_purge_owned_locked(bodies[i]);
    free(bodies);
  }
}

/* Destroying graph invalidates records it owns and, if graph was itself a
 * conditional body, any record still pointing at it: that node stays alive
 * but can no longer be checked, so its record must go too. */
static void graph_cond_forget_graph(CUgraph graph) {
  if (graph == NULL) return;
  pthread_mutex_lock(&g_graph_cond_lock);
  graph_cond_purge_owned_locked(graph);
  for (;;) {
    graph_cond_entry_t *found = NULL;
    for (size_t i = 0; i < g_graph_cond.capacity; i++) {
      slot_header_t *h = slot_table_cell(&g_graph_cond, i);
      if (h->key == 0) continue;
      graph_cond_entry_t *e = (graph_cond_entry_t *)h;
      for (unsigned int b = 0; b < e->size; b++) {
        if (e->bodies[b] == graph) { found = e; break; }
      }
      if (found != NULL) break;
    }
    if (found == NULL) break;
    CUgraph *bodies = found->bodies;
    unsigned int size = found->size;
    slot_table_remove(&g_graph_cond, found);
    for (unsigned int i = 0; i < size; i++) {
      if (bodies[i] != graph) graph_cond_purge_owned_locked(bodies[i]);
    }
    free(bodies);
  }
  pthread_mutex_unlock(&g_graph_cond_lock);
}

static void graph_cond_forget_node(CUgraphNode node) {
  if (node == NULL) return;
  pthread_mutex_lock(&g_graph_cond_lock);
  graph_cond_entry_t *e = (graph_cond_entry_t *)slot_table_find(&g_graph_cond, (uintptr_t)node, 0);
  if (e != NULL) {
    CUgraph *bodies = e->bodies;
    unsigned int size = e->size;
    slot_table_remove(&g_graph_cond, e);
    for (unsigned int i = 0; i < size; i++) graph_cond_purge_owned_locked(bodies[i]);
    free(bodies);
  }
  pthread_mutex_unlock(&g_graph_cond_lock);
}

/* Context teardown destroys its graphs without cuGraphDestroy, so records
 * charged to that context have to go with it. */
static void graph_cond_forget_ctx(CUcontext ctx) {
  if (ctx == NULL) return;
  pthread_mutex_lock(&g_graph_cond_lock);
  for (size_t i = 0; i < g_graph_cond.capacity;) {
    graph_cond_entry_t *e = (graph_cond_entry_t *)slot_table_cell(&g_graph_cond, i);
    if (e->h.key == 0) { i++; continue; }
    if (e->ctx != ctx) { i++; continue; }
    CUgraph *bodies = e->bodies;
    unsigned int size = e->size;
    slot_table_remove(&g_graph_cond, e);
    for (unsigned int b = 0; b < size; b++) graph_cond_purge_owned_locked(bodies[b]);
    free(bodies);
    /* remove() may move a record into this cell: re-inspect i */
  }
  pthread_mutex_unlock(&g_graph_cond_lock);
}

typedef struct {
  CUcontext ctx;
  int host;
  size_t old_limit;
  int raised;
} graph_stack_entry_t;

/* Stack transactions must serialize with explicit setters before either takes
 * the cross-process device lock for quota accounting. */
static pthread_mutex_t g_ctx_limit_lock[MAX_DEVICE_COUNT] = {
    [0 ... MAX_DEVICE_COUNT - 1] = PTHREAD_MUTEX_INITIALIZER,
};

typedef struct {
  gpu_device_lock_t lock;
  unsigned int limit_slots;
  CUdevice devices[MAX_DEVICE_COUNT];
  int cancel_state;
  graph_stack_entry_t *entries;
  size_t count;
  size_t capacity;
  CUgraph *graphs;            /* visited graphs, against cycles */
  size_t graphs_count;
  size_t graphs_capacity;
  int ready;
  int refuse;                 /* conditional ownership could not be verified */
} graph_stack_check_t;

static int graph_stack_add_context(graph_stack_check_t *check, CUcontext ctx) {
  for (size_t i = 0; i < check->count; i++) {
    if (check->entries[i].ctx == ctx) return 1;
  }
  if (check->count == check->capacity) {
    if (check->capacity > SIZE_MAX / (2 * sizeof(*check->entries))) return 0;
    size_t capacity = check->capacity ? 2 * check->capacity : 4;
    graph_stack_entry_t *entries = realloc(check->entries, capacity * sizeof(*entries));
    if (entries == NULL) return 0;
    check->entries = entries;
    check->capacity = capacity;
  }
  check->entries[check->count++] = (graph_stack_entry_t){.ctx = ctx};
  return 1;
}

/* 1 if graph is still new and can be walked, 0 if it was already visited, -1 on
 * allocation failure. */
static int graph_stack_seen_add(graph_stack_check_t *check, CUgraph graph) {
  for (size_t i = 0; i < check->graphs_count; i++) {
    if (check->graphs[i] == graph) return 0;
  }
  if (check->graphs_count == check->graphs_capacity) {
    if (check->graphs_capacity > SIZE_MAX / (2 * sizeof(*check->graphs))) return -1;
    size_t capacity = check->graphs_capacity ? 2 * check->graphs_capacity : 8;
    CUgraph *graphs = realloc(check->graphs, capacity * sizeof(*graphs));
    if (graphs == NULL) return -1;
    check->graphs = graphs;
    check->graphs_capacity = capacity;
  }
  check->graphs[check->graphs_count++] = graph;
  return 1;
}

/* 1: every kernel/conditional ownership is known; 0: unknown, leave to the
 * driver as before; -1: a conditional node is present but unverifiable, which
 * must refuse instead of skipping the stack check. Caller holds
 * g_graph_cond_lock. */
static int graph_stack_collect_contexts(CUgraph graph, graph_stack_check_t *check) {
  int seen = graph_stack_seen_add(check, graph);
  if (seen <= 0) return seen < 0 ? 0 : 1;
  size_t count = 0;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphGetNodes, graph, NULL, &count) != CUDA_SUCCESS ||
      count > SIZE_MAX / sizeof(CUgraphNode)) return 0;
  if (count == 0) return 1;
  CUgraphNode *nodes = malloc(count * sizeof(*nodes));
  if (nodes == NULL) return 0;
  size_t capacity = count;
  CUresult get_ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphGetNodes, graph, nodes, &count);
  int known = get_ret == CUDA_SUCCESS && count <= capacity ? 1 : 0;
  for (size_t i = 0; known == 1 && i < count; i++) {
    CUgraphNodeType type;
    if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphNodeGetType, nodes[i], &type) != CUDA_SUCCESS) {
      known = 0;
    } else if (type == CU_GRAPH_NODE_TYPE_GRAPH) {
      CUgraph child = NULL;
      if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphChildGraphNodeGetGraph,
                              nodes[i], &child) != CUDA_SUCCESS || child == NULL) {
        known = 0;
      } else {
        known = graph_stack_collect_contexts(child, check);
      }
    } else if (type == CU_GRAPH_NODE_TYPE_KERNEL) {
      CUDA_KERNEL_NODE_PARAMS params = {0};
      if (_cuGraphKernelNodeGetParams(nodes[i], &params) != CUDA_SUCCESS ||
          params.ctx == NULL || !graph_stack_add_context(check, params.ctx)) {
        known = 0;
      }
    } else if (type == CU_GRAPH_NODE_TYPE_CONDITIONAL) {
      const graph_cond_entry_t *e =
          (const graph_cond_entry_t *)slot_table_find(&g_graph_cond, (uintptr_t)nodes[i], 0);
      if (e == NULL || e->bodies == NULL || e->size == 0) {
        known = -1;
        break;
      }
      if (e->ctx != NULL && !graph_stack_add_context(check, e->ctx)) {
        known = -1;
        break;
      }
      for (unsigned int b = 0; b < e->size && known == 1; b++) {
        CUgraph body = e->bodies[b];
        if (body == NULL || graph_stack_collect_contexts(body, check) != 1) {
          /* Any unverifiable part of a conditional body makes the whole
           * conditional's stack ownership unsafe to admit. */
          known = -1;
        }
      }
    }
  }
  free(nodes);
  return known;
}

static CUresult graph_stack_limit(CUcontext ctx, size_t *limit, int restore) {
  CUresult ret = _cuCtxPushCurrent(ctx);
  if (ret != CUDA_SUCCESS) return ret;
  if (restore) {
    ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxSetLimit, CU_LIMIT_STACK_SIZE, *limit);
  } else {
    ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetLimit, limit, CU_LIMIT_STACK_SIZE);
  }
  CUcontext popped;
  CUresult pop = _cuCtxPopCurrent(&popped);
  return ret == CUDA_SUCCESS ? pop : ret;
}

static void graph_stack_free_entries(void *arg) {
  graph_stack_check_t *check = arg;
  free(check->entries);
  check->entries = NULL;
  check->count = 0;
  check->capacity = 0;
  free(check->graphs);
  check->graphs = NULL;
  check->graphs_count = 0;
  check->graphs_capacity = 0;
}

static void graph_stack_prepare(graph_stack_check_t *check, CUgraph graph) {
  if (graph == NULL || capture_maybe_open() ||
      !CUDA_FIND_ENTRY(cuda_library_entry, cuGraphKernelNodeGetParams_v2)) return;
  pthread_cleanup_push(graph_stack_free_entries, check);
  pthread_mutex_lock(&g_graph_cond_lock);
  int collected = graph_stack_collect_contexts(graph, check);
  pthread_mutex_unlock(&g_graph_cond_lock);
  if (collected != 1) {
    if (collected < 0) check->refuse = 1;
    goto DONE;
  }
  if (check->count == 0) goto DONE;
  unsigned int slots = 0;
  for (size_t i = 0; i < check->count; i++) {
    if (_cuCtxPushCurrent(check->entries[i].ctx) != CUDA_SUCCESS) goto DONE;
    CUdevice device;
    CUresult ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
    CUcontext popped;
    CUresult pop = _cuCtxPopCurrent(&popped);
    if (ret != CUDA_SUCCESS || pop != CUDA_SUCCESS) goto DONE;
    int host = get_host_device_index_by_cuda_device(device);
    check->entries[i].host = host;
    if (host < 0 || host >= MAX_DEVICE_COUNT || !get_device_flag(host, memory_limit)) continue;
    check->devices[host] = device;
    slots |= 1u << host;
  }
  if (slots == 0) goto DONE;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &check->cancel_state);
  check->limit_slots = slots;
  /* Graphs whose contexts overlap must serialize in the same slot order as
   * each other, regardless of node traversal or CUDA ordinal order. */
  for (int host = 0; host < MAX_DEVICE_COUNT; host++) {
    if (slots & (1u << host)) pthread_mutex_lock(&g_ctx_limit_lock[host]);
  }
 DONE:
  pthread_cleanup_pop(check->limit_slots == 0);
}

static void graph_stack_begin(graph_stack_check_t *check) {
  unsigned int slots = check->limit_slots;
  if (!slots) return;
  if (!(slots & (slots - 1))) {
    int host = __builtin_ctz(slots);
    /* With upload, alloc-node admission may already own the device lock. */
    if (check->lock.fd >= 0 ? check->lock.device_index != host
                              : lock_gpu_device(&check->lock, host) < 0) return;
  }
  /* On multiple devices the setter mutexes cover the transaction. Take the
   * cross-process quota locks one at a time during the final recheck. */
  for (size_t i = 0; i < check->count; i++) {
    graph_stack_entry_t *entry = &check->entries[i];
    if (graph_stack_limit(entry->ctx, &entry->old_limit, 0) != CUDA_SUCCESS) return;
  }
  check->ready = 1;
}

static CUresult graph_stack_finish(graph_stack_check_t *check, CUgraphExec *exec, CUresult ret) {
  unsigned int raised_slots = 0;
  if (ret == CUDA_SUCCESS && exec != NULL && check->ready) {
    for (size_t i = 0; i < check->count; i++) {
      graph_stack_entry_t *entry = &check->entries[i];
      size_t limit;
      entry->raised = graph_stack_limit(entry->ctx, &limit, 0) == CUDA_SUCCESS &&
                      limit > entry->old_limit;
      if (entry->raised && entry->host >= 0 && entry->host < MAX_DEVICE_COUNT) {
        raised_slots |= 1u << entry->host;
      }
    }
  }
  unsigned int slots = check->limit_slots;
  int multi = (slots & (slots - 1)) != 0;
  if (multi) unlock_gpu_device(&check->lock);
  unsigned int over_limit = 0;
  for (int host = 0; host < MAX_DEVICE_COUNT; host++) {
    if (!(raised_slots & slots & (1u << host))) continue;
    int checked_host = -1;
    if (prepare_memory_allocation(check->devices[host], 0, 0, &checked_host, &check->lock) == MEMORY_PATH_OOM) {
      over_limit |= 1u << host;
    }
    if (multi) unlock_gpu_device(&check->lock);
  }
  if (over_limit) {
    CUresult destroy = CUDA_INTERNAL_CHECK(cuda_library_entry, cuGraphExecDestroy, *exec);
    if (destroy == CUDA_SUCCESS) {
      *exec = NULL;
      for (size_t i = 0; i < check->count; i++) {
        graph_stack_entry_t *entry = &check->entries[i];
        if (!entry->raised) continue;
        CUresult restore = graph_stack_limit(entry->ctx, &entry->old_limit, 1);
        if (restore != CUDA_SUCCESS) LOGGER(WARNING, "could not restore graph context stack: %d", restore);
      }
      for (int host = 0; host < MAX_DEVICE_COUNT; host++) {
        if (over_limit & (1u << host)) metrics_record_oom(host, METRICS_OOM_TOTAL_LIMIT);
      }
      ret = CUDA_ERROR_OUT_OF_MEMORY;
    } else {
      LOGGER(WARNING, "could not destroy an over-limit CUDA graph exec: %d", destroy);
    }
  }
  graph_stack_free_entries(check);
  unlock_gpu_device(&check->lock);
  if (slots != 0) {
    for (int host = MAX_DEVICE_COUNT - 1; host >= 0; host--) {
      if (slots & (1u << host)) pthread_mutex_unlock(&g_ctx_limit_lock[host]);
    }
    pthread_setcancelstate(check->cancel_state, NULL);
  }
  return ret;
}

/* A conditional node whose body list could not be recorded must not fall back
 * to instantiation without a stack check. Refuse before the driver call, the
 * same way an over-limit admission does. */
static CUresult graph_stack_refused(graph_stack_check_t *check, CUgraphExec *phGraphExec,
                                    CUDA_GRAPH_INSTANTIATE_PARAMS *params) {
  if (!check->refuse) return CUDA_SUCCESS;
  if (phGraphExec != NULL) *phGraphExec = NULL;
  if (params != NULL) params->result_out = CUDA_GRAPH_INSTANTIATE_ERROR;
  LOGGER(VERBOSE, "graph instantiate refused: conditional body ownership could not be verified");
  return CUDA_ERROR_OUT_OF_MEMORY;
}

static CUresult graph_stack_abort_refused(graph_stack_check_t *check,
                                          CUgraphExec *phGraphExec, CUresult refused) {
  /* begin() may share the device lock acquired by WithParams upload admission;
   * finish() releases it and frees whatever collection allocated even though
   * the driver call never happened. */
  return graph_stack_finish(check, phGraphExec, refused);
}

static CUresult instantiate_and_capture(CUgraphExec *phGraphExec, CUgraph hGraph,
                                        CUgraphNode *phErrorNode, char *logBuffer,
                                        size_t bufferSize) {
  graph_stack_check_t check = {.lock = GPU_DEVICE_LOCK_INITIALIZER};
  if (phGraphExec != NULL) graph_stack_prepare(&check, hGraph);
  CUresult refused = graph_stack_refused(&check, phGraphExec, NULL);
  if (refused != CUDA_SUCCESS) return graph_stack_abort_refused(&check, phGraphExec, refused);
  graph_stack_begin(&check);
  CUresult ret = _cuGraphInstantiate(phGraphExec, hGraph, phErrorNode,
                                     logBuffer, bufferSize);
  ret = graph_stack_finish(&check, phGraphExec, ret);
  if (ret == CUDA_SUCCESS && phGraphExec) {
    capture_graph_cost(*phGraphExec, hGraph, 0);
  }
  return ret;
}

CUresult cuGraphInstantiate(CUgraphExec *phGraphExec, CUgraph hGraph,
                            CUgraphNode *phErrorNode, char *logBuffer,
                            size_t bufferSize) {
  return instantiate_and_capture(phGraphExec, hGraph, phErrorNode,
                                 logBuffer, bufferSize);
}

CUresult cuGraphInstantiate_v2(CUgraphExec *phGraphExec, CUgraph hGraph,
                               CUgraphNode *phErrorNode, char *logBuffer,
                               size_t bufferSize) {
  return instantiate_and_capture(phGraphExec, hGraph, phErrorNode,
                                 logBuffer, bufferSize);
}

CUresult cuGraphInstantiateWithFlags(CUgraphExec *phGraphExec, CUgraph hGraph,
                                     unsigned long long flags) {
  graph_stack_check_t check = {.lock = GPU_DEVICE_LOCK_INITIALIZER};
  if (phGraphExec != NULL) graph_stack_prepare(&check, hGraph);
  CUresult refused = graph_stack_refused(&check, phGraphExec, NULL);
  if (refused != CUDA_SUCCESS) return graph_stack_abort_refused(&check, phGraphExec, refused);
  graph_stack_begin(&check);
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  if (heap_ledger_enabled() && flags == 0 && check.limit_slots) {
    if (check.lock.fd < 0 || !heap_ledger_transition(&check.lock, 1))
      return graph_stack_abort_refused(&check, phGraphExec, CUDA_ERROR_OUT_OF_MEMORY);
  }
#endif
#ifdef VGPU_TEST_HEAP_TOKEN
  heap_token_test_t heap_test = {.state = -1};
  const char *heap_test_path = getenv("VGPU_TEST_HEAP_TOKEN_FILE");
  if (heap_test_path) heap_token_test_begin(&heap_test, heap_test_path, &check.lock);
#endif
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphInstantiateWithFlags,
                                  phGraphExec, hGraph, flags);
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  if (flags == 0) heap_ledger_transition(&check.lock, 0);
#endif
#ifdef VGPU_TEST_HEAP_TOKEN
  heap_token_test_finish(&heap_test, &check.lock, ret);
#endif
  ret = graph_stack_finish(&check, phGraphExec, ret);
  if (ret == CUDA_SUCCESS && phGraphExec) {
    capture_graph_cost(*phGraphExec, hGraph, 0);
  }
  return ret;
}

/* With CUDA_GRAPH_INSTANTIATE_FLAG_UPLOAD the instantiation uploads the graph,
 * mapping its allocations as cuGraphUpload would, so the admission check runs
 * first, against the source graph's alloc nodes (graph_mem_admit). */
static CUresult instantiate_with_params(CUgraphExec *phGraphExec, CUgraph hGraph,
                                        CUDA_GRAPH_INSTANTIATE_PARAMS *instantiateParams,
                                        int ptsz) {
  graph_stack_check_t check = {.lock = GPU_DEVICE_LOCK_INITIALIZER};
  if (phGraphExec != NULL && instantiateParams != NULL) {
    graph_stack_prepare(&check, hGraph);
  }
  if (instantiateParams != NULL && (instantiateParams->flags & CUDA_GRAPH_INSTANTIATE_FLAG_UPLOAD)) {
    graph_mem_t mem;
    mem.n = 0;   /* only n needs initialising: entries past it are never read */
    mem.side = 0;
    walk_graph_cost(hGraph, NULL, &mem, NULL, NULL);
    graph_skey_t k;
    graph_skey_of(instantiateParams->hUploadStream, ptsz, &k);
    CUresult admit = graph_mem_admit(&mem, &k, NULL, &check.lock, NULL);
    if (unlikely(admit != CUDA_SUCCESS)) {
      if (phGraphExec != NULL) *phGraphExec = NULL;
      instantiateParams->result_out = CUDA_GRAPH_INSTANTIATE_ERROR;
      return graph_stack_finish(&check, phGraphExec, admit);
    }
  }
  CUresult refused = graph_stack_refused(&check, phGraphExec, instantiateParams);
  if (refused != CUDA_SUCCESS) return graph_stack_abort_refused(&check, phGraphExec, refused);
  graph_stack_begin(&check);
  CUresult ret = ptsz
      ? CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphInstantiateWithParams_ptsz,
                         phGraphExec, hGraph, instantiateParams)
      : CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphInstantiateWithParams,
                         phGraphExec, hGraph, instantiateParams);
  CUresult driver_ret = ret;
  ret = graph_stack_finish(&check, phGraphExec, ret);
  if (driver_ret == CUDA_SUCCESS && ret == CUDA_ERROR_OUT_OF_MEMORY) {
    instantiateParams->result_out = CUDA_GRAPH_INSTANTIATE_ERROR;
  }
  if (ret == CUDA_SUCCESS && phGraphExec) {
    capture_graph_cost(*phGraphExec, hGraph, 0);
  }
  return ret;
}

CUresult cuGraphInstantiateWithParams(CUgraphExec *phGraphExec, CUgraph hGraph,
                                      CUDA_GRAPH_INSTANTIATE_PARAMS *instantiateParams) {
  return instantiate_with_params(phGraphExec, hGraph, instantiateParams, __CUDA_API_IS_PTSZ);
}

CUresult cuGraphInstantiateWithParams_ptsz(CUgraphExec *phGraphExec, CUgraph hGraph,
                                           CUDA_GRAPH_INSTANTIATE_PARAMS *instantiateParams) {
  return instantiate_with_params(phGraphExec, hGraph, instantiateParams, 1);
}

CUresult cuGraphLaunch(CUgraphExec hGraphExec, CUstream hStream) {
  CUresult ret;
  int64_t tokens = 1;
  graph_mem_t mem;
  mem.n = 0;   /* only n needs initialising: entries past it are never read */
  mem.side = 0;
  int launch_dev = -1;
  graph_cost_lookup(hGraphExec, &tokens, &mem, &launch_dev);
  CUdevice current = -1;
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &current);
  if (unlikely(ret != CUDA_SUCCESS && launch_dev < 0)) goto DONE;
  /* The exec's device, not the current context's: an exec can be launched with
   * another device current, and that must not slip past its device's limit. */
  CUdevice device = launch_dev >= 0 ? (CUdevice)launch_dev : current;
  int host_index = get_host_device_index_by_cuda_device(device);
  /* Throttle first: rate_limiter may sleep, and must not do so while
   * graph_mem_admit holds the cross-process device lock -- nor can the check
   * run before it and drop the lock, since another process could then take
   * the headroom while this one sleeps. */
  if (tokens > 0) launch_rate_limiter(tokens, host_index, hStream, __CUDA_API_IS_PTSZ);
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  /* The running record spans device admission, including the waits in
   * a multi-device graph. Settle its ticket before allowing cancellation. */
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  graph_run_ticket_t ticket;
  graph_run_ticket_t *t = graph_run_ticket(&ticket, &mem, hStream, __CUDA_API_IS_PTSZ);
  graph_skey_t k = ticket.k;
  if (t == NULL && mem.n > 0) graph_skey_of(hStream, __CUDA_API_IS_PTSZ, &k);
  ret = graph_mem_admit(&mem, &k, hGraphExec, &lock, t);
  if (unlikely(ret != CUDA_SUCCESS)) {
    pthread_setcancelstate(cancel_state, NULL);
    goto DONE;
  }
  int gap = tokens > 0 && graph_gap_begin(host_index, hStream, __CUDA_API_IS_PTSZ, current == device);
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, __CUDA_API_PTSZ(cuGraphLaunch),
                         hGraphExec, hStream);
  /* The mapping is done once the call returns; gap_end may synchronize and
   * sleep, which must not happen under the device lock. */
  unlock_gpu_device(&lock);
  if (ret == CUDA_SUCCESS && (mem.n > 0 || mem.side)) {
    graph_launched(hGraphExec, &mem, hStream, __CUDA_API_IS_PTSZ, t);
  } else {
    graph_running_cancel(t);
  }
  if (gap) gap_end(host_index, hStream, __CUDA_API_IS_PTSZ, ret);
  pthread_setcancelstate(cancel_state, NULL);
DONE:
  return ret;
}

CUresult cuGraphLaunch_ptsz(CUgraphExec hGraphExec, CUstream hStream) {
  CUresult ret;
  int64_t tokens = 1;
  graph_mem_t mem;
  mem.n = 0;   /* only n needs initialising: entries past it are never read */
  mem.side = 0;
  int launch_dev = -1;
  graph_cost_lookup(hGraphExec, &tokens, &mem, &launch_dev);
  CUdevice current = -1;
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &current);
  if (unlikely(ret != CUDA_SUCCESS && launch_dev < 0)) goto DONE;
  /* The exec's device, not the current context's: an exec can be launched with
   * another device current, and that must not slip past its device's limit. */
  CUdevice device = launch_dev >= 0 ? (CUdevice)launch_dev : current;
  int host_index = get_host_device_index_by_cuda_device(device);
  /* Throttle first: rate_limiter may sleep, and must not do so while
   * graph_mem_admit holds the cross-process device lock -- nor can the check
   * run before it and drop the lock, since another process could then take
   * the headroom while this one sleeps. */
  if (tokens > 0) launch_rate_limiter(tokens, host_index, hStream, 1);
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  /* The running record spans device admission, including the waits in
   * a multi-device graph. Settle its ticket before allowing cancellation. */
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  graph_run_ticket_t ticket;
  graph_run_ticket_t *t = graph_run_ticket(&ticket, &mem, hStream, 1);
  graph_skey_t k = ticket.k;
  if (t == NULL && mem.n > 0) graph_skey_of(hStream, 1, &k);
  ret = graph_mem_admit(&mem, &k, hGraphExec, &lock, t);
  if (unlikely(ret != CUDA_SUCCESS)) {
    pthread_setcancelstate(cancel_state, NULL);
    goto DONE;
  }
  int gap = tokens > 0 && graph_gap_begin(host_index, hStream, 1, current == device);
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphLaunch_ptsz,
                         hGraphExec, hStream);
  /* The mapping is done once the call returns; gap_end may synchronize and
   * sleep, which must not happen under the device lock. */
  unlock_gpu_device(&lock);
  if (ret == CUDA_SUCCESS && (mem.n > 0 || mem.side)) {
    graph_launched(hGraphExec, &mem, hStream, 1, t);
  } else {
    graph_running_cancel(t);
  }
  if (gap) gap_end(host_index, hStream, 1, ret);
  pthread_setcancelstate(cancel_state, NULL);
DONE:
  return ret;
}

/* An upload maps the graph's allocations as a launch does (graph_mem_admit). */
static CUresult graph_upload_admitted(CUgraphExec hGraphExec, CUstream hStream, int ptsz) {
  int64_t tokens = 1;
  graph_mem_t mem;
  mem.n = 0;   /* only n needs initialising: entries past it are never read */
  mem.side = 0;
  graph_cost_lookup(hGraphExec, &tokens, &mem, NULL);
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  graph_skey_t k;
  graph_skey_of(hStream, ptsz, &k);
  CUresult ret = graph_mem_admit(&mem, &k, hGraphExec, &lock, NULL);
  if (unlikely(ret != CUDA_SUCCESS)) return ret;
  ret = ptsz ? CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphUpload_ptsz, hGraphExec, hStream)
             : CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphUpload, hGraphExec, hStream);
  unlock_gpu_device(&lock);
  return ret;
}

CUresult cuGraphUpload(CUgraphExec hGraphExec, CUstream hStream) {
  return graph_upload_admitted(hGraphExec, hStream, __CUDA_API_IS_PTSZ);
}

CUresult cuGraphUpload_ptsz(CUgraphExec hGraphExec, CUstream hStream) {
  return graph_upload_admitted(hGraphExec, hStream, 1);
}

CUresult cuGraphExecDestroy(CUgraphExec hGraphExec) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphExecDestroy, hGraphExec);
  if (ret == CUDA_SUCCESS) {
    graph_cost_forget(hGraphExec);
    graph_use_forget_exec(hGraphExec);
  }
  return ret;
}

/* cuGraphExecUpdate / _v2 replace an existing exec's contents with a new
 * source graph (PyTorch dynamic-shape inference is the canonical caller).
 * Without a refresh, our cached cost for `hGraphExec` would describe the OLD
 * graph forever, so re-walk and overwrite the cache entry using the new
 * graph passed as the second arg. Both ABIs (v1's 4-arg separate outputs,
 * _v2's 3-arg packed ResultInfo*) share exec+graph at positions 1,2, so the
 * refresh helper below covers both.
 *
 * Deliberately does NOT call graph_cost_forget() before the walk:
 * graph_cost_remember() overwrites in place, whereas dropping the entry
 * first would open a window where a concurrent cuGraphLaunch misses the
 * cache and degrades to tokens=1 (effectively unthrottled). Since
 * cuGraphExecUpdate only succeeds when the topology is unchanged, the OLD
 * cost is a close approximation to the NEW one for that window. */
static void refresh_cost_on_update(CUresult ret, CUgraphExec hGraphExec, CUgraph hGraph) {
  if (ret == CUDA_SUCCESS) capture_graph_cost(hGraphExec, hGraph, 1);
}

CUresult cuGraphExecUpdate(CUgraphExec hGraphExec, CUgraph hGraph,
                           CUgraphNode *hErrorNode_out,
                           CUgraphExecUpdateResult *updateResult_out) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphExecUpdate,
                                  hGraphExec, hGraph, hErrorNode_out,
                                  updateResult_out);
  refresh_cost_on_update(ret, hGraphExec, hGraph);
  return ret;
}

CUresult cuGraphExecUpdate_v2(CUgraphExec hGraphExec, CUgraph hGraph,
                              CUgraphExecUpdateResultInfo *resultInfo) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphExecUpdate_v2,
                                  hGraphExec, hGraph, resultInfo);
  refresh_cost_on_update(ret, hGraphExec, hGraph);
  return ret;
}

CUresult cuFuncSetBlockShape(CUfunction hfunc, int x, int y, int z) {
  CUresult ret;
  CUdevice device;
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  int host_index = get_host_device_index_by_cuda_device(device);
  if (host_index < 0) {
    goto CALL;
  }
  if (get_device_flag(host_index, core_limit)) {
    while (!CAS(&g_block_locker[host_index], 0, 1)) {}

    g_block_x[host_index] = x;
    g_block_y[host_index] = y;
    g_block_z[host_index] = z;

    LOGGER(VERBOSE, "cuda device %d => host device %d, set block shape: %d, %d, %d", device, host_index, x, y, z);

    while (!CAS(&g_block_locker[host_index], 1, 0)) {}
  }
CALL:
  ret =  CUDA_ENTRY_CHECK(cuda_library_entry, cuFuncSetBlockShape, hfunc, x, y, z);
DONE:
  return ret;
}

/* The device a memory pool lives on, which is where cuMemAllocFromPoolAsync's
 * memory lands -- "may be from a device different than that of the specified
 * hStream" (cuda.h), and measured so (V100, driver 580): neither the stream nor
 * the current context decides. No API reports it: cuMemPoolGetAccess answers
 * READWRITE for the owner and for a peer granted access alike. So it is noted
 * where a handle comes from, in a growable table (include/slot_table.h).
 * Host NUMA pools also need an entry: their bytes are backed by host memory.
 * A pool missing from the table falls back to the current context. */
enum { POOL_UNKNOWN_DEVICE = -1, POOL_HOST_NUMA = -2 };
typedef struct {
  slot_header_t h;     /* the pool */
  int dev;
} pool_dev_t;
static slot_table_t g_pool_dev = SLOT_TABLE_INIT(pool_dev_t, 64, 1u << 16);
static pthread_mutex_t g_pool_dev_lock = PTHREAD_MUTEX_INITIALIZER;

static void pool_dev_reset_after_fork(void) {
  slot_table_abandon(&g_pool_dev);
  pthread_mutex_init(&g_pool_dev_lock, NULL);
}

static void pool_dev_remember(CUmemoryPool pool, int dev) {
  int created;
  pthread_mutex_lock(&g_pool_dev_lock);
  pool_dev_t *e = (pool_dev_t *)slot_table_insert(&g_pool_dev, (uintptr_t)pool, 0, &created);
  if (e != NULL) {
    e->dev = dev;
  } else {
    LOGGER(VERBOSE, "memory pool table full, pool %p falls back to the current context", (void *)pool);
  }
  pthread_mutex_unlock(&g_pool_dev_lock);
}

static void pool_dev_forget(CUmemoryPool pool) {
  pthread_mutex_lock(&g_pool_dev_lock);
  void *e = slot_table_find(&g_pool_dev, (uintptr_t)pool, 0);
  if (e != NULL) slot_table_remove(&g_pool_dev, e);
  pthread_mutex_unlock(&g_pool_dev_lock);
}

/* The device cuMemAllocFromPoolAsync allocates on. */
static CUresult pool_alloc_device(CUmemoryPool pool, CUdevice *device) {
  int dev = POOL_UNKNOWN_DEVICE;
  pthread_mutex_lock(&g_pool_dev_lock);
  const pool_dev_t *e = (const pool_dev_t *)slot_table_find(&g_pool_dev, (uintptr_t)pool, 0);
  if (e != NULL) dev = e->dev;
  pthread_mutex_unlock(&g_pool_dev_lock);
  if (dev != POOL_UNKNOWN_DEVICE) {
    *device = (CUdevice)dev;
    return CUDA_SUCCESS;
  }
  return CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, device);
}

static void pool_dev_remember_location(CUmemoryPool *pool, const CUmemLocation *location) {
  if (pool == NULL || location == NULL) return;
  CUdevice device;
  if (memory_location_device(location, &device)) {
    pool_dev_remember(*pool, device);
  } else if (location->type == CU_MEM_LOCATION_TYPE_HOST_NUMA) {
    pool_dev_remember(*pool, POOL_HOST_NUMA);
  }
}

CUresult cuMemPoolCreate(CUmemoryPool *pool, const CUmemPoolProps *poolProps) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemPoolCreate, pool, poolProps);
  if (ret == CUDA_SUCCESS && poolProps != NULL) pool_dev_remember_location(pool, &poolProps->location);
  return ret;
}

CUresult cuMemGetDefaultMemPool(CUmemoryPool *pool_out, CUmemLocation *location, CUmemAllocationType type) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemGetDefaultMemPool, pool_out, location, type);
  if (ret == CUDA_SUCCESS) pool_dev_remember_location(pool_out, location);
  return ret;
}

CUresult cuMemGetMemPool(CUmemoryPool *pool, CUmemLocation *location, CUmemAllocationType type) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemGetMemPool, pool, location, type);
  if (ret == CUDA_SUCCESS) pool_dev_remember_location(pool, location);
  return ret;
}

CUresult cuMemPoolDestroy(CUmemoryPool pool) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemPoolDestroy, pool);
  if (ret == CUDA_SUCCESS) pool_dev_forget(pool);
  return ret;
}

CUresult cuDeviceGetDefaultMemPool(CUmemoryPool *pool_out, CUdevice dev) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuDeviceGetDefaultMemPool, pool_out, dev);
  if (ret == CUDA_SUCCESS && pool_out != NULL) pool_dev_remember(*pool_out, (int)dev);
  return ret;
}

CUresult cuDeviceGetMemPool(CUmemoryPool *pool, CUdevice dev) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuDeviceGetMemPool, pool, dev);
  if (ret == CUDA_SUCCESS && pool != NULL) pool_dev_remember(*pool, (int)dev);
  return ret;
}

CUresult cuMemAllocFromPoolAsync(CUdeviceptr *dptr, size_t bytesize,
                                 CUmemoryPool pool, CUstream hStream) {
  CUresult ret;
  CUdevice device;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  memory_path_t path;
  /* Declared before `goto CALL`; see _cuArrayCreate. */
  int host_index = -1;
  /* NULL-arg fast path; same rationale as _cuMemAlloc above. */
  if (unlikely(dptr == NULL)) {
    goto CALL;
  }
  ret = pool_alloc_device(pool, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  if (device == POOL_HOST_NUMA) goto CALL;
  size_t request_size = bytesize;
  path = prepare_async_allocation(device, request_size, 0, hStream, __CUDA_API_IS_PTSZ, &host_index, &lock);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
CALL:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, __CUDA_API_PTSZ(cuMemAllocFromPoolAsync), dptr, bytesize, pool, hStream);
  if (ret == CUDA_SUCCESS && lock.fd >= 0) {
    /* Outside a capture nothing is charged: the driver has the memory by the time the
     * call returns, however busy the stream, and NVML reports it (docs 6.16). */
    if (stream_is_capturing(hStream, __CUDA_API_IS_PTSZ)) {
      /* Charge the capture so that several allocations inside one capture
       * accumulate against the limit. Chargeable only while the owning graph is
       * known, because that is what lets cuStreamEndCapture retire it. */
      CUgraph graph = stream_capture_graph(hStream, __CUDA_API_IS_PTSZ);
      if (graph != NULL) {
        malloc_gpu_virt_memory_captured(*dptr, bytesize, graph, host_index);
      }
    }
  } else if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  }
DONE:
  unlock_gpu_device(&lock);
  return ret;
}

CUresult cuMemAllocFromPoolAsync_ptsz(CUdeviceptr *dptr, size_t bytesize,
                                      CUmemoryPool pool, CUstream hStream) {
  CUresult ret;
  CUdevice device;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  memory_path_t path;
  /* Declared before `goto CALL`; see _cuArrayCreate. */
  int host_index = -1;
  /* NULL-arg fast path; same rationale as _cuMemAlloc above. */
  if (unlikely(dptr == NULL)) {
    goto CALL;
  }
  ret = pool_alloc_device(pool, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  if (device == POOL_HOST_NUMA) goto CALL;
  size_t request_size = bytesize;
  path = prepare_async_allocation(device, request_size, 0, hStream, 1, &host_index, &lock);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
CALL:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemAllocFromPoolAsync_ptsz, dptr, bytesize, pool, hStream);
  // Confirm successful locking and waive the cost of unopened containers
  if (ret == CUDA_SUCCESS && lock.fd >= 0) {
    /* Outside a capture nothing is charged: the driver has the memory by the time the
     * call returns, however busy the stream, and NVML reports it (docs 6.16). */
    if (stream_is_capturing(hStream, 1)) {
      /* Charge the capture so that several allocations inside one capture
       * accumulate against the limit. Chargeable only while the owning graph is
       * known, because that is what lets cuStreamEndCapture retire it. */
      CUgraph graph = stream_capture_graph(hStream, 1);
      if (graph != NULL) {
        malloc_gpu_virt_memory_captured(*dptr, bytesize, graph, host_index);
      }
    }
  } else if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  }
DONE:
  unlock_gpu_device(&lock);
  return ret;
}

/* An explicit graph allocation, checked against the limit like a captured one
 * (graph_pool_absorbs) but never charged: the node only fixes a virtual
 * address, physical memory is mapped from the device's graph pool at
 * cuGraphUpload or cuGraphLaunch (RTX 3080: not at the node, nor at
 * instantiation), where graph_mem_admit() checks the whole graph's
 * allocations. A graph built by hand also has no guaranteed point to retire a
 * charge by: moved into a parent as a child, it is never instantiated or
 * destroyed on its own. Device location only: the pool's location names the
 * device, not the current context. */
CUresult cuGraphAddMemAllocNode(CUgraphNode *phGraphNode, CUgraph hGraph,
                                const CUgraphNode *dependencies, size_t numDependencies,
                                CUDA_MEM_ALLOC_NODE_PARAMS *nodeParams) {
  CUresult ret;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  memory_path_t path;
  /* Declared before `goto CALL`; see _cuArrayCreate. */
  int host_index = -1;
  /* NULL-arg fast path; the driver reports its own error. */
  CUdevice device;
  if (unlikely(nodeParams == NULL || !memory_location_device(&nodeParams->poolProps.location, &device))) {
    goto CALL;
  }
  const CUmemLocation *location = &nodeParams->poolProps.location;
  if (location->type == CU_MEM_LOCATION_TYPE_DEVICE_LOCALITY_DOMAIN &&
      (phGraphNode == NULL || hGraph == NULL || !locality_domain_valid(location, device))) goto CALL;
  path = prepare_allocation(device, nodeParams->bytesize, 0, 1, NULL, 0, &host_index, &lock, NULL, 0);
  if (path == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto DONE;
  }
CALL:
  ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphAddMemAllocNode, phGraphNode, hGraph,
                         dependencies, numDependencies, nodeParams);
  if (ret == CUDA_ERROR_OUT_OF_MEMORY) {
    metrics_record_oom(host_index, METRICS_OOM_DRIVER_RETURN);
  }
DONE:
  unlock_gpu_device(&lock);
  return ret;
}

static CUresult mem_free_with_sequence(CUdeviceptr dptr, uint64_t sequence) {
  CUresult ret;
  CUdevice device;
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device);
  if (unlikely(ret != CUDA_SUCCESS)) {
    goto DONE;
  }
  ret = real_mem_free(dptr);
  if (likely(ret == CUDA_SUCCESS)) {
    free_gpu_virt_memory(dptr, sequence);
    graph_held_release(dptr);
  }
DONE:
  return ret;
}

static CUresult _cuMemFree(CUdeviceptr dptr) {
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  int heap_host = heap_ledger_current_host();
  gpu_device_lock_t heap_lock = GPU_DEVICE_LOCK_INITIALIZER;
  if (heap_host >= 0 && !lock_gpu_budget(&heap_lock, heap_host)) return CUDA_ERROR_UNKNOWN;
#endif
  uint64_t sequence;
  get_gpu_virt_memory_type(dptr, &sequence);
  CUresult ret = mem_free_with_sequence(dptr, sequence);
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  if (ret == CUDA_SUCCESS) heap_ledger_release(&heap_lock, 0);
  unlock_gpu_device(&heap_lock);
#endif
  return ret;
}

CUresult cuMemFree_v2(CUdeviceptr dptr) {
  return _cuMemFree(dptr);
}

CUresult cuMemFree(CUdeviceptr dptr) {
  return _cuMemFree(dptr);
}

/* Release a pointer that the oversold UVA fallback allocated with
 * cuMemAllocManaged: the driver's async free rejects it, which would leave both
 * the device allocation and our virtual-memory accounting leaked. cuMemFree is
 * not stream-ordered, so drain the stream first to preserve the ordering the
 * caller asked cuMemFreeAsync for. */
/* ptsz selects which default stream hStream==0 denotes, so both the capture
 * query and the synchronize must come from the same family as the
 * cuMemFreeAsync entry point we intercepted. */
static CUresult free_virt_memory_uva_on_stream(CUdeviceptr dptr, CUstream hStream, int ptsz,
                                             uint64_t sequence) {
  CUresult ret;
  /* The pointer reached us from the oversold UVA fallback, so the only way
   * to release it is the non-stream-ordered cuMemFree, which has to drain
   * the stream first -- there's no graph-recordable equivalent. Draining a
   * capturing stream doesn't merely fail: cuStreamSynchronize both returns
   * STREAM_CAPTURE_UNSUPPORTED and invalidates the capture, losing the
   * app's graph at its later cuStreamEndCapture. Bailing out before
   * touching the stream is what saves the capture; the allocation is left
   * live (nothing can free it here), and the caller gets a status naming
   * the actual reason instead of a corrupted capture. This only fires for a
   * pointer allocated before capture began -- the alloc side already
   * declines to hand out UVA pointers mid-capture. */
  if (unlikely(stream_is_capturing(hStream, ptsz))) {
    LOGGER(ERROR, "cuMemFreeAsync on unified memory (oversold) inside a graph "
                  "capture is not supported, dptr %lld (allocation retained)", dptr);
    return CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED;
  }
  if (ptsz) {
    ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuStreamSynchronize_ptsz, hStream);
  } else {
    ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuStreamSynchronize, hStream);
  }
  if (unlikely(ret != CUDA_SUCCESS)) {
    return ret;
  }
  LOGGER(VERBOSE, "cuMemFreeAsync on unified memory (oversold), dptr %lld, "
                  "falling back to cuMemFree", dptr);
  return mem_free_with_sequence(dptr, sequence);
}

static CUresult mem_free_async(CUdeviceptr dptr, CUstream stream, int ptsz) {
  CUresult ret;
  uint64_t sequence;
  int type = get_gpu_virt_memory_type(dptr, &sequence);
  if (type == MEMORY_TYPE_UVA_ASYNC) {
    return free_virt_memory_uva_on_stream(dptr, stream, ptsz, sequence);
  }
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  heap_async_free_t pending = {.lock = GPU_DEVICE_LOCK_INITIALIZER};
  heap_async_begin(&pending, dptr, stream, ptsz);
#endif
  ret = ptsz ? CUDA_ENTRY_CHECK(cuda_library_entry, cuMemFreeAsync_ptsz, dptr, stream)
             : CUDA_ENTRY_CHECK(cuda_library_entry, cuMemFreeAsync, dptr, stream);
  if (likely(ret == CUDA_SUCCESS)) {
    if (type != 0) {
      free_gpu_virt_memory(dptr, sequence);
    }
    /* In a capture it becomes a free node, which gives the block back when its graph runs. */
    if (unlikely(__atomic_load_n(&g_graph_held_count, __ATOMIC_RELAXED) != 0) &&
        !stream_is_capturing(stream, ptsz)) {
      graph_held_release(dptr);
    }
  }
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  heap_async_finish(&pending, ret);
#endif
  return ret;
}

CUresult cuMemFreeAsync(CUdeviceptr dptr, CUstream hStream) {
  return mem_free_async(dptr, hStream, __CUDA_API_IS_PTSZ);
}

CUresult cuMemFreeAsync_ptsz(CUdeviceptr dptr, CUstream hStream) {
  return mem_free_async(dptr, hStream, 1);
}

/* Beginning a capture records its graph (capture_reg_begin), which is the
 * only point the graph is certain to be known: see the registry. Announced
 * first (capture_announce), so no event call of ours falls between the two. One wrapper
 * per ABI, each reaching the entry of its own name -- cuda.h declares
 * cuStreamBeginCapture(CUstream) and cuStreamBeginCapture_v2(CUstream,
 * CUstreamCaptureMode) in its __CUDA_API_VERSION_INTERNAL block, and crossing
 * them loses the caller's capture mode in one direction and reads it from an
 * unset register in the other. */
CUresult cuStreamBeginCapture(CUstream hStream) {
  capture_origin_t origin = stream_origin_before_capture(hStream, __CUDA_API_IS_PTSZ);
  capture_announce();
  CUresult ret = CUDA_ENTRY_CHECK_STRICT(cuda_library_entry, __CUDA_API_PTSZ(cuStreamBeginCapture), hStream);
  if (ret == CUDA_SUCCESS) {
    capture_reg_begin(hStream, __CUDA_API_IS_PTSZ, stream_capture_graph(hStream, __CUDA_API_IS_PTSZ), &origin);
  }
  capture_settled();
  return ret;
}

CUresult cuStreamBeginCapture_v2(CUstream hStream, CUstreamCaptureMode mode) {
  capture_origin_t origin = stream_origin_before_capture(hStream, __CUDA_API_IS_PTSZ);
  capture_announce();
  CUresult ret = CUDA_ENTRY_CHECK_STRICT(cuda_library_entry, __CUDA_API_PTSZ(cuStreamBeginCapture_v2), hStream, mode);
  if (ret == CUDA_SUCCESS) {
    capture_reg_begin(hStream, __CUDA_API_IS_PTSZ, stream_capture_graph(hStream, __CUDA_API_IS_PTSZ), &origin);
  }
  capture_settled();
  return ret;
}

CUresult cuStreamBeginCapture_ptsz(CUstream hStream) {
  capture_origin_t origin = stream_origin_before_capture(hStream, 1);
  capture_announce();
  CUresult ret = CUDA_ENTRY_CHECK_STRICT(cuda_library_entry, cuStreamBeginCapture_ptsz, hStream);
  if (ret == CUDA_SUCCESS) {
    capture_reg_begin(hStream, 1, stream_capture_graph(hStream, 1), &origin);
  }
  capture_settled();
  return ret;
}

CUresult cuStreamBeginCapture_v2_ptsz(CUstream hStream, CUstreamCaptureMode mode) {
  capture_origin_t origin = stream_origin_before_capture(hStream, 1);
  capture_announce();
  CUresult ret = CUDA_ENTRY_CHECK_STRICT(cuda_library_entry, cuStreamBeginCapture_v2_ptsz, hStream, mode);
  if (ret == CUDA_SUCCESS) {
    capture_reg_begin(hStream, 1, stream_capture_graph(hStream, 1), &origin);
  }
  capture_settled();
  return ret;
}

CUresult cuStreamBeginCaptureToGraph(CUstream hStream, CUgraph hGraph,
                                     const CUgraphNode *dependencies,
                                     const CUgraphEdgeData *dependencyData,
                                     size_t numDependencies, CUstreamCaptureMode mode) {
  capture_origin_t origin = stream_origin_before_capture(hStream, __CUDA_API_IS_PTSZ);
  capture_announce();
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, __CUDA_API_PTSZ(cuStreamBeginCaptureToGraph),
                                  hStream, hGraph, dependencies, dependencyData,
                                  numDependencies, mode);
  if (ret == CUDA_SUCCESS) {
    capture_reg_begin(hStream, __CUDA_API_IS_PTSZ, hGraph, &origin);
  }
  capture_settled();
  return ret;
}

CUresult cuStreamBeginCaptureToGraph_ptsz(CUstream hStream, CUgraph hGraph,
                                          const CUgraphNode *dependencies,
                                          const CUgraphEdgeData *dependencyData,
                                          size_t numDependencies, CUstreamCaptureMode mode) {
  capture_origin_t origin = stream_origin_before_capture(hStream, 1);
  capture_announce();
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuStreamBeginCaptureToGraph_ptsz,
                                  hStream, hGraph, dependencies, dependencyData,
                                  numDependencies, mode);
  if (ret == CUDA_SUCCESS) {
    capture_reg_begin(hStream, 1, hGraph, &origin);
  }
  capture_settled();
  return ret;
}

/* End of capture is where a capture charge is retired: past this point the
 * allocations belong to the graph, and once launched NVML reports them.
 *
 * The graph comes from the registry, falling back to a lookup for a capture
 * the registry missed: once a capture is invalidated the driver no longer
 * reports its graph and ends the capture with none, yet the charges made
 * before the invalidation still need to come off -- the driver has thrown the
 * graph away, and the application, holding no handle, can never destroy it.
 *
 * Retired when the capture is over, which a refused end does not rule out: from
 * another thread in GLOBAL or THREAD_LOCAL mode (WRONG_THREAD), or with a fork
 * not joined back (UNJOINED), the driver refuses and terminates the capture all
 * the same, the stream reports none, and nothing else would ever end it (V100,
 * drivers 550, 570, 580). So ask the stream rather than list error codes. A
 * capture not over yet -- an end on a joined stream (UNMATCHED) leaves it for
 * the origin stream to end -- keeps its charges. */
static CUresult end_capture_and_discharge(CUstream hStream, CUgraph *phGraph, int ptsz) {
  CUgraph capturing = capture_reg_graph(hStream, ptsz);
  if (capturing == NULL) {
    capturing = stream_capture_graph(hStream, ptsz);
  }
  CUresult ret = ptsz
      ? CUDA_ENTRY_CHECK(cuda_library_entry, cuStreamEndCapture_ptsz, hStream, phGraph)
      : CUDA_ENTRY_CHECK(cuda_library_entry, cuStreamEndCapture, hStream, phGraph);
  if (ret == CUDA_SUCCESS || ret == CUDA_ERROR_STREAM_CAPTURE_INVALIDATED ||
      !stream_is_capturing(hStream, ptsz)) {
    free_gpu_virt_memory_by_graph(capturing);
    capture_reg_forget(capturing, NULL);
  }
  return ret;
}

CUresult cuStreamEndCapture(CUstream hStream, CUgraph *phGraph) {
  return end_capture_and_discharge(hStream, phGraph, __CUDA_API_IS_PTSZ);
}

CUresult cuStreamEndCapture_ptsz(CUstream hStream, CUgraph *phGraph) {
  return end_capture_and_discharge(hStream, phGraph, 1);
}

/* Destroying a stream during a capture it began: the driver accepts it (SUCCESS,
 * V100, driver 580) and nothing can end that capture any more, so its charges go
 * here. Only the origin stream, which is what the registry holds: a stream merely
 * joined to a capture leaves it running. */
extern CUresult _cuStreamDestroy(CUstream hStream);

static CUresult stream_destroy_and_discharge(CUstream hStream) {
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  if (hStream && heap_ledger_enabled()) {
    int host = heap_ledger_destroy_host();
    gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
    if (host >= 0 && lock_gpu_budget(&lock, host)) {
      (void)heap_async_ready(&lock);
      for (int i = 0; i < HEAP_ASYNC_STREAMS; i++) {
        heap_async_stream_t *entry = &g_heap_async_streams[host][i];
        if (entry->stream == hStream) {
          entry->retired = 1;
          heap_async_test_status("tracked stream retired");
        }
      }
      unlock_gpu_device(&lock);
    } else {
      __atomic_store_n(&g_heap_async_untracked, 1, __ATOMIC_RELEASE);
    }
  }
#endif
  CUgraph capturing = capture_reg_graph(hStream, 0);
  /* Before the handle is given up: once it is, another thread's new stream can get the
   * same address, and its record would be the one forgotten. */
  if (hStream != NULL) graph_use_forget_stream(hStream);
  CUresult ret = _cuStreamDestroy(hStream);
  if (ret == CUDA_SUCCESS && capturing != NULL) {
    free_gpu_virt_memory_by_graph(capturing);
    capture_reg_forget(capturing, NULL);
  }
  return ret;
}

CUresult cuStreamDestroy_v2(CUstream hStream) {
  return stream_destroy_and_discharge(hStream);
}

CUresult cuStreamDestroy(CUstream hStream) {
  return stream_destroy_and_discharge(hStream);
}

/* Before a synchronize: the launches that had returned by then, as a count (0: no record
 * to settle, the usual case, one relaxed load). */
static uint64_t graph_sync_snapshot(void) {
  if (likely(__atomic_load_n(&g_graph_running_count, __ATOMIC_RELAXED) == 0)) return 0;
  return __atomic_load_n(&g_graph_submitted, __ATOMIC_ACQUIRE);
}

/* After a synchronize of a stream or context succeeded: the
 * graphs whose launches returned before it began have finished. Their records stop
 * counting, and stop holding on to the largest need of their stream. A launch still
 * under way when it began (pending, or returned after the snapshot) is left alone. */
static void graph_running_synced(CUstream stream, int ptsz, int whole_ctx, CUcontext ctx, uint64_t snap) {
  if (snap == 0) return;
  graph_skey_t k;
  memset(&k, 0, sizeof(k));
  if (ctx == NULL &&
      (whole_ctx || stream == NULL || stream == CU_STREAM_PER_THREAD || stream == CU_STREAM_LEGACY)) {
    if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &ctx) != CUDA_SUCCESS || ctx == NULL) return;
  }
  if (!whole_ctx) {
    graph_stream_key(stream, ptsz, ctx, &k);
    if (!graph_skey_valid(&k)) return;
  }
  pthread_mutex_lock(&g_graph_use_lock);
  if (!whole_ctx) {
    graph_running_t *r = (graph_running_t *)slot_table_find(&g_graph_running, k.key, k.key2);
    if (r != NULL && r->active == GRAPH_RUN_EVENT && r->submitted != 0 && r->submitted <= snap) {
      r->active = GRAPH_RUN_DONE;
    }
  } else {
    for (size_t i = 0; i < g_graph_running.capacity; i++) {
      graph_running_t *r = (graph_running_t *)slot_table_cell(&g_graph_running, i);
      if (r->h.key != 0 && r->active == GRAPH_RUN_EVENT && r->submitted != 0 && r->submitted <= snap &&
          graph_running_of_ctx(r, ctx)) {
        r->active = GRAPH_RUN_DONE;
      }
    }
  }
  pthread_mutex_unlock(&g_graph_use_lock);
}

CUresult cuStreamSynchronize(CUstream hStream) {
  uint64_t snap = graph_sync_snapshot();
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, __CUDA_API_PTSZ(cuStreamSynchronize), hStream);
  if (ret == CUDA_SUCCESS) graph_running_synced(hStream, __CUDA_API_IS_PTSZ, 0, NULL, snap);
  return ret;
}

CUresult cuStreamSynchronize_ptsz(CUstream hStream) {
  uint64_t snap = graph_sync_snapshot();
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuStreamSynchronize_ptsz, hStream);
  if (ret == CUDA_SUCCESS) graph_running_synced(hStream, 1, 0, NULL, snap);
  return ret;
}

CUresult cuCtxSynchronize(void) {
  uint64_t snap = graph_sync_snapshot();
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  uint64_t heap_snap = __atomic_load_n(&g_heap_async_sequence, __ATOMIC_ACQUIRE);
#endif
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxSynchronize);
  if (ret == CUDA_SUCCESS) graph_running_synced(NULL, 0, 1, NULL, snap);
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  if (ret == CUDA_SUCCESS) {
    int host = heap_ledger_current_host();
    gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
    if (host >= 0 && lock_gpu_budget(&lock, host)) {
      heap_async_context_synced(&lock, heap_ledger_current_id(), heap_snap);
      heap_ledger_transition(&lock, -1);
    }
    unlock_gpu_device(&lock);
  }
#endif
  return ret;
}

CUresult cuCtxSynchronize_v2(CUcontext ctx) {
  uint64_t snap = graph_sync_snapshot();
  CUresult ret = CUDA_ENTRY_CHECK_STRICT(cuda_library_entry, cuCtxSynchronize_v2, ctx);
  if (ret == CUDA_SUCCESS) graph_running_synced(NULL, 0, 1, ctx, snap);
  return ret;
}

/* Second, deterministic discharge point for capture charges. cuStreamEnd
 * Capture retires the normal case, but an invalidated capture may not
 * report its graph, and CUDA offers no way to test whether a CUgraph handle
 * is still alive. Destruction is something the application tells us
 * directly. Safe to discharge here too: free_gpu_virt_memory_by_graph() is
 * idempotent, so this only ever fires for charges nothing else claimed. */
CUresult cuGraphDestroy(CUgraph hGraph) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphDestroy, hGraph);
  if (ret == CUDA_SUCCESS) {
    free_gpu_virt_memory_by_graph(hGraph);
    graph_cond_forget_graph(hGraph);
  }
  return ret;
}

CUresult cuGraphDestroyNode(CUgraphNode hNode) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphDestroyNode, hNode);
  if (ret == CUDA_SUCCESS) {
    graph_cond_forget_node(hNode);
  }
  return ret;
}

/* cuGraphAddNode and _v2 keep their own ABIs; each wrapper binds its own entry
 * and records a conditional node's driver-owned body graphs on success. */
CUresult cuGraphAddNode(CUgraphNode *phGraphNode, CUgraph hGraph,
                        const CUgraphNode *dependencies, size_t numDependencies,
                        CUgraphNodeParams *nodeParams) {
  int conditional = nodeParams != NULL && nodeParams->type == CU_GRAPH_NODE_TYPE_CONDITIONAL;
  unsigned int size = conditional ? nodeParams->conditional.size : 0;
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGraphAddNode, phGraphNode, hGraph,
                                  dependencies, numDependencies, nodeParams);
  if (ret == CUDA_SUCCESS && conditional) {
    graph_cond_store(hGraph, phGraphNode != NULL ? *phGraphNode : NULL, nodeParams, size);
  }
  return ret;
}

CUresult cuGraphAddNode_v2(CUgraphNode *phGraphNode, CUgraph hGraph,
                           const CUgraphNode *dependencies, const CUgraphEdgeData *dependencyData,
                           size_t numDependencies, CUgraphNodeParams *nodeParams) {
  /* ABI-conflict new-ABI: adds CUgraphEdgeData*. No fallback to _v1. */
  int conditional = nodeParams != NULL && nodeParams->type == CU_GRAPH_NODE_TYPE_CONDITIONAL;
  unsigned int size = conditional ? nodeParams->conditional.size : 0;
  CUresult ret = CUDA_ENTRY_CHECK_STRICT(cuda_library_entry, cuGraphAddNode_v2, phGraphNode,
                                         hGraph, dependencies, dependencyData, numDependencies,
                                         nodeParams);
  if (ret == CUDA_SUCCESS && conditional) {
    graph_cond_store(hGraph, phGraphNode != NULL ? *phGraphNode : NULL, nodeParams, size);
  }
  return ret;
}

/* Third discharge point: context teardown. Destroying or resetting a context
 * destroys its streams and graphs with no cuStreamEndCapture or cuGraphDestroy
 * for us to see, so a capture abandoned mid-way (an error path that never
 * ended it, a thread that exited during it) would otherwise hold its charge
 * until the process exits, failing other allocations in the container on
 * memory that does not exist. Records carry the context they were charged
 * under; once it is gone every capture in it is over, so its records go. */
static CUresult real_primary_ctx_release(CUdevice dev) {
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuDevicePrimaryCtxRelease_v2))) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuDevicePrimaryCtxRelease_v2, dev);
  }
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuDevicePrimaryCtxRelease))) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuDevicePrimaryCtxRelease, dev);
  }
  return CUDA_ERROR_NOT_FOUND;
}

static int primary_ctx_active(CUdevice dev) {
  unsigned int flags = 0;
  int active = 0;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuDevicePrimaryCtxGetState, dev, &flags, &active) != CUDA_SUCCESS) {
    return -1;
  }
  return active;
}

/* The primary context's handle, or NULL when it is not active. Only an active
 * one is looked up: retaining an inactive primary context would create it.
 * The retain is undone at once, so the reference count is unchanged. */
static CUcontext primary_ctx_handle(CUdevice dev) {
  CUcontext ctx = NULL;
  if (primary_ctx_active(dev) != 1 ||
      CUDA_INTERNAL_CHECK(cuda_library_entry, cuDevicePrimaryCtxRetain, &ctx, dev) != CUDA_SUCCESS) {
    return NULL;
  }
  real_primary_ctx_release(dev);
  return ctx;
}

CUresult _cuCtxDestroy(CUcontext ctx) {
  CUresult ret = CUDA_ERROR_NOT_FOUND;
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  int heap_host = heap_ledger_destroy_host();
  unsigned long long heap_id = heap_host >= 0 ? heap_ledger_context_id(ctx) : 0;
  gpu_device_lock_t heap_lock = GPU_DEVICE_LOCK_INITIALIZER;
  if (heap_id && !lock_gpu_budget(&heap_lock, heap_host)) return CUDA_ERROR_UNKNOWN;
#endif
  /* Before the driver frees its events: an event of ctx destroyed after that could be a
   * new one of the application's at the same address. Should the destroy fail, the
   * records are lost and their events leak, both harmless. */
  graph_use_forget_ctx(ctx);
  uint64_t through = gpu_virt_memory_sequence();
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuCtxDestroy_v2))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxDestroy_v2, ctx);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuCtxDestroy))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxDestroy, ctx);
  }
  if (ret == CUDA_SUCCESS) {
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
    heap_ledger_release(&heap_lock, heap_id);
#endif
    free_gpu_virt_memory_by_ctx(ctx, through, 1);
    launch_stack_debt_forget(ctx);
    capture_reg_forget(NULL, ctx);
    graph_cost_forget_ctx(ctx);
    graph_cond_forget_ctx(ctx);
    library_resident_forget_ctx(ctx);
  }
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  unlock_gpu_device(&heap_lock);
#endif
  return ret;
}

CUresult cuCtxDestroy_v2(CUcontext ctx) {
  return _cuCtxDestroy(ctx);
}

CUresult cuCtxDestroy(CUcontext ctx) {
  return _cuCtxDestroy(ctx);
}

CUresult cuCtxDetach(CUcontext ctx) {
  uint64_t through = ctx != NULL ? gpu_virt_memory_sequence() : 0;
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxDetach, ctx);
  /* A successful detach can leave the context live. Only retire charges if
   * the driver confirms that this was the final detach. */
  if (ret == CUDA_SUCCESS && ctx != NULL &&
      (through != 0 || __atomic_load_n(&g_launch_stack_debt_count, __ATOMIC_ACQUIRE))) {
    unsigned long long id;
    if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetId, ctx, &id) == CUDA_ERROR_CONTEXT_IS_DESTROYED) {
      /* Graph teardown state has its own lifecycle. The legacy wrapper
       * only reconciles actual managed allocations. */
      launch_stack_debt_forget(ctx);
      if (through != 0) {
        free_gpu_virt_memory_by_ctx(ctx, through, 0);
        graph_cond_forget_ctx(ctx);
        library_resident_forget_ctx(ctx);
      }
    }
  }
  return ret;
}

/* Retain, release and reset of one device's primary context are serialized by
 * a per-device mutex. Without it a retain can see active=1 from another
 * thread's just-created context, skip growth admission, and keep that
 * over-limit context alive while the creator's retain is being refused; a
 * release or reset can likewise interleave with a retain's active check and
 * probe handle, resetting the primary so the retain recreates it unchecked.
 * The mutex is not the device lock: the driver call may wait and must not
 * stall allocations on other contexts. Reset in child_after_fork because a
 * parent thread may hold it at fork. */
static pthread_mutex_t g_primary_ctx_lock[MAX_DEVICE_COUNT] = {
  [0 ... MAX_DEVICE_COUNT - 1] = PTHREAD_MUTEX_INITIALIZER,
};

static void primary_ctx_after_fork(void) {
  for (int i = 0; i < MAX_DEVICE_COUNT; i++) {
    pthread_mutex_init(&g_primary_ctx_lock[i], NULL);
  }
}

static int primary_ctx_lock(CUdevice dev) {
  int host_index = get_host_device_index_by_cuda_device(dev);
  if (host_index < 0 || host_index >= MAX_DEVICE_COUNT) return -1;
  pthread_mutex_lock(&g_primary_ctx_lock[host_index]);
  return host_index;
}

static void primary_ctx_unlock(int host_index) {
  if (host_index >= 0 && host_index < MAX_DEVICE_COUNT) {
    pthread_mutex_unlock(&g_primary_ctx_lock[host_index]);
  }
}

/* The handle is looked up BEFORE the call: the primary context reads as
 * inactive right after a reset or the last release (RTX 3080, driver 595),
 * and an inactive one is never looked up -- retaining it would create it. */
CUresult _cuDevicePrimaryCtxRelease(CUdevice dev) {
  int host_index = primary_ctx_lock(dev);
  CUcontext ctx = primary_ctx_handle(dev);
  uint64_t through = ctx != NULL ? gpu_virt_memory_sequence() : 0;
  CUresult ret = CUDA_ERROR_NOT_FOUND;
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  gpu_device_lock_t heap_lock = GPU_DEVICE_LOCK_INITIALIZER;
  unsigned long long heap_id = heap_ledger_enabled() ? heap_ledger_context_id(ctx) : 0;
  if (heap_id && host_index >= 0 && !lock_gpu_budget(&heap_lock, host_index)) {
    primary_ctx_unlock(host_index);
    return CUDA_ERROR_UNKNOWN;
  }
#endif
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuDevicePrimaryCtxRelease_v2))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuDevicePrimaryCtxRelease_v2, dev);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuDevicePrimaryCtxRelease))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuDevicePrimaryCtxRelease, dev);
  }
  if (ret == CUDA_SUCCESS && ctx != NULL && primary_ctx_active(dev) == 0) {
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
    heap_ledger_release(&heap_lock, heap_id);
#endif
    free_gpu_virt_memory_by_ctx(ctx, through, 1);
    launch_stack_debt_forget(ctx);
    capture_reg_forget(NULL, ctx);
    graph_cost_forget_ctx(ctx);
    graph_cond_forget_ctx(ctx);
    graph_use_forget_ctx(ctx);
    library_resident_forget_ctx(ctx);
  }
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  unlock_gpu_device(&heap_lock);
#endif
  primary_ctx_unlock(host_index);
  return ret;
}

/* Releasing the last reference resets the primary context ("The context is
 * automatically reset once the last reference to it is released"); any other
 * release leaves it, and its captures, alive. */
CUresult cuDevicePrimaryCtxRelease_v2(CUdevice dev) {
  return _cuDevicePrimaryCtxRelease(dev);
}

CUresult cuDevicePrimaryCtxRelease(CUdevice dev) {
  return _cuDevicePrimaryCtxRelease(dev);
}

CUresult _cuDevicePrimaryCtxReset(CUdevice dev) {
  int host_index = primary_ctx_lock(dev);
  CUcontext ctx = primary_ctx_handle(dev);
  CUresult ret = CUDA_ERROR_NOT_FOUND;
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  gpu_device_lock_t heap_lock = GPU_DEVICE_LOCK_INITIALIZER;
  unsigned long long heap_id = heap_ledger_enabled() ? heap_ledger_context_id(ctx) : 0;
  if (heap_id && host_index >= 0 && !lock_gpu_budget(&heap_lock, host_index)) {
    primary_ctx_unlock(host_index);
    return CUDA_ERROR_UNKNOWN;
  }
#endif
  graph_use_forget_ctx(ctx);   /* before its events go: see _cuCtxDestroy() */
  uint64_t through = ctx != NULL ? gpu_virt_memory_sequence() : 0;
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuDevicePrimaryCtxReset_v2))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuDevicePrimaryCtxReset_v2, dev);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuDevicePrimaryCtxReset))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuDevicePrimaryCtxReset, dev);
  }
  if (ret == CUDA_SUCCESS && ctx != NULL) {
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
    heap_ledger_release(&heap_lock, heap_id);
#endif
    free_gpu_virt_memory_by_ctx(ctx, through, 1);
    launch_stack_debt_forget(ctx);
    capture_reg_forget(NULL, ctx);
    graph_cost_forget_ctx(ctx);
    graph_cond_forget_ctx(ctx);
    library_resident_forget_ctx(ctx);
  }
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  unlock_gpu_device(&heap_lock);
#endif
  primary_ctx_unlock(host_index);
  return ret;
}

CUresult cuDevicePrimaryCtxReset_v2(CUdevice dev) {
  return _cuDevicePrimaryCtxReset(dev);
}

CUresult cuDevicePrimaryCtxReset(CUdevice dev) {
  return _cuDevicePrimaryCtxReset(dev);
}

/* Lazy CUDA libraries load their module data into a context on the first call
 * that needs device code. cuKernelGetFunction(), cuLibraryGetGlobal(),
 * cuKernelGetParamInfo() and cuLibraryGetModule() were all observed to take
 * the full residency in a fresh context. The driver has no non-allocating way
 * to ask how much that will take, and a module owned by a library cannot be
 * unloaded on its own (cuFuncGetModule/cuLibraryGetModule return a module whose
 * unload is CUDA_ERROR_NOT_PERMITTED), while unloading the whole library would
 * take the data other contexts are using. So the first context to materialize
 * a library is deliberately left to driver growth, its observed positive NVML
 * growth is recorded per (library, device) even when the driver returns an
 * error after materializing, and later fresh contexts are
 * admitted against that cost before the driver is called. A zero or missing
 * NVML delta is not learned: delayed reporting and a context already
 * materialized through an untracked entry look the same, and caching zero
 * there would let a later cold context grow without a check. All materializing
 * entry points share the (library, context) residency and (library, device)
 * cost caches; kernels are mapped to their library by cuLibraryGetKernel or
 * resolved once with cuKernelGetLibrary; state is dropped with the library,
 * the context, or the fork. */
typedef struct {
  slot_header_t h;
  CUlibrary library;
} library_kernel_entry_t;

typedef struct {
  slot_header_t h;
  size_t growth;   /* positive observed growth; zero is never cached */
} library_cost_entry_t;

typedef struct {
  slot_header_t h;
} library_resident_entry_t;

static slot_table_t g_library_kernels =
    SLOT_TABLE_INIT(library_kernel_entry_t, 256, 1u << 16);
static slot_table_t g_library_costs =
    SLOT_TABLE_INIT(library_cost_entry_t, 256, 1u << 16);
static slot_table_t g_library_contexts =
    SLOT_TABLE_INIT(library_resident_entry_t, 256, 1u << 16);
static pthread_mutex_t g_library_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_library_cache_warned = 0;

static void library_cache_warn_full_locked(void) {
  if (g_library_cache_warned) return;
  g_library_cache_warned = 1;
  LOGGER(WARNING, "CUDA library admission cache is full; later kernel function calls may be unchecked or refused");
}

static int library_cache_of_ctx(void *cell, void *arg) {
  return ((slot_header_t *)cell)->key2 == (uintptr_t)arg;
}

static int library_cache_of_library_key(void *cell, void *arg) {
  return ((slot_header_t *)cell)->key == (uintptr_t)arg;
}

static int library_cache_of_kernel_library(void *cell, void *arg) {
  return ((library_kernel_entry_t *)cell)->library == (CUlibrary)arg;
}

static void library_cache_after_fork(void) {
  pthread_mutex_init(&g_library_cache_lock, NULL);
  slot_table_abandon(&g_library_kernels);
  slot_table_abandon(&g_library_costs);
  slot_table_abandon(&g_library_contexts);
  g_library_cache_warned = 0;
}

static void library_resident_forget_ctx(CUcontext ctx) {
  if (ctx == NULL) return;
  pthread_mutex_lock(&g_library_cache_lock);
  slot_table_retire_if(&g_library_contexts, library_cache_of_ctx, ctx);
  pthread_mutex_unlock(&g_library_cache_lock);
}

static void library_kernel_bind(CUkernel kernel, CUlibrary library) {
  if (kernel == NULL || library == NULL) return;
  pthread_mutex_lock(&g_library_cache_lock);
  int created = 0;
  library_kernel_entry_t *e =
      (library_kernel_entry_t *)slot_table_insert(&g_library_kernels, (uintptr_t)kernel, 0, &created);
  if (e != NULL) {
    e->library = library;
  } else {
    library_cache_warn_full_locked();
  }
  pthread_mutex_unlock(&g_library_cache_lock);
}

static CUlibrary library_kernel_library(CUkernel kernel) {
  if (kernel == NULL) return NULL;
  pthread_mutex_lock(&g_library_cache_lock);
  library_kernel_entry_t *e =
      (library_kernel_entry_t *)slot_table_find(&g_library_kernels, (uintptr_t)kernel, 0);
  CUlibrary library = e != NULL ? e->library : NULL;
  pthread_mutex_unlock(&g_library_cache_lock);
  return library;
}

/* Kernels obtained through cuLibraryEnumerateKernels() or a runtime path were
 * never seen by the cuLibraryGetKernel hook. Ask the driver for their library
 * once and remember the mapping; if the driver cannot tell, stay a passthrough. */
static CUlibrary library_kernel_resolve(CUkernel kernel) {
  CUlibrary library = library_kernel_library(kernel);
  if (library != NULL || kernel == NULL ||
      !CUDA_FIND_ENTRY(cuda_library_entry, cuKernelGetLibrary)) {
    return library;
  }
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuKernelGetLibrary, &library, kernel) != CUDA_SUCCESS ||
      library == NULL) {
    return NULL;
  }
  library_kernel_bind(kernel, library);
  return library;
}

/* Residency is enough to skip admission; a missing cost is the first
 * materialization and is left unguarded under the device lock. */
static void library_cache_state(CUlibrary library, CUdevice device, CUcontext ctx,
                                int *resident, int *known, size_t *cost) {
  pthread_mutex_lock(&g_library_cache_lock);
  *resident = slot_table_find(&g_library_contexts, (uintptr_t)library, (uintptr_t)ctx) != NULL;
  library_cost_entry_t *e =
      (library_cost_entry_t *)slot_table_find(&g_library_costs, (uintptr_t)library, (uintptr_t)device);
  *known = e != NULL;
  *cost = e != NULL ? e->growth : 0;
  pthread_mutex_unlock(&g_library_cache_lock);
}

static void library_resident_add(CUlibrary library, CUcontext ctx) {
  pthread_mutex_lock(&g_library_cache_lock);
  int created = 0;
  if (slot_table_insert(&g_library_contexts, (uintptr_t)library, (uintptr_t)ctx, &created) == NULL) {
    library_cache_warn_full_locked();
  }
  pthread_mutex_unlock(&g_library_cache_lock);
}

static void library_cost_record(CUlibrary library, CUdevice device, size_t growth) {
  if (growth == 0) return;
  pthread_mutex_lock(&g_library_cache_lock);
  int created = 0;
  library_cost_entry_t *e =
      (library_cost_entry_t *)slot_table_insert(&g_library_costs, (uintptr_t)library, (uintptr_t)device, &created);
  if (e == NULL) {
    library_cache_warn_full_locked();
  } else if (created || growth > e->growth) {
    e->growth = growth;
  }
  pthread_mutex_unlock(&g_library_cache_lock);
}

static void library_unload_forget(CUlibrary library) {
  if (library == NULL) return;
  pthread_mutex_lock(&g_library_cache_lock);
  slot_table_retire_if(&g_library_kernels, library_cache_of_kernel_library, library);
  slot_table_retire_if(&g_library_costs, library_cache_of_library_key, library);
  slot_table_retire_if(&g_library_contexts, library_cache_of_library_key, library);
  pthread_mutex_unlock(&g_library_cache_lock);
}

static int library_used_bytes(int host_index, size_t *used) {
  return get_used_gpu_memory_by_host_index(host_index, used) == 0;
}

typedef enum {
  LIBRARY_CALL_DIRECT,    /* call the driver without holding the device lock */
  LIBRARY_CALL_LOCKED,    /* call the driver with the device lock held */
  LIBRARY_CALL_REFUSED,   /* clear the caller's outputs and return OOM */
} library_call_action_t;

typedef struct {
  gpu_device_lock_t lock;
  CUlibrary library;
  CUcontext ctx;
  CUdevice device;
  int host_index;
  int lock_held;
  int mark_resident;
  int before_ok;
  size_t before;
} library_call_t;

static int library_call_context(CUlibrary library, CUcontext *ctx, CUdevice *device,
                                int *host_index) {
  if (library == NULL) return 0;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, ctx) != CUDA_SUCCESS ||
      *ctx == NULL ||
      CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, device) != CUDA_SUCCESS) {
    return 0;
  }
  *host_index = get_host_device_index_by_cuda_device(*device);
  return *host_index >= 0;
}

static library_call_action_t library_call_begin(library_call_t *c, CUlibrary library,
                                                CUcontext ctx, CUdevice device, int host_index,
                                                const char *what) {
  int resident = 0, known = 0;
  size_t cost = 0;
  c->lock = (gpu_device_lock_t)GPU_DEVICE_LOCK_INITIALIZER;
  c->library = library;
  c->ctx = ctx;
  c->device = device;
  c->host_index = host_index;
  c->lock_held = 0;
  c->mark_resident = 0;
  c->before_ok = 0;
  c->before = 0;

  if (!get_device_flag(host_index, memory_limit)) {
    c->mark_resident = 1;
    return LIBRARY_CALL_DIRECT;
  }

  library_cache_state(library, device, ctx, &resident, &known, &cost);
  if (resident) return LIBRARY_CALL_DIRECT;

  /* The lock serializes the admission decision with every allocation hook. It
   * is held across this call only for a fresh context, so the learned cost
   * still matches what the driver takes; the much longer module load already
   * runs outside the lock. Re-read the cache after taking it: another thread
   * may have loaded this context or learned the cost while we waited. */
  lock_gpu_device(&c->lock, host_index);
  c->lock_held = 1;
  library_cache_state(library, device, ctx, &resident, &known, &cost);
  if (resident) {
    unlock_gpu_device(&c->lock);
    c->lock_held = 0;
    return LIBRARY_CALL_DIRECT;
  }

  if (known &&
      prepare_memory_allocation(device, cost, 0, &host_index, &c->lock) == MEMORY_PATH_OOM) {
    metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
    LOGGER(VERBOSE, "%s refused: device %d lacks %zu bytes for a fresh context", what, device, cost);
    unlock_gpu_device(&c->lock);
    c->lock_held = 0;
    return LIBRARY_CALL_REFUSED;
  }
  c->host_index = host_index;
  c->mark_resident = 1;
  c->before_ok = library_used_bytes(host_index, &c->before);
  return LIBRARY_CALL_LOCKED;
}

static void library_call_finish(library_call_t *c, CUresult ret) {
  if (c->lock_held) {
    /* The driver can materialize before rejecting an invalid name or index.
     * Record any positive growth even when the call failed, otherwise a
     * fresh context whose first call failed would keep the cost unknown and
     * let the next fresh context grow unchecked. Residency still requires a
     * successful call: a failed call gives no reliable proof that all of the
     * library's device state is usable. */
    size_t after = 0;
    int after_ok = library_used_bytes(c->host_index, &after);
    /* Zero growth is also what delayed NVML reporting looks like; do not
     * turn missing evidence into a cached zero cost. */
    if (c->before_ok && after_ok && after > c->before) {
      library_cost_record(c->library, c->device, after - c->before);
    }
  }
  if (ret == CUDA_SUCCESS) {
    if (c->mark_resident) library_resident_add(c->library, c->ctx);
  } else if (ret == CUDA_ERROR_OUT_OF_MEMORY && c->lock_held) {
    metrics_record_oom(c->host_index, METRICS_OOM_DRIVER_RETURN);
  }
  if (c->lock_held) {
    unlock_gpu_device(&c->lock);
    c->lock_held = 0;
  }
}

/* Creating a context, loading a module and raising a context limit take device memory
 * inside the driver: nothing tells how much beforehand, and no pointer comes back to
 * charge. NVML counts it once the call returns, so the limit is checked then, and what
 * went past it is undone. Memory the driver only takes later (a module loaded lazily, a
 * context's first launch) is not seen here; NVML counts it for the next allocation. */
typedef struct {
  CUdevice device;
  int host_index;
  int limited;
  size_t used;   /* the container's, before the call */
} driver_growth_t;

static void driver_growth_begin(driver_growth_t *g, CUdevice device) {
  g->device = device;
  g->used = 0;
  g->host_index = get_host_device_index_by_cuda_device(device);
  g->limited = g->host_index >= 0 && get_device_flag(g->host_index, memory_limit);
  if (g->limited) get_used_gpu_memory((void *)&g->used, device);
}

/* After the call: whether the container is past its limit and uses more than before.
 * Without growth the call is not to blame (a module that fits in what its context
 * already has), and refusing it would not free anything. Returns with the lock held. */
static int driver_growth_over_limit(const driver_growth_t *g, gpu_device_lock_t *lock) {
  int host_index = -1;
  if (!g->limited ||
      prepare_memory_allocation(g->device, 0, 0, &host_index, lock) != MEMORY_PATH_OOM) {
    return 0;
  }
  size_t used = 0;
  get_used_gpu_memory((void *)&used, g->device);
  if (used <= g->used) return 0;
  metrics_record_oom(host_index, METRICS_OOM_TOTAL_LIMIT);
  return 1;
}

/* The same with a lock of its own, for what may compile or wait for long: the lock is
 * taken neither across the driver call nor for undoing it. Checking under it is enough:
 * of this call and a concurrent allocation, the later check sees both. */
static int driver_growth_refused(const driver_growth_t *g) {
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  int refused = driver_growth_over_limit(g, &lock);
  unlock_gpu_device(&lock);
  return refused;
}

static CUresult ctx_created(const driver_growth_t *g, CUcontext *pctx, CUresult ret) {
  if (ret != CUDA_SUCCESS || !driver_growth_refused(g)) return ret;
  LOGGER(VERBOSE, "context refused: device %d is past its memory limit with it", g->device);
  CUresult undone = CUDA_FIND_ENTRY(cuda_library_entry, cuCtxDestroy_v2)
      ? CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxDestroy_v2, *pctx)
      : CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxDestroy, *pctx);
  if (unlikely(undone != CUDA_SUCCESS)) {
    LOGGER(WARNING, "a refused context could not be destroyed, return: %d", undone);
    return ret;
  }
  *pctx = NULL;
  return CUDA_ERROR_OUT_OF_MEMORY;
}

CUresult _cuCtxCreate(CUcontext *pctx, unsigned int flags, CUdevice dev) {
  CUresult ret;
  driver_growth_t g;
  driver_growth_begin(&g, dev);
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuCtxCreate_v2))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxCreate_v2, pctx, flags, dev);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuCtxCreate))){
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxCreate, pctx, flags, dev);
  } else {
    ret = CUDA_ERROR_NOT_FOUND;
  }
  return ctx_created(&g, pctx, ret);
}

CUresult cuCtxCreate_v2(CUcontext *pctx, unsigned int flags, CUdevice dev) {
  return _cuCtxCreate(pctx, flags, dev);
}

CUresult cuCtxCreate(CUcontext *pctx, unsigned int flags, CUdevice dev) {
  return _cuCtxCreate(pctx, flags, dev);
}

CUresult cuCtxCreate_v3(CUcontext *pctx, CUexecAffinityParam *paramsArray,
                        int numParams, unsigned int flags, CUdevice dev) {
  driver_growth_t g;
  driver_growth_begin(&g, dev);
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxCreate_v3, pctx, paramsArray,
                                  numParams, flags, dev);
  return ctx_created(&g, pctx, ret);
}

CUresult cuCtxCreate_v4(CUcontext *pctx, CUctxCreateParams *ctxCreateParams,
                        unsigned int flags, CUdevice dev) {
  driver_growth_t g;
  driver_growth_begin(&g, dev);
  /* ABI-conflict new-ABI wrapper: must NOT fall back to cuCtxCreate_v2.
   * If host libcuda.so is too old for _v4, return CUDA_ERROR_NOT_SUPPORTED
   * rather than dereferencing NULL or calling a differently-shaped ABI. */
  CUresult ret = CUDA_ENTRY_CHECK_STRICT(cuda_library_entry, cuCtxCreate_v4, pctx,
                                         ctxCreateParams, flags, dev);
  return ctx_created(&g, pctx, ret);
}

/* A green context takes memory on dev, even if another context is current.
 * The driver retains the primary context; destroying the green context
 * releases that reference without changing the caller's current context. */
CUresult cuGreenCtxCreate(CUgreenCtx *pctx, CUdevResourceDesc desc,
                          CUdevice dev, unsigned int flags) {
  driver_growth_t g;
  driver_growth_begin(&g, dev);
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuGreenCtxCreate, pctx, desc, dev, flags);
  if (ret != CUDA_SUCCESS || !driver_growth_refused(&g)) return ret;
  LOGGER(VERBOSE, "green context refused: device %d is past its memory limit with it", dev);
  CUresult undone = CUDA_INTERNAL_CHECK(cuda_library_entry, cuGreenCtxDestroy, *pctx);
  if (unlikely(undone != CUDA_SUCCESS)) {
    LOGGER(WARNING, "a refused green context could not be destroyed, return: %d", undone);
    return ret;
  }
  *pctx = NULL;
  return CUDA_ERROR_OUT_OF_MEMORY;
}

/* Only the retain that creates the primary context takes memory. */
CUresult cuDevicePrimaryCtxRetain(CUcontext *pctx, CUdevice dev) {
  driver_growth_t g = {0};
  int host_index = primary_ctx_lock(dev);
  if (primary_ctx_active(dev) != 1) driver_growth_begin(&g, dev);
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuDevicePrimaryCtxRetain, pctx, dev);
  if (ret == CUDA_SUCCESS && driver_growth_refused(&g)) {
    LOGGER(VERBOSE, "primary context refused: device %d is past its memory limit with it", dev);
    CUresult undone = real_primary_ctx_release(dev);
    if (unlikely(undone != CUDA_SUCCESS)) {
      LOGGER(WARNING, "a refused primary context could not be released, return: %d", undone);
    } else {
      *pctx = NULL;
      ret = CUDA_ERROR_OUT_OF_MEMORY;
    }
  }
  primary_ctx_unlock(host_index);
  return ret;
}

static void driver_growth_begin_current(driver_growth_t *g) {
  CUdevice device;
  memset(g, 0, sizeof(*g));
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device) == CUDA_SUCCESS) {
    driver_growth_begin(g, device);
  }
}

static CUresult module_loaded(const driver_growth_t *g, CUmodule *module, CUresult ret) {
  if (ret != CUDA_SUCCESS || !driver_growth_refused(g)) return ret;
  LOGGER(VERBOSE, "module refused: device %d is past its memory limit with it", g->device);
  CUresult undone = CUDA_INTERNAL_CHECK(cuda_library_entry, cuModuleUnload, *module);
  if (unlikely(undone != CUDA_SUCCESS)) {
    LOGGER(WARNING, "a refused module could not be unloaded, return: %d", undone);
    return ret;
  }
  *module = NULL;
  return CUDA_ERROR_OUT_OF_MEMORY;
}

CUresult cuModuleLoad(CUmodule *module, const char *fname) {
  driver_growth_t g;
  driver_growth_begin_current(&g);
  return module_loaded(&g, module, CUDA_ENTRY_CHECK(cuda_library_entry, cuModuleLoad, module, fname));
}

CUresult cuModuleLoadData(CUmodule *module, const void *image) {
  driver_growth_t g;
  driver_growth_begin_current(&g);
  return module_loaded(&g, module, CUDA_ENTRY_CHECK(cuda_library_entry, cuModuleLoadData, module, image));
}

CUresult cuModuleLoadDataEx(CUmodule *module, const void *image,
                            unsigned int numOptions, CUjit_option *options,
                            void **optionValues) {
  driver_growth_t g;
  driver_growth_begin_current(&g);
  return module_loaded(&g, module, CUDA_ENTRY_CHECK(cuda_library_entry, cuModuleLoadDataEx, module,
                                                    image, numOptions, options, optionValues));
}

CUresult cuModuleLoadFatBinary(CUmodule *module, const void *fatCubin) {
  driver_growth_t g;
  driver_growth_begin_current(&g);
  return module_loaded(&g, module, CUDA_ENTRY_CHECK(cuda_library_entry, cuModuleLoadFatBinary, module,
                                                    fatCubin));
}

/* A library load may make code resident on devices other than the current
 * context's device. Sample every mapped quota slot before calling CUDA. */
static void library_load_begin(driver_growth_t growth[MAX_DEVICE_COUNT], CUlibrary *library) {
  if (library == NULL || capture_maybe_open() ||
      !CUDA_FIND_ENTRY(cuda_library_entry, cuLibraryUnload)) return;
  int count = 0;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGetCount, &count) != CUDA_SUCCESS) return;
  for (int ordinal = 0; ordinal < count; ordinal++) {
    CUdevice device;
    if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGet, &device, ordinal) != CUDA_SUCCESS) continue;
    int host_index = get_host_device_index_by_cuda_device(device);
    if (host_index < 0 || host_index >= MAX_DEVICE_COUNT || growth[host_index].limited ||
        !get_device_flag(host_index, memory_limit)) continue;
    driver_growth_t *sample = &growth[host_index];
    sample->device = device;
    sample->host_index = host_index;
    sample->limited = library_used_bytes(host_index, &sample->used);
  }
}

static CUresult library_load_finish(const driver_growth_t growth[MAX_DEVICE_COUNT],
                                    CUlibrary *library, CUresult ret) {
  if (ret != CUDA_SUCCESS || library == NULL || *library == NULL) return ret;
  /* Recheck one device under its own lock at a time, and unload with no
   * device lock held. The new library owns the residency on every device. */
  int refused = 0;
  for (int i = 0; i < MAX_DEVICE_COUNT; i++) {
    refused |= driver_growth_refused(&growth[i]);
  }
  if (!refused) return ret;
  CUresult undo = CUDA_INTERNAL_CHECK(cuda_library_entry, cuLibraryUnload, *library);
  if (undo != CUDA_SUCCESS) {
    LOGGER(WARNING, "could not unload an over-limit CUDA library: %d", undo);
    return ret;
  }
  *library = NULL;
  return CUDA_ERROR_OUT_OF_MEMORY;
}

CUresult cuLibraryLoadData(CUlibrary *library, const void *code,
                           CUjit_option *jitOptions, void **jitOptionsValues, unsigned int numJitOptions,
                           CUlibraryOption *libraryOptions, void **libraryOptionValues, unsigned int numLibraryOptions) {
  driver_growth_t growth[MAX_DEVICE_COUNT] = {0};
  library_load_begin(growth, library);
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryLoadData, library, code,
                                 jitOptions, jitOptionsValues, numJitOptions, libraryOptions,
                                 libraryOptionValues, numLibraryOptions);
  return library_load_finish(growth, library, ret);
}

CUresult cuLibraryLoadFromFile(CUlibrary *library, const char *fileName,
                               CUjit_option *jitOptions, void **jitOptionsValues, unsigned int numJitOptions,
                               CUlibraryOption *libraryOptions, void **libraryOptionValues, unsigned int numLibraryOptions) {
  driver_growth_t growth[MAX_DEVICE_COUNT] = {0};
  library_load_begin(growth, library);
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryLoadFromFile, library, fileName,
                                 jitOptions, jitOptionsValues, numJitOptions, libraryOptions,
                                 libraryOptionValues, numLibraryOptions);
  return library_load_finish(growth, library, ret);
}

CUresult cuLibraryGetKernel(CUkernel *pKernel, CUlibrary library, const char *name) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetKernel, pKernel, library, name);
  if (ret == CUDA_SUCCESS && pKernel != NULL && *pKernel != NULL && library != NULL) {
    library_kernel_bind(*pKernel, library);
  }
  return ret;
}

CUresult cuLibraryUnload(CUlibrary library) {
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryUnload, library);
  if (ret == CUDA_SUCCESS) library_unload_forget(library);
  return ret;
}

CUresult cuKernelGetFunction(CUfunction *pFunc, CUkernel kernel) {
  if (unlikely(pFunc == NULL || kernel == NULL)) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuKernelGetFunction, pFunc, kernel);
  }
  CUlibrary library = library_kernel_resolve(kernel);
  if (library == NULL) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuKernelGetFunction, pFunc, kernel);
  }
  CUcontext ctx = NULL;
  CUdevice device;
  int host_index = -1;
  if (!library_call_context(library, &ctx, &device, &host_index)) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuKernelGetFunction, pFunc, kernel);
  }
  library_call_t c;
  if (library_call_begin(&c, library, ctx, device, host_index, "kernel function") ==
      LIBRARY_CALL_REFUSED) {
    *pFunc = NULL;
    return CUDA_ERROR_OUT_OF_MEMORY;
  }
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuKernelGetFunction, pFunc, kernel);
  library_call_finish(&c, ret);
  return ret;
}

CUresult cuLibraryGetGlobal(CUdeviceptr *dptr, size_t *bytes, CUlibrary library, const char *name) {
  if (unlikely(library == NULL || name == NULL || (dptr == NULL && bytes == NULL))) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetGlobal, dptr, bytes, library, name);
  }
  CUcontext ctx = NULL;
  CUdevice device;
  int host_index = -1;
  if (!library_call_context(library, &ctx, &device, &host_index)) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetGlobal, dptr, bytes, library, name);
  }
  library_call_t c;
  if (library_call_begin(&c, library, ctx, device, host_index, "library global") ==
      LIBRARY_CALL_REFUSED) {
    if (dptr != NULL) *dptr = 0;
    if (bytes != NULL) *bytes = 0;
    return CUDA_ERROR_OUT_OF_MEMORY;
  }
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetGlobal, dptr, bytes, library, name);
  library_call_finish(&c, ret);
  return ret;
}

CUresult cuKernelGetParamInfo(CUkernel kernel, size_t paramIndex,
                              size_t *paramOffset, size_t *paramSize) {
  if (unlikely(kernel == NULL || paramOffset == NULL)) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuKernelGetParamInfo,
                            kernel, paramIndex, paramOffset, paramSize);
  }
  CUlibrary library = library_kernel_resolve(kernel);
  if (library == NULL) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuKernelGetParamInfo,
                            kernel, paramIndex, paramOffset, paramSize);
  }
  CUcontext ctx = NULL;
  CUdevice device;
  int host_index = -1;
  if (!library_call_context(library, &ctx, &device, &host_index)) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuKernelGetParamInfo,
                            kernel, paramIndex, paramOffset, paramSize);
  }
  library_call_t c;
  if (library_call_begin(&c, library, ctx, device, host_index, "kernel parameter info") ==
      LIBRARY_CALL_REFUSED) {
    *paramOffset = 0;
    if (paramSize != NULL) *paramSize = 0;
    return CUDA_ERROR_OUT_OF_MEMORY;
  }
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuKernelGetParamInfo,
                                  kernel, paramIndex, paramOffset, paramSize);
  library_call_finish(&c, ret);
  return ret;
}

CUresult cuLibraryGetModule(CUmodule *pMod, CUlibrary library) {
  if (unlikely(pMod == NULL || library == NULL)) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetModule, pMod, library);
  }
  CUcontext ctx = NULL;
  CUdevice device;
  int host_index = -1;
  if (!library_call_context(library, &ctx, &device, &host_index)) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetModule, pMod, library);
  }
  library_call_t c;
  if (library_call_begin(&c, library, ctx, device, host_index, "library module") ==
      LIBRARY_CALL_REFUSED) {
    *pMod = NULL;
    return CUDA_ERROR_OUT_OF_MEMORY;
  }
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuLibraryGetModule, pMod, library);
  library_call_finish(&c, ret);
  return ret;
}

/* Raising CU_LIMIT_STACK_SIZE makes the driver back the new stack for every thread the
 * device can hold, gigabytes for a large one. The driver may also wait for prior work
 * in the calling context, so a per-device mutex serializes limit setters and graph
 * stack transactions. Keep the device lock only for the post-call growth check;
 * neither the initial setter nor its restore holds it while waiting in the driver.
 * Reset in child_after_fork because a parent thread may hold it at fork. Lowering a
 * limit is never refused. */
static void ctx_limit_after_fork(void) {
  pthread_mutex_init(&g_launch_stack_debt_lock, NULL);
  slot_table_abandon(&g_launch_stack_debts);
  g_launch_stack_debt_count = 0;
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  memset(g_heap_async_streams, 0, sizeof(g_heap_async_streams));
  g_heap_capture_epoch = 0;
  g_heap_async_untracked = 0;
  g_heap_async_sequence = 0;
  g_heap_unfenced_active = 0;
  g_heap_unfenced_epoch = 0;
#endif
  for (int i = 0; i < MAX_DEVICE_COUNT; i++) {
    pthread_mutex_init(&g_ctx_limit_lock[i], NULL);
  }
}

CUresult cuCtxSetLimit(CUlimit limit, size_t value) {
  driver_growth_t g = {0};
  CUdevice device;
  size_t old = 0;
  int raised = 0;
  int host_index = -1;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device) == CUDA_SUCCESS) {
    host_index = get_host_device_index_by_cuda_device(device);
  }
  if (host_index < 0 || !get_device_flag(host_index, memory_limit)) {
    return CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxSetLimit, limit, value);
  }
  pthread_mutex_lock(&g_ctx_limit_lock[host_index]);
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  CUcontext ctx = NULL;
  size_t refused_limit;
#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
  if (limit == CU_LIMIT_MALLOC_HEAP_SIZE && heap_ledger_enabled()) {
    CUresult result = heap_ledger_profile(host_index) ? heap_ledger_set(host_index, value)
                                                     : CUDA_ERROR_NOT_SUPPORTED;
    pthread_mutex_unlock(&g_ctx_limit_lock[host_index]);
    pthread_setcancelstate(cancel_state, NULL);
    return result;
  }
#endif
  if (limit == CU_LIMIT_STACK_SIZE &&
      __atomic_load_n(&g_launch_stack_debt_count, __ATOMIC_ACQUIRE) &&
      CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &ctx) == CUDA_SUCCESS &&
      launch_stack_debt_get(ctx, &refused_limit) && value > refused_limit &&
      !launch_stack_debt_recover(ctx, refused_limit)) {
    pthread_mutex_unlock(&g_ctx_limit_lock[host_index]);
    pthread_setcancelstate(cancel_state, NULL);
    return CUDA_ERROR_OUT_OF_MEMORY;
  }
  CUresult known = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetLimit, &old, limit);
  raised = known == CUDA_SUCCESS && value > old;
  if (raised) driver_growth_begin(&g, device);
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuCtxSetLimit, limit, value);
  if (ret == CUDA_SUCCESS && raised && driver_growth_refused(&g)) {
    LOGGER(VERBOSE, "context limit %d refused: device %d is past its memory limit at %zu", limit, device, value);
    CUresult undone = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxSetLimit, limit, old);
    if (unlikely(undone != CUDA_SUCCESS)) {
      LOGGER(WARNING, "context limit %d could not be put back to %zu, return: %d", limit, old, undone);
    } else {
      ret = CUDA_ERROR_OUT_OF_MEMORY;
    }
  }
  pthread_mutex_unlock(&g_ctx_limit_lock[host_index]);
  pthread_setcancelstate(cancel_state, NULL);
  return ret;
}

static CUresult launch_stack_begin(launch_stack_t *stack, CUfunction function,
                                   const CUlaunchConfig *config, int ptsz, int cooperative,
                                   void **params, void **extra) {
  memset(stack, 0, sizeof(*stack));
  if (function == NULL || config == NULL) return CUDA_SUCCESS;
  int supported = config->numAttrs == 0 && (params == NULL || extra == NULL);
  int preflight = supported && !capture_maybe_open();
  if (!preflight && !__atomic_load_n(&g_launch_stack_debt_count, __ATOMIC_ACQUIRE)) return CUDA_SUCCESS;

  CUcontext current = NULL;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &current) != CUDA_SUCCESS) {
    return CUDA_SUCCESS;
  }
  CUcontext target = current;
  if (config->hStream != NULL && config->hStream != CU_STREAM_LEGACY &&
      config->hStream != CU_STREAM_PER_THREAD) {
    CUstream stream = config->hStream;
    int capturing = 1;
    /* Keep capture announcement out of the status/ownership lookup. An older
     * driver can invalidate the capture just by querying its stream context. */
    if (pthread_rwlock_tryrdlock(&g_capture_gate) == 0) {
      capturing = __atomic_load_n(&g_capture_beginning, __ATOMIC_ACQUIRE) ||
                  stream_is_capturing(stream, ptsz);
      if (!capturing) target = stream_context(stream, ptsz);
      pthread_rwlock_unlock(&g_capture_gate);
    }
    if (capturing) {
      /* An unregistered stream can belong to a different context, including
       * during an unrelated capture's startup. Only inspect pending state. */
      target = capture_reg_stream_origin(stream, ptsz).ctx;
      if (target != NULL) {
        return launch_stack_debt_get(target, &stack->old_limit)
                   ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS;
      }
    }
    if (target == NULL) {
      return __atomic_load_n(&g_launch_stack_debt_count, __ATOMIC_ACQUIRE)
                 ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS;
    }
  }
  if (target == NULL) return CUDA_SUCCESS;
  int pushed = target != current;
  if (pushed && _cuCtxPushCurrent(target) != CUDA_SUCCESS) return CUDA_SUCCESS;

  CUdevice device;
  CUresult ret = CUDA_SUCCESS;
  int cancel_disabled = 0;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, &device) != CUDA_SUCCESS) goto done;
  int host_index = get_host_device_index_by_cuda_device(device);
  if (host_index < 0 || host_index >= MAX_DEVICE_COUNT || !get_device_flag(host_index, memory_limit)) goto done;

  int local = 0;
  if (preflight && CUDA_INTERNAL_CHECK(cuda_library_entry, cuFuncGetAttribute, &local,
                                      CU_FUNC_ATTRIBUTE_LOCAL_SIZE_BYTES, function) != CUDA_SUCCESS) {
    local = 0;
  }
  if (local <= 0 && !launch_stack_debt_get(target, &stack->old_limit)) goto done;

  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &stack->cancel_state);
  cancel_disabled = 1;
  pthread_mutex_lock(&g_ctx_limit_lock[host_index]);
  size_t refused_limit;
  int recovering = launch_stack_debt_get(target, &refused_limit);
  if (recovering) {
    if (!launch_stack_debt_recover(target, refused_limit)) {
      ret = CUDA_ERROR_OUT_OF_MEMORY;
      goto unlock;
    }
    if (!preflight && supported && !capture_maybe_open() &&
        CUDA_INTERNAL_CHECK(cuda_library_entry, cuFuncGetAttribute, &local,
                            CU_FUNC_ATTRIBUTE_LOCAL_SIZE_BYTES, function) != CUDA_SUCCESS) {
      local = 0;
    }
  }
  if (local <= 0) goto unlock;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetLimit, &stack->old_limit,
                          CU_LIMIT_STACK_SIZE) != CUDA_SUCCESS) {
    goto unlock;
  }
  /* A concurrent setter can lower even an adequate stack before submission. */
  if ((size_t)local <= stack->old_limit) goto submit;

  int attr = 0;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuFuncGetAttribute, &attr,
                          CU_FUNC_ATTRIBUTE_MAX_DYNAMIC_SHARED_SIZE_BYTES, function) != CUDA_SUCCESS ||
      attr < 0 || config->sharedMemBytes > (unsigned int)attr) {
    goto unlock;
  }
  unsigned int dimensions[] = {config->blockDimX, config->blockDimY, config->blockDimZ,
                               config->gridDimX, config->gridDimY, config->gridDimZ};
  CUdevice_attribute dimension_attributes[] = {
      CU_DEVICE_ATTRIBUTE_MAX_BLOCK_DIM_X, CU_DEVICE_ATTRIBUTE_MAX_BLOCK_DIM_Y,
      CU_DEVICE_ATTRIBUTE_MAX_BLOCK_DIM_Z, CU_DEVICE_ATTRIBUTE_MAX_GRID_DIM_X,
      CU_DEVICE_ATTRIBUTE_MAX_GRID_DIM_Y, CU_DEVICE_ATTRIBUTE_MAX_GRID_DIM_Z};
  for (size_t i = 0; i < sizeof(dimensions) / sizeof(dimensions[0]); i++) {
    if (dimensions[i] == 0 ||
        CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGetAttribute, &attr,
                            dimension_attributes[i], device) != CUDA_SUCCESS ||
        attr <= 0 || dimensions[i] > (unsigned int)attr) {
      goto unlock;
    }
  }
  int threads = 0;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuFuncGetAttribute, &threads,
                          CU_FUNC_ATTRIBUTE_MAX_THREADS_PER_BLOCK, function) != CUDA_SUCCESS ||
      threads <= 0 || (uint64_t)config->blockDimX * config->blockDimY * config->blockDimZ >
          (uint64_t)threads) {
    goto unlock;
  }

  if (cooperative) {
    int blocks, sm_count;
    int block_size = config->blockDimX * config->blockDimY * config->blockDimZ;
    uint64_t grid_size = (uint64_t)config->gridDimX * config->gridDimY * config->gridDimZ;
    if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGetAttribute, &attr,
                            CU_DEVICE_ATTRIBUTE_COOPERATIVE_LAUNCH, device) != CUDA_SUCCESS || !attr ||
        CUDA_INTERNAL_CHECK(cuda_library_entry, cuDeviceGetAttribute, &sm_count,
                            CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, device) != CUDA_SUCCESS ||
        CUDA_INTERNAL_CHECK(cuda_library_entry, cuOccupancyMaxActiveBlocksPerMultiprocessor,
                            &blocks, function, block_size, (size_t)config->sharedMemBytes) != CUDA_SUCCESS ||
        grid_size > (uint64_t)blocks * sm_count) goto unlock;
  }

  driver_growth_t growth;
  driver_growth_begin(&growth, device);
  if (!launch_stack_debt_reserve(target, stack->old_limit)) {
    ret = CUDA_ERROR_OUT_OF_MEMORY;
    goto unlock;
  }
  if (pthread_rwlock_tryrdlock(&g_capture_gate) != 0) goto skip_raise;
  if (capture_maybe_open() || stream_is_capturing(config->hStream, ptsz)) {
    pthread_rwlock_unlock(&g_capture_gate);
    goto skip_raise;
  }
  ret = CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxSetLimit, CU_LIMIT_STACK_SIZE, (size_t)local);
  pthread_rwlock_unlock(&g_capture_gate);
  if (ret == CUDA_SUCCESS) {
    /* Admission can take the quota lock and trim a Graph pool. The trim can
     * take the capture gate itself, so run admission outside that gate. */
    if (driver_growth_refused(&growth)) {
      if (launch_stack_restore(stack->old_limit)) launch_stack_debt_forget(target);
      ret = CUDA_ERROR_OUT_OF_MEMORY;
      goto unlock;
    }
    launch_stack_debt_forget(target);
    stack->raised = 1;
    goto submit;
  }
  launch_stack_debt_forget(target);
  if (ret != CUDA_ERROR_OUT_OF_MEMORY) ret = CUDA_SUCCESS;
  goto unlock;

skip_raise:
  launch_stack_debt_forget(target);
  if (recovering) ret = CUDA_ERROR_OUT_OF_MEMORY;
unlock:
  pthread_mutex_unlock(&g_ctx_limit_lock[host_index]);
  goto done;
submit:
  stack->context = target;
  stack->host_index = host_index;
done:
  if (pushed) {
    CUcontext popped = NULL;
    _cuCtxPopCurrent(&popped);
  }
  if (cancel_disabled && stack->context == NULL) {
    pthread_setcancelstate(stack->cancel_state, NULL);
  }
  return ret;
}

static void launch_stack_end(launch_stack_t *stack, CUresult result) {
  if (stack->context == NULL) return;
  if (stack->raised && result != CUDA_SUCCESS) {
    if (_cuCtxPushCurrent(stack->context) == CUDA_SUCCESS) {
      launch_stack_restore(stack->old_limit);
      CUcontext popped;
      _cuCtxPopCurrent(&popped);
    } else {
      LOGGER(WARNING, "could not enter launch context to restore its stack");
    }
  }
  pthread_mutex_unlock(&g_ctx_limit_lock[stack->host_index]);
}

CUresult _cuMemHostRegister(void *p, size_t bytesize, unsigned int Flags) {
  driver_growth_t g;
  driver_growth_begin_current(&g);
  CUresult ret = CUDA_ERROR_NOT_FOUND;
  if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemHostRegister_v2))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemHostRegister_v2, p, bytesize, Flags);
  } else if (likely(CUDA_FIND_ENTRY(cuda_library_entry, cuMemHostRegister))) {
    ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemHostRegister, p, bytesize, Flags);
  }
  if (ret == CUDA_SUCCESS && driver_growth_refused(&g)) {
    CUresult undo = CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemHostUnregister, p);
    if (undo == CUDA_SUCCESS) return CUDA_ERROR_OUT_OF_MEMORY;
    LOGGER(WARNING, "could not undo over-limit host registration, return: %d", undo);
  }
  return ret;
}

CUresult cuMemHostRegister_v2(void *p, size_t bytesize, unsigned int Flags) {
  return _cuMemHostRegister(p, bytesize, Flags);
}

CUresult cuMemHostRegister(void *p, size_t bytesize, unsigned int Flags) {
  return _cuMemHostRegister(p, bytesize, Flags);
}

CUresult cuMemHostAlloc(void **pp, size_t bytesize, unsigned int Flags) {
  driver_growth_t g;
  driver_growth_begin_current(&g);
  CUresult ret = CUDA_ENTRY_CHECK(cuda_library_entry, cuMemHostAlloc, pp, bytesize, Flags);
  if (ret == CUDA_SUCCESS && driver_growth_refused(&g)) {
    CUresult undo = CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemFreeHost, *pp);
    if (undo == CUDA_SUCCESS) {
      *pp = NULL;
      return CUDA_ERROR_OUT_OF_MEMORY;
    }
    LOGGER(WARNING, "could not free an over-limit host allocation, return: %d", undo);
  }
  return ret;
}


/* At exit, for telling a table that is large from one that keeps growing. No lock:
 * this may run from a signal handler, and a torn reading of two counters is fine. */
void log_graph_table_stats(void) {
  LOGGER(VERBOSE, "table stats: cost capacity=%zu count=%zu, capture capacity=%zu count=%zu, "
                  "pool capacity=%zu count=%zu, held capacity=%zu count=%zu, "
                  "running capacity=%zu count=%zu",
         g_graph_cost.capacity, g_graph_cost.count, g_capture_reg.capacity, g_capture_reg.count,
         g_pool_dev.capacity, g_pool_dev.count, g_graph_held.capacity, g_graph_held.count,
         g_graph_running.capacity, g_graph_running.count);
}
