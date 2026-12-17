/*
Copyright 2025-2026 coldzerofear

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    https://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

#include "include/hook.h"
#include "include/metrics.h"

#include <sched.h>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdio.h>
#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

/* Built at runtime from session_path(SESSION_LOCK_DIR), NOT concatenated from
 * TMP_DIR at compile time: the directory moves per session, and a fixed
 * "/tmp/.vgpu_lock/..." would point somewhere ensure_create_lock_dir() never
 * creates. open() would then fail, lock_gpu_device() would return -1, and
 * every caller carries on unlocked -- so the budget check that this lock
 * exists to serialise would run with no mutual exclusion at all. */
#define LOCK_FILE_FORMAT "%s/vgpu_%d.lock"
/* Spin parameters for lock_gpu_device(). The critical section it guards is
 * ~1-3ms (two NVML process enumerations plus the real driver allocation);
 * waiters are the other processes of the same container, since the lock
 * file lives under the container's own /tmp.
 *
 * This fixes TAIL LATENCY, not throughput -- a waiter resets to the minimum
 * interval after every acquire, so the lock already stays highly utilised.
 * The failure case is a waiter that loses a few handoffs in a row: it
 * climbs to the backoff cap and then polls far slower than newly arrived
 * contenders, so it keeps losing and can ride all the way to
 * LOCK_TIMEOUT_MS while neighbours get served. Two fixes: the cap is sized
 * to the critical section (not 10x it), and past SPIN_AGING_MS a waiter
 * resets to the minimum interval instead of continuing to back off, putting
 * a long waiter ahead of any newcomer. Measured on a synthetic 2ms critical
 * section: worst-case observed wait dropped from ~3s to ~0.2s, with both
 * the floor and the aging rule load-bearing for that improvement.
 *
 * Cost: a retry is one fcntl on a descriptor opened once outside the loop,
 * a fraction of a percent of a core even under contention. The first few
 * attempts yield rather than sleep, since the fast path can release in
 * microseconds; the 200us floor matches the kernel's default timer slack,
 * below which a shorter sleep buys nothing but syscalls. */
#define SPIN_YIELD_ATTEMPTS  4
#define SPIN_INTERVAL_MIN_US 200
#define SPIN_INTERVAL_MAX_US 1000
#define SPIN_AGING_MS        50
#define LOCK_TIMEOUT_MS      10000

#define GET_DEVICE_LOCK_OFFSET(device_index) \
  offsetof(device_util_t, devices[device_index].lock_byte)

#define GET_VMEMORY_LOCK_OFFSET(device_index) \
  offsetof(device_vmemory_t, devices[device_index].lock_byte)

/* The per-device byte-range locks on the shared sm-util/vmem files use OFD
 * (Open File Description) locks instead of classic process-associated locks.
 * Classic POSIX locks release when the process closes ANY fd on the inode,
 * so a caller holding locks on several device bytes could have one
 * unlock/close silently drop a sibling device's still-held lock. OFD locks
 * are owned by the open file description instead, so an unrelated close
 * never touches them, while still conflicting across fds and processes.
 * Requires Linux >= 3.15; the fallbacks below cover older kernels.
 * lock_gpu_device() also uses OFD for a different reason: intra-process
 * mutual exclusion, which a classic per-process lock can't give (fds of one
 * process never conflict), closing a TOCTOU race between threads of the
 * same container allocating on the same device. */
#ifndef F_OFD_SETLK
#define F_OFD_SETLK 37
#endif
#ifndef F_OFD_SETLKW
#define F_OFD_SETLKW 38
#endif

/* Prefer OFD locks; fall back to classic POSIX locks at runtime when the
 * kernel rejects them with EINVAL. A classic F_UNLCK doesn't release an OFD
 * lock and vice versa, but that never mixes here: a kernel either supports
 * OFD for every call or falls back for every call, so acquire and release
 * always stay in one family. */
