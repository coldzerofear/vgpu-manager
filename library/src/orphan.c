/*
 * Copyright 2026 coldzerofear
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* See include/orphan.h and docs/library_orphan_export_accounting_design.md. */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "include/hook.h"
#include "include/orphan.h"

extern int ofd_fcntl(int fd, int wait, struct flock *fl);
extern int pid_exist(int pid);

#define SENTINEL_TAG_MASK 0x7fffffffU
#define REGISTRY_LOCK_TRIES 200
#define REGISTRY_LOCK_WAIT_NS 500000L
#define FDINFO_LINE_MAX 512
#define REPORTED_PIDS 16

/* One mutex for everything process-local here, including every use of the
 * registry file lock, so that at most one lock descriptor exists at a time --
 * which is what lets the fork child get rid of an inherited one. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
/* Readers may map concurrently, but none may close an fd while the process
 * holds a POSIX record lock on the registry. */
static pthread_rwlock_t g_registry_fds = PTHREAD_RWLOCK_INITIALIZER;
static pthread_once_t g_atfork_once = PTHREAD_ONCE_INIT;
static orphan_registry_t *g_map;        /* the registry, mapped writable by an exporter */
static const orphan_registry_t *g_view; /* the registry, mapped read-only by a checker */
static int g_lock_fd = -1;       /* the registry lock descriptor, while held */
static int g_epfd = -1;          /* our own epoll instance */
static uint64_t g_sentinel;
static int g_slot = -1;
static uint32_t g_last_group;
static unsigned long g_fdinfo_reads;
static int g_map_failure_logged;
static unsigned long g_unwatched[ORPHAN_UNWATCHED_REASONS];
static int g_unwatched_logged[ORPHAN_UNWATCHED_REASONS];
static int g_reported[REPORTED_PIDS];

/* The exportable objects of this process, under g_lock. */
typedef struct {
  int kind;
  uint64_t object;
  uint32_t host_index;
  uint32_t group; /* 0 until first exported */
  uint64_t bytes;
} tracked_t;
static tracked_t *g_tracked;
static size_t g_tracked_count, g_tracked_cap;
/* g_tracked_count, readable without the lock: the release hook's fast path */
static size_t g_tracked_live;

/* The child shares the parent's epoll instance and slot and must use neither;
 * the inherited numbers stay open, they belong to the application now. The
 * mapping is dropped too: a lupine child is moved to another session after the
 * fork, and the registry path moves with it. */
static void child_after_fork_reset(void) {
  pthread_mutex_init(&g_lock, NULL);
  g_registry_fds = (pthread_rwlock_t)PTHREAD_RWLOCK_INITIALIZER;
  if (g_lock_fd >= 0) {
    close(g_lock_fd);
    g_lock_fd = -1;
  }
  g_epfd = -1;
  g_slot = -1;
  g_sentinel = 0;
  g_map = NULL;
  g_view = NULL;
  g_map_failure_logged = 0;
  memset(g_unwatched, 0, sizeof(g_unwatched));
  memset(g_unwatched_logged, 0, sizeof(g_unwatched_logged));
  memset(g_reported, 0, sizeof(g_reported));
  /* the parent's objects: not this process's to release (the copy leaks) */
  g_tracked = NULL;
  g_tracked_count = g_tracked_cap = 0;
  g_tracked_live = 0;
}

/* Registered on first use: the library has no constructors. */
static void register_atfork(void) { (void)pthread_atfork(NULL, NULL, child_after_fork_reset); }

static int lock(void) {
  int cancel_state;
  /* Registry operations may sleep in fcntl retry or read procfs while
   * holding g_lock. Let them finish the transaction and release both locks. */
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  pthread_once(&g_atfork_once, register_atfork);
  pthread_mutex_lock(&g_lock);
  return cancel_state;
}

static void unlock(int cancel_state) {
  pthread_mutex_unlock(&g_lock);
  pthread_setcancelstate(cancel_state, NULL);
}

/* ---- pure functions ------------------------------------------------------- */

int orphan_encode(uint32_t host_index, uint64_t bytes, uint32_t group, uint64_t *data) {
  if (host_index > ORPHAN_MAX_HOST_INDEX || group == 0 || bytes == 0) {
    return -1;
  }
  uint64_t pages = bytes / ORPHAN_PAGE_BYTES + (bytes % ORPHAN_PAGE_BYTES != 0);
  if (pages > ORPHAN_MAX_PAGES) {
    return -1;
  }
  *data = (1ULL << 63) | ((uint64_t)host_index << 58) | (pages << 32) | group;
  return 0;
}

int orphan_decode(uint64_t data, orphan_registration_t *out) {
  uint32_t group = (uint32_t)data;
  if ((data >> 63) == 0 || group == 0) {
    return 0;
  }
  out->host_index = (uint32_t)(data >> 58) & 31U;
  out->group = group;
  out->bytes = ((data >> 32) & ORPHAN_MAX_PAGES) * ORPHAN_PAGE_BYTES;
  return 1;
}

uint64_t orphan_sentinel(uint32_t tag) {
  tag &= SENTINEL_TAG_MASK;
  return (uint64_t)(tag ? tag : 1U) << 32;
}

int orphan_parse_fdinfo_line(const char *line, uint64_t *data) {
  if (strncmp(line, "tfd:", 4) != 0) {
    return 0;
  }
  const char *p = strstr(line, "data:");
  if (p == NULL) {
    return -1;
  }
  p += 5;
  while (*p == ' ' || *p == '\t') {
    p++;
  }
  if (!isxdigit((unsigned char)*p)) {
    return -1;
  }
  char *end = NULL;
  errno = 0;
  unsigned long long v = strtoull(p, &end, 16);
  if (errno != 0 || end == p || (*end != '\0' && !isspace((unsigned char)*end))) {
    return -1;
  }
  *data = v;
  return 1;
}

uint64_t orphan_cap(uint64_t orphan, uint64_t device_used, uint64_t attributed) {
  uint64_t unattributed = device_used > attributed ? device_used - attributed : 0;
  return orphan < unattributed ? orphan : unattributed;
}

/* ---- reading an epoll's fdinfo -------------------------------------------- */

typedef struct {
  uint32_t group;
  uint64_t bytes;
} live_t;

typedef struct {
  live_t *items;
  size_t count, capacity;
  int has_sentinel;
} live_set_t;

static int live_push(live_set_t *set, uint32_t group, uint64_t bytes) {
  if (set->count == set->capacity) {
    size_t capacity = set->capacity ? set->capacity * 2 : 64;
    live_t *grown = realloc(set->items, capacity * sizeof(*grown));
    if (grown == NULL) {
      return -1;
    }
    set->items = grown;
    set->capacity = capacity;
  }
  set->items[set->count++] = (live_t){group, bytes};
  return 0;
}

/* The live memory registrations of /proc/<pid>/fdinfo/<epfd> on host_index
 * (all devices when host_index < 0), and whether the sentinel is there.
 * Returns 0, or -errno; -EPROTO for a registration line that cannot be read. */
static int read_epoll(int pid, int epfd, uint64_t sentinel, int host_index, live_set_t *set) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/fdinfo/%d", pid, epfd);
  __atomic_add_fetch(&g_fdinfo_reads, 1, __ATOMIC_RELAXED);
  FILE *f = fopen(path, "re");
  if (f == NULL) {
    return -errno;
  }
  char line[FDINFO_LINE_MAX];
  int result = 0;
  errno = 0;
  while (fgets(line, sizeof(line), f) != NULL) {
    uint64_t data;
    int kind = orphan_parse_fdinfo_line(line, &data);
    if (kind < 0) {
      result = -EPROTO;
      break;
    }
    if (kind == 0) {
      continue;
    }
    if (data == sentinel) {
      set->has_sentinel = 1;
      continue;
    }
    orphan_registration_t reg;
    if (orphan_decode(data, &reg) && (host_index < 0 || reg.host_index == (uint32_t)host_index) &&
        live_push(set, reg.group, reg.bytes) != 0) {
      result = -ENOMEM;
      break;
    }
  }
  if (result == 0 && ferror(f)) {
    result = errno ? -errno : -EIO;
  }
  fclose(f);
  return result;
}

/* ---- the registry file ---------------------------------------------------- */

/* Both with g_lock held. Bounded: a holder that stopped (SIGSTOP) must not hang
 * every allocation of the container. A read lock needs no write access, so a
 * checker that may only read the registry still takes it. */
/* 0; REGISTRY_UNOPENABLE when the file cannot be opened (a permission or fd
 * problem, Q-28 reason REGISTRY); REGISTRY_LOCK_HELD when the lock is not had
 * within the bound (reason LOCK). */