/* Not static: loader.c's sm_node region builder reuses it rather than growing a
 * second locking primitive. Stays out of .dynsym via the linker version script. */
int ofd_fcntl(int fd, int wait, struct flock *fl) {
  int ret = fcntl(fd, wait ? F_OFD_SETLKW : F_OFD_SETLK, fl);
  if (ret != -1 || errno != EINVAL) return ret;
  return fcntl(fd, wait ? F_SETLKW : F_SETLK, fl); /* legacy kernels */
}

/* CLOCK_MONOTONIC, not gettimeofday(): the spin below measures a duration, and a
 * CLOCK_REALTIME step (NTP slew/step, container clock sync) would otherwise make
 * the 10s timeout fire early or stretch arbitrarily. Already used elsewhere in
 * this library (cuda_hook.c), so it adds no link-time requirement. */
static uint64_t elapsed_time_ns(const struct timespec *start,
                                const struct timespec *end) {
  int64_t sec = (int64_t)(end->tv_sec - start->tv_sec);
  int64_t nsec = (int64_t)(end->tv_nsec - start->tv_nsec);
  return (uint64_t)(sec * 1000000000LL + nsec);
}

/* Wait out one failed acquire, then pick the next interval.
 *
 * The sleep is clamped to the time left before the deadline so the timeout
 * never overshoots by a full interval.
 *
 * A signal that cuts nanosleep(2) short just means the caller retries sooner;
 * the interval update is tied to a failed acquire, not to a completed sleep,
 * so no EINTR handling is needed. */
static void backoff_spin(long *interval_us, int attempt, long elapsed_ms,
                         long remaining_ms) {
  if (attempt < SPIN_YIELD_ATTEMPTS) {
    sched_yield();
    return;
  }

  long us = *interval_us;
  long remaining_us = remaining_ms * 1000;
  if (remaining_us < us) us = remaining_us;
  if (likely(us > 0)) {
    struct timespec ts = {
      .tv_sec = 0,
      .tv_nsec = us * 1000,
    };
    nanosleep(&ts, NULL);
  }

  if (elapsed_ms >= SPIN_AGING_MS) {
    /* Aged in. Back at the minimum, this waiter now polls at least as often as
     * any newcomer, so it stops losing every handoff to freshly arrived
     * contenders. See the note on fairness above. */
    *interval_us = SPIN_INTERVAL_MIN_US;
    return;
  }
  *interval_us <<= 1;
  if (*interval_us > SPIN_INTERVAL_MAX_US) {
    *interval_us = SPIN_INTERVAL_MAX_US;
  }
}

/* Idempotent directory create. mkdir(2) is an atomic kernel syscall, so
 * concurrent callers resolve cleanly: at most one wins with 0, the rest get
 * EEXIST, which we treat as success. This avoids a mutex on a hot path
 * (lock_gpu_device runs on every memory hook) and the held-at-fork hazard
 * a mutex there would carry. Any other errno is left to surface naturally
 * from lock_gpu_device()'s own open() call below. */
static void ensure_create_lock_dir(void) {
  if (mkdir(VGPU_LOCK_PATH, 0755) == 0) {
    /* Only on the branch that created it: an existing directory is either the
     * plugin's (already 0777) or someone else's, and neither is ours to widen. */
    relax_shared_dir_mode(VGPU_LOCK_PATH);
    return;
  }
  if (errno == EEXIST) return;
  /* fall through; lock_gpu_device's open() will surface the real error */
}

/* POSIX locks belong to the process, and a close of any fd for the
 * inode drops its locks. Reserve each device before open in POSIX mode,
 * keeping access to different devices independent. The mutex covers fd
 * registration and close so fork sees all live descriptors. It is never
 * held while backing off, taking a blocking lock or calling the driver. */
enum gpu_lock_mode {
  GPU_LOCK_UNKNOWN,
  GPU_LOCK_OFD,
  GPU_LOCK_POSIX,
};