#define REGISTRY_UNOPENABLE (-1)
#define REGISTRY_LOCK_HELD (-2)
static int registry_file_lock(int type) {
  pthread_rwlock_wrlock(&g_registry_fds);
  int fd = open(ORPHAN_FILE_PATH, (type == F_RDLCK ? O_RDONLY : O_RDWR) | O_CLOEXEC);
  if (fd < 0) {
    pthread_rwlock_unlock(&g_registry_fds);
    return REGISTRY_UNOPENABLE;
  }
  for (int i = 0; i < REGISTRY_LOCK_TRIES; i++) {
    struct flock fl = {.l_type = (short)type, .l_whence = SEEK_SET};
    if (ofd_fcntl(fd, 0, &fl) == 0) {
      g_lock_fd = fd;
      return 0;
    }
    if (errno != EAGAIN && errno != EACCES && errno != EINTR) {
      break;
    }
    struct timespec ts = {0, REGISTRY_LOCK_WAIT_NS};
    nanosleep(&ts, NULL);
  }
  close(fd);
  pthread_rwlock_unlock(&g_registry_fds);
  return REGISTRY_LOCK_HELD;
}

/* Unlocked explicitly: the registry is mapped through a locked descriptor, and
 * the mapping keeps that open file description -- and its OFD lock -- alive
 * after close(). The fork child, by contrast, must only close its copy:
 * unlocking would release the parent's lock. */
static void registry_file_unlock(void) {
  if (g_lock_fd >= 0) {
    struct flock fl = {.l_type = F_UNLCK, .l_whence = SEEK_SET};
    (void)ofd_fcntl(g_lock_fd, 0, &fl);
    close(g_lock_fd);
    g_lock_fd = -1;
    pthread_rwlock_unlock(&g_registry_fds);
  }
}

static int header_ok(const orphan_registry_t *map) {
  return map->magic == ORPHAN_REGISTRY_MAGIC && map->layout_version == ORPHAN_REGISTRY_VERSION &&
         map->region_size == sizeof(*map) && map->slot_count == ORPHAN_SLOTS;
}

/* Also reached without g_lock, from the checking side. */
static void map_failed_once(void) {
  if (__atomic_exchange_n(&g_map_failure_logged, 1, __ATOMIC_RELAXED) == 0) {
    LOGGER(WARNING, "can't use the orphaned export registry %s: %s", ORPHAN_FILE_PATH,
           strerror(errno));
  }
}

/* Exporting side only: creates the registry if need be, checks its header and
 * maps it writable. g_lock held. */