static pthread_mutex_t g_lock_fds_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_lock_fork_once = PTHREAD_ONCE_INIT;
static int g_lock_fork_error;
static int g_initial_lock_fds[MAX_DEVICE_COUNT];
static int *g_lock_fds = g_initial_lock_fds;
static size_t g_lock_fd_count;
static size_t g_lock_fd_capacity = MAX_DEVICE_COUNT;
static unsigned long g_lock_generation;
static enum gpu_lock_mode g_gpu_lock_modes[MAX_DEVICE_COUNT];
static unsigned char g_gpu_posix_busy[MAX_DEVICE_COUNT];
static _Thread_local int g_lock_fork_cancel_state;

static pthread_mutex_t g_config_file_guard = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_watcher_file_guard = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_sm_node_file_guard = PTHREAD_MUTEX_INITIALIZER;
static void vmem_locks_after_fork(void);

static void lock_fork_prepare(void) {
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &g_lock_fork_cancel_state);
  pthread_mutex_lock(&g_lock_fds_mutex);
}

static void lock_fork_parent(void) {
  pthread_mutex_unlock(&g_lock_fds_mutex);
  pthread_setcancelstate(g_lock_fork_cancel_state, NULL);
}

static void lock_fork_child(void) {
  /* The child shares each OFD with the parent. Only close the copies;
   * an explicit unlock would release the parent's lock. Use just the fd
   * registry, since another thread's stack might not be mapped in the child. */
  for (size_t i = 0; i < g_lock_fd_count; ++i) close(g_lock_fds[i]);
  g_lock_fd_count = 0;
  g_lock_generation++;
  memset(g_gpu_lock_modes, 0, sizeof(g_gpu_lock_modes));
  memset(g_gpu_posix_busy, 0, sizeof(g_gpu_posix_busy));
  g_config_file_guard = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
  g_watcher_file_guard = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
  g_sm_node_file_guard = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
  vmem_locks_after_fork();
  lock_fork_parent();
}

static void register_lock_atfork(void) {
  g_lock_fork_error = pthread_atfork(lock_fork_prepare, lock_fork_parent, lock_fork_child);
}

static int init_lock_fork_handler(void) {
  pthread_once(&g_lock_fork_once, register_lock_atfork);
  return g_lock_fork_error;
}

/* With g_lock_fds_mutex held and cancellation disabled. */
static int track_lock_fd(int fd) {
  if (g_lock_fd_count == g_lock_fd_capacity) {
    if (g_lock_fd_capacity > SIZE_MAX / sizeof(*g_lock_fds) / 2) return -1;
    size_t capacity = 2 * g_lock_fd_capacity;
    int *fds = malloc(capacity * sizeof(*fds));
    if (fds == NULL) return -1;
    memcpy(fds, g_lock_fds, g_lock_fd_count * sizeof(*fds));
    if (g_lock_fds != g_initial_lock_fds) free(g_lock_fds);
    g_lock_fds = fds;
    g_lock_fd_capacity = capacity;
  }
  g_lock_fds[g_lock_fd_count++] = fd;
  return 0;
}

static int open_tracked_lock_fd(const char *path, int flags) {
  int fd = open(path, flags | O_CLOEXEC, 0644);
  if (fd < 0) return -1;
  if (track_lock_fd(fd) == 0) return fd;
  close(fd);
  errno = ENOMEM;
  return -1;
}

static void close_tracked_lock_fd(int fd) {
  for (size_t i = g_lock_fd_count; i > 0; --i) {
    if (g_lock_fds[i - 1] == fd) {
      g_lock_fds[i - 1] = g_lock_fds[--g_lock_fd_count];
      break;
    }
  }
  close(fd);
}

static void gpu_lock_close(void *arg) {
  gpu_device_lock_t *lock = arg;
  if (lock->fd < 0) return;
  if (lock->generation != g_lock_generation) {
    lock->fd = -1;
    lock->holds_posix_guard = 0;
    return;
  }
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  pthread_mutex_lock(&g_lock_fds_mutex);
  if (!lock->holds_posix_guard) {
    struct flock fl = {.l_type = F_UNLCK, .l_whence = SEEK_SET};
    fcntl(lock->fd, F_OFD_SETLK, &fl);
  }
  close_tracked_lock_fd(lock->fd);
  lock->fd = -1;
  if (lock->holds_posix_guard) {
    g_gpu_posix_busy[lock->device_index] = 0;
    lock->holds_posix_guard = 0;
  }
  pthread_mutex_unlock(&g_lock_fds_mutex);
  pthread_setcancelstate(cancel_state, NULL);
}

/* Returns an errno value. On the first open, probe OFD with a nonblocking
 * lock under the same mutex that protects the POSIX reservation. Once an
 * fd has been opened, further attempts reuse it. */
static int gpu_lock_attempt(gpu_device_lock_t *lock, const char *path, int *open_failed) {
  const int device_index = lock->device_index;
  struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  if (lock->fd >= 0) {
    int cmd = lock->holds_posix_guard ? F_SETLK : F_OFD_SETLK;
    return fcntl(lock->fd, cmd, &fl) == 0 ? 0 : errno;
  }

  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  pthread_mutex_lock(&g_lock_fds_mutex);
  enum gpu_lock_mode mode = g_gpu_lock_modes[device_index];
  int error = EAGAIN;
  if (!g_gpu_posix_busy[device_index]) {
    int fd = open_tracked_lock_fd(path, O_RDWR | O_CREAT);
    if (fd < 0) {
      *open_failed = 1;
      error = errno;
    } else {
      if (mode == GPU_LOCK_UNKNOWN) {
        error = fcntl(fd, F_OFD_SETLK, &fl) == 0 ? 0 : errno;
        if (error == EINVAL) {
          mode = GPU_LOCK_POSIX;
          g_gpu_lock_modes[device_index] = mode;
        } else if (error == 0 || error == EAGAIN || error == EACCES) {
          g_gpu_lock_modes[device_index] = GPU_LOCK_OFD;
        } else {
          /* A failed probe leaves the mode unresolved. Close before another
           * thread can probe and acquire a process-owned lock. */
          close_tracked_lock_fd(fd);
          fd = -1;
        }
      }
      if (fd >= 0) {
        lock->fd = fd;
        lock->generation = g_lock_generation;
      }
      if (mode == GPU_LOCK_POSIX) {
        g_gpu_posix_busy[device_index] = 1;
        lock->holds_posix_guard = 1;
      }
    }
  }
  pthread_mutex_unlock(&g_lock_fds_mutex);
  pthread_setcancelstate(cancel_state, NULL);
  pthread_testcancel();

  if (lock->fd >= 0) {
    static unsigned char relaxed[MAX_DEVICE_COUNT];
    relax_shared_file_mode_once(lock->fd, path, &relaxed[device_index]);
    if (mode != GPU_LOCK_UNKNOWN) {
      int cmd = mode == GPU_LOCK_POSIX ? F_SETLK : F_OFD_SETLK;
      error = fcntl(lock->fd, cmd, &fl) == 0 ? 0 : errno;
    }
  }
  return error;
}