static orphan_registry_t *registry_map_locked(int *reason) {
  *reason = ORPHAN_UNWATCHED_REGISTRY;
  if (g_map != NULL) {
    return g_map;
  }
  /* the plugin mounts the vmem directory; make it where it does not */
  if (mkdir(VMEMORY_NODE_PATH, 0755) == 0) {
    relax_shared_dir_mode(VMEMORY_NODE_PATH);
  }
  orphan_registry_t *map = NULL;
  int fd = open(ORPHAN_FILE_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
  if (fd < 0) {
    goto FAILED;
  }
  relax_shared_file_mode(fd, ORPHAN_FILE_PATH);
  close(fd);
  int locked = registry_file_lock(F_WRLCK);
  if (locked != 0) {
    *reason = locked == REGISTRY_LOCK_HELD ? ORPHAN_UNWATCHED_LOCK : ORPHAN_UNWATCHED_REGISTRY;
    goto FAILED;
  }
  struct stat st;
  if (fstat(g_lock_fd, &st) != 0 ||
      (st.st_size < ORPHAN_REGISTRY_FILE_SIZE &&
       ftruncate(g_lock_fd, ORPHAN_REGISTRY_FILE_SIZE) != 0)) {
    goto UNLOCK;
  }
  void *m = mmap(NULL, ORPHAN_REGISTRY_FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_lock_fd, 0);
  if (m == MAP_FAILED) {
    goto UNLOCK;
  }
  map = m;
  if (map->magic == 0) {
    map->layout_version = ORPHAN_REGISTRY_VERSION;
    map->region_size = sizeof(*map);
    map->slot_count = ORPHAN_SLOTS;
    __atomic_store_n(&map->magic, ORPHAN_REGISTRY_MAGIC, __ATOMIC_RELEASE);
  } else if (!header_ok(map)) {
    munmap(m, ORPHAN_REGISTRY_FILE_SIZE);
    map = NULL;
  }
UNLOCK:
  registry_file_unlock();
FAILED:
  if (map == NULL) {
    return NULL; /* logged once per reason by the caller (unwatched) */
  }
  __atomic_store_n(&g_map, map, __ATOMIC_RELEASE);
  return map;
}

/* Checking side: maps the registry read-only, or returns NULL when it does not
 * exist yet, is still being set up, or is not one of this layout. The fd
 * guard lets cold readers run together and excludes record-lock users. */
static const orphan_registry_t *registry_map_readonly(void) {
  pthread_once(&g_atfork_once, register_atfork);
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  pthread_rwlock_rdlock(&g_registry_fds);
  int fd = open(ORPHAN_FILE_PATH, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    int error = errno;
    pthread_rwlock_unlock(&g_registry_fds);
    pthread_setcancelstate(cancel_state, NULL);
    errno = error;
    if (errno != ENOENT) {
      map_failed_once();
    }
    return NULL;
  }
  void *m = MAP_FAILED;
  struct stat st;
  if (fstat(fd, &st) != 0) {
    map_failed_once();
  } else if (st.st_size >= ORPHAN_REGISTRY_FILE_SIZE) { /* else still being sized */
    m = mmap(NULL, ORPHAN_REGISTRY_FILE_SIZE, PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
      map_failed_once();
    }
  }
  close(fd);
  pthread_rwlock_unlock(&g_registry_fds);
  if (m == MAP_FAILED) {
    pthread_setcancelstate(cancel_state, NULL);
    return NULL;
  }
  const orphan_registry_t *candidate = m;
  if (__atomic_load_n(&candidate->magic, __ATOMIC_ACQUIRE) == 0) {
    munmap(m, ORPHAN_REGISTRY_FILE_SIZE); /* an exporter is setting it up */
    pthread_setcancelstate(cancel_state, NULL);
    return NULL;
  }
  if (!header_ok(candidate)) {
    munmap(m, ORPHAN_REGISTRY_FILE_SIZE);
    errno = EPROTO;
    map_failed_once();
    pthread_setcancelstate(cancel_state, NULL);
    return NULL;
  }
  pthread_setcancelstate(cancel_state, NULL);
  return candidate;
}

/* Checking side: the registry as this process can see it, without side
 * effects. Opened read-only, never created, truncated or locked for writing;
 * a registry that does not exist yet -- or is still being set up -- is "no
 * orphans" and is not remembered, so the next call looks again (one open).
 * The mapping, once made, is kept: afterwards the answer costs no system call.
 * Only publishing it takes g_lock. The fd guard is released before that
 * step, since record-lock users take it while holding g_lock. */
static const orphan_registry_t *registry_view(void) {
  const orphan_registry_t *map = __atomic_load_n(&g_map, __ATOMIC_ACQUIRE);
  if (likely(map != NULL)) {
    return map;
  }
  map = __atomic_load_n(&g_view, __ATOMIC_ACQUIRE);
  if (likely(map != NULL)) {
    return map;
  }
  const orphan_registry_t *mine = registry_map_readonly();
  if (mine == NULL) {
    return NULL;
  }
  int cancel_state = lock();
  map = g_map != NULL ? g_map : g_view;
  if (map == NULL) {
    map = mine;
    mine = NULL;
    __atomic_store_n(&g_view, map, __ATOMIC_RELEASE);
  }
  if (mine != NULL) munmap((void *)mine, ORPHAN_REGISTRY_FILE_SIZE);
  unlock(cancel_state);
  return map;
}

/* ---- exporting side ------------------------------------------------------- */

uint32_t orphan_new_group(void) {
  uint32_t g;
  do {
    g = __atomic_add_fetch(&g_last_group, 1, __ATOMIC_RELAXED);
  } while (g == 0);
  return g;
}

/* Is g_epfd still our instance? The application may have closed it and the
 * number may name something else by now. *live, when asked for, is the number
 * of memory registrations it holds. */
static int instance_alive_locked(size_t *live) {
  if (g_epfd < 0) {
    return 0;
  }
  live_set_t set = {0};
  int r = read_epoll((int)getpid(), g_epfd, g_sentinel, -1, &set);
  if (live != NULL) {
    *live = set.count;
  }
  free(set.items);
  return r == 0 && set.has_sentinel;
}

/* *sentinel_fd: the eventfd that carries the sentinel, which the instance keeps
 * open for as long as it lives; the caller only needs it to undo a failure. */
static int instance_create_locked(int *sentinel_fd) {
  int ep = epoll_create1(EPOLL_CLOEXEC);
  if (ep < 0) {
    return -errno;
  }
  /* kept open for as long as the instance: closing it removes the sentinel */
  int ev = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (ev < 0) {
    int err = errno;
    close(ep);
    return -err;
  }
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  uint64_t sentinel =
      orphan_sentinel((uint32_t)now.tv_nsec ^ ((uint32_t)now.tv_sec << 20) ^ ((uint32_t)getpid() << 8));
  struct epoll_event e = {.events = 0, .data.u64 = sentinel};
  if (epoll_ctl(ep, EPOLL_CTL_ADD, ev, &e) != 0) {
    int err = errno;
    close(ev);
    close(ep);
    return -err;
  }
  g_epfd = ep;
  g_sentinel = sentinel;
  *sentinel_fd = ev;
  return 0;
}

/* Puts our instance into a slot: the one we hold, else the first one that is
 * free or whose process is gone. */
static int slot_claim_locked(orphan_registry_t *map) {
  int locked = registry_file_lock(F_WRLCK);
  if (locked != 0) {
    return locked == REGISTRY_LOCK_HELD ? -EBUSY : -EIO;
  }
  int pid = (int)getpid(), index = -1;
  if (g_slot >= 0 && map->slots[g_slot].pid == pid) {
    index = g_slot;
  }
  for (int i = 0; index < 0 && i < ORPHAN_SLOTS; i++) {
    int owner = map->slots[i].pid;
    if (owner == 0 || owner == pid || pid_exist(owner) != 0) {
      index = i;
    }
  }
  if (index < 0) {
    registry_file_unlock();
    return -ENOSPC;
  }
  orphan_slot_t *s = &map->slots[index];
  if (s->pid == 0) {
    __atomic_add_fetch(&map->active_slots, 1, __ATOMIC_RELEASE);
  }
  /* never lowered: the checking side reads [0, high_water) */
  if ((uint32_t)index >= __atomic_load_n(&map->high_water, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&map->high_water, (uint32_t)index + 1, __ATOMIC_RELEASE);
  }
  __atomic_store_n(&s->pid, 0, __ATOMIC_RELEASE);
  s->epfd = g_epfd;
  s->sentinel = g_sentinel;
  s->released_count = 0;
  s->overflow = 0;
  memset(s->released, 0, sizeof(s->released));
  __atomic_store_n(&s->pid, pid, __ATOMIC_RELEASE);
  g_slot = index;
  registry_file_unlock();
  return 0;
}

/* Q-28: the registry could not take the export, for a reason that is not the
 * fd's. Let through -- the limit guards against accidental overuse, and a job
 * that cannot share its memory gains nothing from that -- counted, and an
 * ERROR once per reason and process so that it is seen without flooding. */
static void unwatched(int reason) {
  static const char *const what[ORPHAN_UNWATCHED_REASONS] = {
      [ORPHAN_UNWATCHED_REGISTRY] = "the registry cannot be created or mapped",
      [ORPHAN_UNWATCHED_LOCK] = "the registry lock is held by another process",
      [ORPHAN_UNWATCHED_SLOTS] = "every registry slot is held by a live process",
      [ORPHAN_UNWATCHED_INSTANCE] = "no epoll instance could be created",
      [ORPHAN_UNWATCHED_WATCHES] = "the kernel's epoll watch limit or memory is exhausted",
  };
  __atomic_add_fetch(&g_unwatched[reason], 1, __ATOMIC_RELAXED);
  if (__atomic_exchange_n(&g_unwatched_logged[reason], 1, __ATOMIC_RELAXED) == 0) {
    LOGGER(ERROR, "exported memory not watched, export let through: %s (%s); "
                  "released memory exported this way is not charged; further cases are only counted",
           what[reason], ORPHAN_FILE_PATH);
  }
}

int orphan_epoll_error_is_fd(int err) {
  /* ENOSPC: fs.epoll.max_user_watches, shared by every process of the uid;
   * ENOMEM: kernel memory. Anything else (EPERM: not pollable, EBADF, ...)
   * is about the fd. */
  return err != ENOSPC && err != ENOMEM;
}

unsigned long orphan_unwatched_count(int reason) {
  if (reason < 0 || reason >= ORPHAN_UNWATCHED_REASONS) {
    return 0;
  }
  return __atomic_load_n(&g_unwatched[reason], __ATOMIC_RELAXED);
}

int orphan_export_register(int fd, uint32_t host_index, uint64_t bytes, uint32_t group) {
  uint64_t data;
  if (orphan_encode(host_index, bytes, group, &data) != 0) {
    return -EINVAL;
  }
  if (fcntl(fd, F_GETFD) < 0) {
    return -errno;
  }
  int result = 0, reason = ORPHAN_UNWATCHED_REGISTRY;
  size_t live = 0;
  int cancel_state = lock();
  orphan_registry_t *map = registry_map_locked(&reason);
  if (map == NULL) {
    result = ORPHAN_UNWATCHED;
  } else if (!instance_alive_locked(&live)) {
    if (g_epfd >= 0) {
      /* R-6: the application closed our epoll fd or reused its number */
      LOGGER(WARNING, "export epoll fd %d is no longer ours, earlier exports are no longer charged",
             g_epfd);
    }
    int sentinel_fd = -1;
    if (instance_create_locked(&sentinel_fd) != 0) {
      result = ORPHAN_UNWATCHED;
      reason = ORPHAN_UNWATCHED_INSTANCE;
    } else {
      result = slot_claim_locked(map);
      if (result != 0) {
        /* unpublished: drop it, and build a fresh one next time */
        close(sentinel_fd);
        close(g_epfd);
        g_epfd = -1;
      }
    }
  } else if (g_slot < 0 || map->slots[g_slot].pid != (int)getpid()) {
    result = slot_claim_locked(map);
  } else if (live == 0 && map->slots[g_slot].overflow) {
    /* nothing left alive, so nothing the overflow could still stand for: start
     * clean, or the memory about to be registered would count as released */
    result = slot_claim_locked(map);
  }
  if (result == -EBUSY || result == -ENOSPC || result == -EIO) {
    reason = result == -EBUSY   ? ORPHAN_UNWATCHED_LOCK
             : result == -EIO   ? ORPHAN_UNWATCHED_REGISTRY
                                : ORPHAN_UNWATCHED_SLOTS;
    result = ORPHAN_UNWATCHED;
  }
  if (result == 0) {
    /* the fd's own registration: a failure here is the fd's, and refused */
    struct epoll_event e = {.events = 0, .data.u64 = data};
    if (epoll_ctl(g_epfd, EPOLL_CTL_ADD, fd, &e) != 0 &&
        (errno != EEXIST || epoll_ctl(g_epfd, EPOLL_CTL_MOD, fd, &e) != 0)) {
      result = -errno;
      if (!orphan_epoll_error_is_fd(errno)) { /* the kernel's limits, not the fd */
        reason = ORPHAN_UNWATCHED_WATCHES;
        result = ORPHAN_UNWATCHED;
      }
    }
  }
  unlock(cancel_state);
  if (result == ORPHAN_UNWATCHED) {
    unwatched(reason);
  } else if (result != 0) {
    LOGGER(WARNING, "exported fd %d (%llu bytes on device %u) is not watched: %s", fd,
           (unsigned long long)bytes, host_index, strerror(-result));
  }
  return result;
}

static int has_group(const live_set_t *set, uint32_t group) {
  for (size_t i = 0; i < set->count; i++) {
    if (set->items[i].group == group) {
      return 1;
    }
  }
  return 0;
}

/* Drops released groups with no registration left; with nothing alive at all
 * the slot is clean again, overflow included. g_lock and the file lock held. */
static void compact_released_locked(orphan_slot_t *s) {
  live_set_t set = {0};
  if (read_epoll((int)getpid(), g_epfd, g_sentinel, -1, &set) == 0 && set.has_sentinel) {
    if (set.count == 0) {
      s->released_count = 0;
      s->overflow = 0;
    } else {
      uint32_t kept = 0;
      for (uint32_t i = 0; i < s->released_count && i < ORPHAN_RELEASED; i++) {
        if (has_group(&set, s->released[i])) {
          s->released[kept++] = s->released[i];
        }
      }
      s->released_count = kept;
    }
  }
  free(set.items);
}

void orphan_export_released(uint32_t group) {
  if (group == 0) {
    return;
  }
  int cancel_state = lock();
  orphan_registry_t *map = g_map;
  /* nothing to record when nothing is registered in a live instance of ours */
  if (map == NULL || g_slot < 0 || map->slots[g_slot].pid != (int)getpid() ||
      !instance_alive_locked(NULL)) {
    unlock(cancel_state);
    return;
  }
  if (registry_file_lock(F_WRLCK) != 0) {
    LOGGER(WARNING, "can't lock %s, released memory of group %u is not charged", ORPHAN_FILE_PATH,
           group);
    unlock(cancel_state);
    return;
  }
  orphan_slot_t *s = &map->slots[g_slot];
  if (s->released_count >= ORPHAN_RELEASED || s->overflow) {
    compact_released_locked(s);
  }
  uint32_t i = 0;
  while (i < s->released_count && s->released[i] != group) {
    i++;
  }
  if (i == s->released_count) {
    if (s->released_count < ORPHAN_RELEASED) {
      s->released[s->released_count] = group;
      __atomic_store_n(&s->released_count, s->released_count + 1, __ATOMIC_RELEASE);
    } else {
      s->overflow = 1;
    }
  }
  registry_file_unlock();
  unlock(cancel_state);
}

/* ---- exportable objects of this process --------------------------------- */

/* g_lock held. */
static tracked_t *tracked_find_locked(int kind, uint64_t object) {
  for (size_t i = 0; i < g_tracked_count; i++) {
    if (g_tracked[i].kind == kind && g_tracked[i].object == object) {
      return &g_tracked[i];
    }
  }
  return NULL;
}

int orphan_track(int kind, uint64_t object, uint32_t host_index, uint64_t bytes) {
  int result = 0;
  int cancel_state = lock();
  /* a handle value the driver reuses after a release it did not tell us of */
  tracked_t *t = tracked_find_locked(kind, object);
  if (t == NULL && g_tracked_count == g_tracked_cap) {
    size_t cap = g_tracked_cap ? g_tracked_cap * 2 : 16;
    tracked_t *grown = realloc(g_tracked, cap * sizeof(*grown));
    if (grown == NULL) {
      result = -ENOMEM;
    } else {
      g_tracked = grown;
      g_tracked_cap = cap;
    }
  }
  if (result == 0) {
    if (t == NULL) {
      t = &g_tracked[g_tracked_count++];
    }
    *t = (tracked_t){.kind = kind, .object = object, .host_index = host_index, .bytes = bytes};
    __atomic_store_n(&g_tracked_live, g_tracked_count, __ATOMIC_RELEASE);
  }
  unlock(cancel_state);
  if (result != 0) {
    LOGGER(WARNING, "exportable allocation of %llu bytes on device %u is not tracked: %s",
           (unsigned long long)bytes, host_index, strerror(-result));
  }
  return result;
}

int orphan_track_exported(int kind, uint64_t object, int fd) {
  int cancel_state = lock();
  tracked_t *t = tracked_find_locked(kind, object);
  if (t == NULL) {
    unlock(cancel_state);
    LOGGER(DETAIL, "exported fd %d of an object not tracked (kind %d), not watched", fd, kind);
    return -ENOENT;
  }
  if (t->group == 0) {
    t->group = orphan_new_group();
  }
  tracked_t copy = *t;
  unlock(cancel_state);
  return orphan_export_register(fd, copy.host_index, copy.bytes, copy.group);
}

int orphan_export_refused(int kind, uint64_t object, int fd) {
  int result = orphan_track_exported(kind, object, fd);
  /* watched; not ours to track; or let through for a reason that is not the
   * fd's (Q-28: ORPHAN_UNWATCHED, already counted and logged) */
  if (result >= 0 || result == -ENOENT) {
    return 0;
  }
  LOGGER(ERROR, "export of fd %d refused: it cannot be watched (%s)", fd, strerror(-result));
  close(fd);
  return 1;
}

void orphan_track_released(int kind, uint64_t object) {
  if (__atomic_load_n(&g_tracked_live, __ATOMIC_ACQUIRE) == 0) {
    return;
  }
  int cancel_state = lock();
  tracked_t *t = tracked_find_locked(kind, object);
  uint32_t group = 0;
  if (t != NULL) {
    group = t->group;
    *t = g_tracked[--g_tracked_count];
    __atomic_store_n(&g_tracked_live, g_tracked_count, __ATOMIC_RELEASE);
  }
  unlock(cancel_state);
  if (group != 0) {
    orphan_export_released(group);
  }
}

size_t orphan_tracked(void) { return __atomic_load_n(&g_tracked_live, __ATOMIC_ACQUIRE); }

/* ---- accounting side ------------------------------------------------------ */

int orphan_registry_active(void) {
  const orphan_registry_t *map = registry_view();
  return map != NULL && __atomic_load_n(&map->active_slots, __ATOMIC_ACQUIRE) != 0;
}

/* Once per pid, so that a standing condition does not flood the log. */
static int first_report(int pid) {
  for (int i = 0; i < REPORTED_PIDS; i++) {
    int seen = __atomic_load_n(&g_reported[i], __ATOMIC_RELAXED);
    if (seen == pid) {
      return 0;
    }
    if (seen == 0) {
      __atomic_store_n(&g_reported[i], pid, __ATOMIC_RELAXED);
      return 1;
    }
  }
  return 0;
}

static int by_group(const void *a, const void *b) {
  uint32_t x = ((const live_t *)a)->group, y = ((const live_t *)b)->group;
  return (x > y) - (x < y);
}

static int is_released(const orphan_slot_t *s, uint32_t group) {
  if (s->overflow) {
    return 1;
  }
  for (uint32_t i = 0; i < s->released_count && i < ORPHAN_RELEASED; i++) {
    if (s->released[i] == group) {
      return 1;
    }
  }
  return 0;
}

static uint64_t slot_orphans(const orphan_slot_t *s, int host_index) {
  /* nothing released, nothing that could be an orphan: spare the /proc read */
  if (s->released_count == 0 && !s->overflow) {
    return 0;
  }
  live_set_t set = {0};
  uint64_t total = 0;
  int r = read_epoll(s->pid, s->epfd, s->sentinel, host_index, &set);
  if (r == -ENOENT || r == -ESRCH) {
    /* the process or its instance is gone, and its registrations with it */
  } else if (r != 0) {
    if (first_report(s->pid)) {
      LOGGER(ERROR, "can't read the exports of process %d, they are not charged: %s", s->pid,
             strerror(-r));
    }
  } else if (!set.has_sentinel) {
    if (first_report(s->pid)) {
      LOGGER(WARNING, "process %d no longer holds its export epoll as fd %d", s->pid, s->epfd);
    }
  } else if (set.count > 0) {
    qsort(set.items, set.count, sizeof(*set.items), by_group);
    for (size_t i = 0; i < set.count; i++) {
      /* every export of one object shares its group: count it once */
      if ((i == 0 || set.items[i].group != set.items[i - 1].group) &&
          is_released(s, set.items[i].group)) {
        total += set.items[i].bytes;
      }
    }
  }
  free(set.items);
  return total;
}

uint64_t orphan_released_bytes(uint32_t host_index) {
  if (!orphan_registry_active() || host_index > ORPHAN_MAX_HOST_INDEX) {
    return 0;
  }
  /* copy out under the lock, read /proc without it; only the slots ever
   * claimed, [0, high_water): with 1024 slots the copy is on the hot path.
   * The mark is read once the registry's read lock is held, so a slot
   * claimed while this waited for it is copied too. */
  int cancel_state = lock();
  const orphan_registry_t *map = g_map != NULL ? g_map : g_view;
  if (map == NULL) {
    unlock(cancel_state);
    return 0;
  }
  int locked = registry_file_lock(F_RDLCK) == 0;
  uint32_t used = __atomic_load_n(&map->high_water, __ATOMIC_ACQUIRE);
  if (used > ORPHAN_SLOTS) {
    used = ORPHAN_SLOTS;
  }
  orphan_slot_t *slots = used > 0 ? malloc(used * sizeof(*slots)) : NULL;
  if (slots != NULL) {
    memcpy(slots, map->slots, used * sizeof(*slots));
  }
  if (locked) {
    registry_file_unlock();
  } else {
    LOGGER(WARNING, "reading %s without its lock", ORPHAN_FILE_PATH);
  }
  unlock(cancel_state);
  if (slots == NULL) {
    return 0;
  }

  uint64_t total = 0;
  for (uint32_t i = 0; i < used; i++) {
    const orphan_slot_t *s = &slots[i];
    /* every slot is this accounting unit's; its pid is in our own namespace */
    if (s->pid <= 0 || pid_exist(s->pid) != 0) {
      continue;
    }
    total += slot_orphans(s, (int)host_index);
  }
  free(slots);
  return total;
}

unsigned long orphan_fdinfo_reads(void) {
  return __atomic_load_n(&g_fdinfo_reads, __ATOMIC_RELAXED);
}