int lock_gpu_device(gpu_device_lock_t *lock, int device_index) {
  if (unlikely(device_index < 0 || device_index >= MAX_DEVICE_COUNT)) {
    LOGGER(ERROR, "invalid device index %d", device_index);
    return -1;
  }
  int fork_error = init_lock_fork_handler();
  if (unlikely(fork_error != 0)) {
    LOGGER(ERROR, "cannot register GPU lock fork handler: %s", strerror(fork_error));
    return -1;
  }

  ensure_create_lock_dir();
  char lock_path[PATH_MAX];
  snprintf(lock_path, sizeof(lock_path), LOCK_FILE_FORMAT,
           session_path(SESSION_LOCK_DIR), device_index);

  struct timespec start, now;
  clock_gettime(CLOCK_MONOTONIC, &start);
  long interval_us = SPIN_INTERVAL_MIN_US;
  lock->device_index = device_index;

  pthread_cleanup_push(gpu_lock_close, lock);
  for (int attempt = 0; ; attempt++) {
    int open_failed = 0;
    int error = gpu_lock_attempt(lock, lock_path, &open_failed);
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t waited_ns = elapsed_time_ns(&start, &now);

    if (error == 0) {
      pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &lock->cancel_state);
      lock->defer_cancel = 1;
      metrics_record_lock_wait(device_index, waited_ns, 0);
      break;
    }
    if (unlikely(open_failed)) {
      LOGGER(ERROR, "cannot open lock file for device %d: %s", device_index, strerror(error));
      break;
    }
    if (unlikely(error != EACCES && error != EAGAIN && error != EINTR)) {
      LOGGER(ERROR, "lock failed for device %d: %s", device_index, strerror(error));
      break;
    }

    long elapsed_ms = (long)(waited_ns / MILLISEC);
    if (unlikely(elapsed_ms >= LOCK_TIMEOUT_MS)) {
      metrics_record_lock_wait(device_index, waited_ns, 1);
      LOGGER(ERROR, "lock timeout for device %d", device_index);
      break;
    }
    backoff_spin(&interval_us, attempt, elapsed_ms, LOCK_TIMEOUT_MS - elapsed_ms);
  }
  pthread_cleanup_pop(!lock->defer_cancel);
  return lock->fd;
}

void unlock_gpu_device(gpu_device_lock_t *lock) {
  gpu_lock_close(lock);
  if (lock->defer_cancel) {
    lock->defer_cancel = 0;
    pthread_setcancelstate(lock->cancel_state, NULL);
  }
}

/* The header and seqlock fallback both open vgpu.config. The watcher
 * has a mapping-only open as well as the per-device record locks. These
 * paths are infrequent, so guard each entire file even on OFD kernels.
 * The config seqlock fast path still performs no lock or syscall. */
static int shared_file_open(shared_file_t *file, pthread_mutex_t *guard, const char *path, int flags) {
  int fork_error = init_lock_fork_handler();
  if (unlikely(fork_error != 0)) {
    errno = fork_error;
    return -1;
  }
  pthread_mutex_lock(guard);
  file->guard = guard;
  file->generation = g_lock_generation;
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  pthread_mutex_lock(&g_lock_fds_mutex);
  file->fd = open_tracked_lock_fd(path, flags);
  int error = errno;
  pthread_mutex_unlock(&g_lock_fds_mutex);
  pthread_setcancelstate(cancel_state, NULL);
  pthread_testcancel();
  errno = error;
  return file->fd;
}

int config_file_open(shared_file_t *file, int flags) {
  return shared_file_open(file, &g_config_file_guard, CONTROLLER_CONFIG_FILE_PATH, flags);
}

int watcher_file_open(shared_file_t *file, int flags) {
  return shared_file_open(file, &g_watcher_file_guard, CONTROLLER_SM_UTIL_FILE_PATH, flags);
}

static int shared_file_lock_range(shared_file_t *file, off_t offset, off_t length, short type) {
  struct flock fl = {.l_type = type, .l_whence = SEEK_SET, .l_start = offset, .l_len = length};
  file->lock_offset = offset;
  file->lock_length = length;
  file->unlock = 1;
  return ofd_fcntl(file->fd, 1, &fl);
}

int shared_file_set_lock(shared_file_t *file, off_t offset, short type) {
  return shared_file_lock_range(file, offset, 1, type);
}

int sm_node_file_write_lock(shared_file_t *file) {
  const char *path = SM_NODE_FILE_PATH;
  /* Open without truncating. Size and initialize only under the file lock. */
  int fd = shared_file_open(file, &g_sm_node_file_guard, path, O_RDWR | O_CREAT);
  if (fd < 0) {
    LOGGER(WARNING, "can't open %s: %s", path, strerror(errno));
    return -1;
  }
  relax_shared_file_mode(fd, path);
  if (shared_file_lock_range(file, 0, 0, F_WRLCK) < 0) {
    LOGGER(WARNING, "can't lock %s: %s", path, strerror(errno));
    return -1;
  }
  return fd;
}

void shared_file_close(void *arg) {
  shared_file_t *file = arg;
  if (file->guard == NULL) return;
  if (file->generation != g_lock_generation) {
    *file = (shared_file_t)SHARED_FILE_INITIALIZER;
    return;
  }
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  if (file->fd >= 0) {
    if (file->unlock) {
      /* A mapping from this fd can keep its OFD alive after close. */
      struct flock fl = {.l_type = F_UNLCK, .l_whence = SEEK_SET,
                         .l_start = file->lock_offset, .l_len = file->lock_length};
      ofd_fcntl(file->fd, 0, &fl);
    }
    pthread_mutex_lock(&g_lock_fds_mutex);
    close_tracked_lock_fd(file->fd);
    if (file->mapping_fd >= 0) close_tracked_lock_fd(file->mapping_fd);
    pthread_mutex_unlock(&g_lock_fds_mutex);
  }
  pthread_mutex_unlock(file->guard);
  *file = (shared_file_t)SHARED_FILE_INITIALIZER;
  pthread_setcancelstate(cancel_state, NULL);
}

static int device_util_lock(shared_file_t *file, int device_index, short type) {
  if (unlikely(device_index < 0 || device_index >= MAX_DEVICE_COUNT)) {
    LOGGER(ERROR, "(SMWatcher) invalid device index %d", device_index);
    return -1;
  }
  int flags = type == F_WRLCK ? O_RDWR | O_CREAT : O_RDONLY;
  if (watcher_file_open(file, flags) < 0) {
    LOGGER(ERROR, "(SMWatcher) failed to open shared file: %s", strerror(errno));
    return -1;
  }
  if (type == F_WRLCK) {
    static unsigned char relaxed[MAX_DEVICE_COUNT];
    relax_shared_file_mode_once(file->fd, CONTROLLER_SM_UTIL_FILE_PATH, &relaxed[device_index]);
  }
  if (shared_file_set_lock(file, GET_DEVICE_LOCK_OFFSET(device_index), type) < 0) {
    LOGGER(ERROR, "(SMWatcher) fcntl lock failed for device %d: %s", device_index, strerror(errno));
    return -1;
  }
  return file->fd;
}

int device_util_read_lock(shared_file_t *file, int device_index) {
  return device_util_lock(file, device_index, F_RDLCK);
}

int device_util_write_lock(shared_file_t *file, int device_index) {
  return device_util_lock(file, device_index, F_WRLCK);
}

/* Only the seqlock's slow path calls this. */
int config_device_read_lock(shared_file_t *file, int device_index) {
  if (unlikely(device_index < 0 || device_index >= MAX_DEVICE_COUNT)) {
    LOGGER(ERROR, "(config) invalid device index %d", device_index);
    return -1;
  }
  if (config_file_open(file, O_RDONLY) < 0) {
    LOGGER(ERROR, "(config) failed to open %s: %s", CONTROLLER_CONFIG_FILE_PATH, strerror(errno));
    return -1;
  }
  if (shared_file_set_lock(file, GET_CONFIG_LOCK_OFFSET(device_index), F_RDLCK) < 0) {
    LOGGER(ERROR, "(config) fcntl read lock failed for device %d: %s", device_index, strerror(errno));
    return -1;
  }
  return file->fd;
}

/* POSIX locks are process-owned. A close on this inode can drop locks for
 * every device, so serialize the entire open-to-close interval on fallback. */
enum vmem_lock_mode {
  VMEM_LOCK_UNKNOWN,
  VMEM_LOCK_OFD,
  VMEM_LOCK_POSIX,
};

static int g_vmem_lock_mode;
static pthread_mutex_t g_vmem_posix_lock = PTHREAD_MUTEX_INITIALIZER;

static void vmem_locks_after_fork(void) {
  g_vmem_posix_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
  __atomic_store_n(&g_vmem_lock_mode, VMEM_LOCK_UNKNOWN, __ATOMIC_RELAXED);
}

static int vmem_lock(vmem_file_lock_t *file_lock, off_t offset, short type, int device_index) {
  int log_level = device_index < 0 ? WARNING : ERROR;
  int fork_error = init_lock_fork_handler();
  if (unlikely(fork_error != 0)) {
    LOGGER(log_level, "(VMemNode) cannot register lock fork handler: %s", strerror(fork_error));
    return -1;
  }
  file_lock->generation = g_lock_generation;
  /* All ledger users share one mode until fork resets the session. Probe
   * under the guard before letting any caller bypass it. */
  int mode = __atomic_load_n(&g_vmem_lock_mode, __ATOMIC_ACQUIRE);
  file_lock->offset = offset;
  if (mode != VMEM_LOCK_OFD) {
    pthread_mutex_lock(&g_vmem_posix_lock);
    file_lock->guarded = 1;
    mode = __atomic_load_n(&g_vmem_lock_mode, __ATOMIC_RELAXED);
    if (mode == VMEM_LOCK_OFD) {
      pthread_mutex_unlock(&g_vmem_posix_lock);
      file_lock->guarded = 0;
    }
  }

  int flags = type == F_WRLCK ? O_RDWR | O_CREAT : O_RDONLY;
  /* open may create an fd before delivering a pending cancellation. Record
   * ownership before re-enabling cancellation so the caller can close it. */
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  const char *path = VMEMORY_NODE_FILE_PATH;
  pthread_mutex_lock(&g_lock_fds_mutex);
  int fd = open_tracked_lock_fd(path, flags);
  int error = errno;
  file_lock->fd = fd;
  pthread_mutex_unlock(&g_lock_fds_mutex);
  pthread_setcancelstate(cancel_state, NULL);
  pthread_testcancel();
  if (fd < 0) {
    LOGGER(log_level, "(VMemNode) failed to open shared file: %s", strerror(error));
    return -1;
  }
  if (type == F_WRLCK) {
    static unsigned char relaxed[MAX_DEVICE_COUNT];
    if (device_index < 0) {
      relax_shared_file_mode(fd, VMEMORY_NODE_FILE_PATH);
    } else {
      relax_shared_file_mode_once(fd, VMEMORY_NODE_FILE_PATH, &relaxed[device_index]);
    }
  }

  struct flock lock = {.l_type = type, .l_whence = SEEK_SET, .l_start = offset, .l_len = 1};
  int rc = -1;
  if (mode != VMEM_LOCK_POSIX) {
    file_lock->unlock_cmd = F_OFD_SETLK;
    rc = fcntl(fd, F_OFD_SETLKW, &lock);
    if (mode == VMEM_LOCK_UNKNOWN) {
      if (rc == 0) {
        __atomic_store_n(&g_vmem_lock_mode, VMEM_LOCK_OFD, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_vmem_posix_lock);
        file_lock->guarded = 0;
        return fd;
      }
      if (errno == EINVAL) {
        mode = VMEM_LOCK_POSIX;
        __atomic_store_n(&g_vmem_lock_mode, mode, __ATOMIC_RELEASE);
      }
    }
  }
  if (mode == VMEM_LOCK_POSIX) {
    file_lock->unlock_cmd = F_SETLK;
    rc = fcntl(fd, F_SETLKW, &lock);
  }
  if (rc == 0) return fd;

  LOGGER(log_level, "(VMemNode) fcntl lock failed at offset %lld: %s", (long long)offset, strerror(errno));
  return -1;
}

void vmem_file_unlock(void *arg) {
  vmem_file_lock_t *file_lock = arg;
  if (file_lock->fd < 0 && !file_lock->guarded) return;
  if (file_lock->generation != g_lock_generation) {
    *file_lock = (vmem_file_lock_t)VMEM_FILE_LOCK_INITIALIZER;
    return;
  }
  /* close is itself a cancellation point. Complete both releases before
   * restoring the calling thread's cancellation state. */
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  if (file_lock->fd >= 0) {
    if (file_lock->unlock_cmd != 0) {
      struct flock lock = {.l_type = F_UNLCK, .l_whence = SEEK_SET,
                           .l_start = file_lock->offset, .l_len = 1};
      fcntl(file_lock->fd, file_lock->unlock_cmd, &lock);
    }
    pthread_mutex_lock(&g_lock_fds_mutex);
    close_tracked_lock_fd(file_lock->fd);
    /* Closing either fd drops POSIX locks on this inode. Both fd lifetimes
     * stay inside the POSIX guard, and both close after the explicit unlock. */
    if (file_lock->mapping_fd >= 0) close_tracked_lock_fd(file_lock->mapping_fd);
    pthread_mutex_unlock(&g_lock_fds_mutex);
  }
  if (file_lock->guarded) {
    pthread_mutex_unlock(&g_vmem_posix_lock);
  }
  *file_lock = (vmem_file_lock_t)VMEM_FILE_LOCK_INITIALIZER;
  pthread_setcancelstate(cancel_state, NULL);
}

int vmem_header_write_lock(vmem_file_lock_t *file_lock) {
  /* Initialization owns byte zero. Live device transactions use other bytes. */
  return vmem_lock(file_lock, 0, F_WRLCK, -1);
}

static void *map_region_with_separate_fd(const char *path, int lock_fd, int *mapping_fd, size_t size) {
  /* The mapping must use a fresh open file description. Otherwise a child
   * could inherit the mapping and pin the parent's OFD lock after a crash,
   * even after its atfork handler closes every inherited lock fd. */
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  pthread_mutex_lock(&g_lock_fds_mutex);
  int fd = open_tracked_lock_fd(path, O_RDWR);
  int error = errno;
  /* Keep this fd in the lock token so POSIX mode closes it after F_UNLCK. */
  *mapping_fd = fd;
  pthread_mutex_unlock(&g_lock_fds_mutex);
  pthread_setcancelstate(cancel_state, NULL);
  pthread_testcancel();
  if (fd < 0) {
    errno = error;
    return MAP_FAILED;
  }

  struct stat locked, mapped;
  if (fstat(lock_fd, &locked) < 0 || fstat(fd, &mapped) < 0) return MAP_FAILED;
  if (locked.st_dev != mapped.st_dev || locked.st_ino != mapped.st_ino) {
    errno = ESTALE;
    return MAP_FAILED;
  }
  return mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
}

void *vmem_header_map(vmem_file_lock_t *file_lock) {
  return map_region_with_separate_fd(VMEMORY_NODE_FILE_PATH, file_lock->fd,
                                     &file_lock->mapping_fd, VMEM_NODE_FILE_SIZE);
}

void *sm_node_file_map(shared_file_t *file) {
  return map_region_with_separate_fd(SM_NODE_FILE_PATH, file->fd,
                                     &file->mapping_fd, SM_NODE_FILE_SIZE);
}

int device_vmem_read_lock(vmem_file_lock_t *file_lock, int device_index) {
  if (unlikely(device_index < 0 || device_index >= MAX_DEVICE_COUNT)) {
    LOGGER(ERROR, "(VMemNode) invalid device index %d", device_index);
    return -1;
  }
  return vmem_lock(file_lock, GET_VMEMORY_LOCK_OFFSET(device_index), F_RDLCK, device_index);
}

int device_vmem_write_lock(vmem_file_lock_t *file_lock, int device_index) {
  if (unlikely(device_index < 0 || device_index >= MAX_DEVICE_COUNT)) {
    LOGGER(ERROR, "(VMemNode) invalid device index %d", device_index);
    return -1;
  }
  return vmem_lock(file_lock, GET_VMEMORY_LOCK_OFFSET(device_index), F_WRLCK, device_index);
}
