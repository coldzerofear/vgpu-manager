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

/* The registry and the accounting side over real epolls. An eventfd stands in
 * for an exported fd: what is under test is the kernel's handling of the
 * registration, which does not depend on what the file is. No GPU.
 *
 * Every scenario uses a host index of its own, so they do not add up. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "include/hook.h"
#include "include/orphan.h"
#include "orphan_test.h"

static int exported(uint32_t host, uint64_t bytes, uint32_t group) {
  int fd = eventfd(0, EFD_CLOEXEC);
  REQUIRE(fd >= 0, "eventfd");
  int r = orphan_export_register(fd, host, bytes, group);
  CHECK(r == 0, "register host %u: %d", host, r);
  return fd;
}

static unsigned long long counted(uint32_t host) {
  return (unsigned long long)orphan_released_bytes(host);
}

static const orphan_registry_t *registry(void) {
  int fd = open(session_path(SESSION_ORPHAN_FILE), O_RDONLY);
  REQUIRE(fd >= 0, "open registry %s: %s", session_path(SESSION_ORPHAN_FILE), strerror(errno));
  void *m = mmap(NULL, ORPHAN_REGISTRY_FILE_SIZE, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  REQUIRE(m != MAP_FAILED, "mmap registry");
  return m;
}

static const orphan_slot_t *slot_of(const orphan_registry_t *r, int pid) {
  for (int i = 0; i < ORPHAN_SLOTS; i++) {
    if (r->slots[i].pid == pid) return &r->slots[i];
  }
  return NULL;
}

static int occupied(const orphan_registry_t *r) {
  int n = 0;
  for (int i = 0; i < ORPHAN_SLOTS; i++) n += r->slots[i].pid != 0;
  return n;
}

static int open_fds(void) {
  DIR *d = opendir("/proc/self/fd");
  REQUIRE(d != NULL, "opendir /proc/self/fd");
  int n = 0;
  while (readdir(d) != NULL) n++;
  closedir(d);
  return n;
}

static int count_lines(FILE *f, const char *needle) {
  char line[1024];
  int n = 0;
  rewind(f);
  while (fgets(line, sizeof(line), f)) n += strstr(line, needle) != NULL;
  return n;
}

/* Runs fn in a child with this process's library state reset (fork); the
 * child's exit status is fn's result. */
static int in_child(int (*fn)(void)) {
  pid_t child = fork();
  REQUIRE(child >= 0, "fork");
  if (child == 0) _exit(fn());
  int status;
  REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status), "child");
  return WEXITSTATUS(status);
}

static void empty_registry(void) {
  CHECK(orphan_registry_active() == 0, "active with nothing exported");
  CHECK(counted(0) == 0, "bytes with nothing exported");
  CHECK(orphan_fdinfo_reads() == 0, "fdinfo read with nothing exported");
}

static void released_only(void) {
  uint32_t g = orphan_new_group();
  CHECK(g != 0, "group 0");
  CHECK(orphan_new_group() != g, "groups repeat");
  int fd = exported(1, 64 * MIB, g);
  CHECK(orphan_registry_active() == 1, "not active after an export");
  CHECK(counted(1) == 0, "an export whose object is alive is no orphan: %llu", counted(1));
  orphan_export_released(g);
  CHECK(counted(1) == 64 * MIB, "released: %llu", counted(1));
  CHECK(counted(0) == 0, "other devices untouched");
  CHECK(orphan_fdinfo_reads() > 0, "no fdinfo read");
  close(fd);
  CHECK(counted(1) == 0, "gone with the last fd: %llu", counted(1));
}

static void one_group_once(void) {
  uint32_t g = orphan_new_group();
  int a = exported(2, 8 * MIB, g), b = exported(2, 8 * MIB, g);
  orphan_export_released(g);
  CHECK(counted(2) == 8 * MIB, "two exports of one object: %llu", counted(2));
  close(a);
  CHECK(counted(2) == 8 * MIB, "one of two closed: %llu", counted(2));
  close(b);
  CHECK(counted(2) == 0, "both closed");
}

static void renumbered(void) {
  uint32_t g = orphan_new_group();
  int fd = exported(3, 4 * MIB, g);
  orphan_export_released(g);
  REQUIRE(dup2(fd, 500) == 500, "dup2");
  close(fd);
  int squatter = open("/dev/null", O_RDONLY);
  CHECK(counted(3) == 4 * MIB, "after dup2 and reuse of the old number: %llu", counted(3));
  close(500);
  CHECK(counted(3) == 0, "moved fd closed");
  close(squatter);
}

static void send_fd(int sock, int fd) {
  char c = 'f';
  struct iovec io = {&c, 1};
  union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
  memset(&u, 0, sizeof(u));
  struct msghdr h = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf)};
  struct cmsghdr *m = CMSG_FIRSTHDR(&h);
  m->cmsg_level = SOL_SOCKET;
  m->cmsg_type = SCM_RIGHTS;
  m->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(m), &fd, sizeof(int));
  REQUIRE(sendmsg(sock, &h, 0) == 1, "sendmsg");
}

static void passed_to_another_process(void) {
  int sv[2];
  REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
  pid_t child = fork();
  REQUIRE(child >= 0, "fork");
  if (child == 0) { /* receives the fd, holds it until told to exit */
    close(sv[0]);
    char c;
    struct iovec io = {&c, 1};
    union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
    struct msghdr h = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf)};
    if (recvmsg(sv[1], &h, 0) != 1) _exit(1);
    if (write(sv[1], "k", 1) != 1) _exit(1);
    if (read(sv[1], &c, 1) < 0) _exit(1);
    _exit(0);
  }
  close(sv[1]);
  uint32_t g = orphan_new_group();
  int fd = exported(4, 2 * MIB, g);
  orphan_export_released(g);
  send_fd(sv[0], fd);
  char c;
  REQUIRE(read(sv[0], &c, 1) == 1, "child did not take the fd");
  close(fd);
  CHECK(counted(4) == 2 * MIB, "held by another process: %llu", counted(4));
  close(sv[0]);
  int status;
  REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "child");
  CHECK(counted(4) == 0, "last holder exited: %llu", counted(4));
}

static orphan_registry_t *registry_rw(void) {
  int fd = open(session_path(SESSION_ORPHAN_FILE), O_RDWR);
  REQUIRE(fd >= 0, "open registry rw: %s", strerror(errno));
  void *m = mmap(NULL, ORPHAN_REGISTRY_FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  REQUIRE(m != MAP_FAILED, "mmap registry rw");
  return m;
}

/* A slot whose epoll does not carry its sentinel names somebody else's: a
 * reused pid, or the same number seen from another pid namespace. */
static void sentinel_mismatch(void) {
  uint32_t g = orphan_new_group();
  int fd = exported(8, MIB, g);
  orphan_export_released(g);
  CHECK(counted(8) == MIB, "counted");
  orphan_registry_t *r = registry_rw();
  orphan_slot_t *mine = NULL;
  for (int i = 0; i < ORPHAN_SLOTS; i++) {
    if (r->slots[i].pid == getpid()) mine = &r->slots[i];
  }
  REQUIRE(mine != NULL, "no slot");
  uint64_t sentinel = mine->sentinel;
  mine->sentinel = sentinel ^ (1ULL << 40);
  CHECK(counted(8) == 0, "charged from an epoll without the sentinel: %llu", counted(8));
  mine->sentinel = sentinel;
  CHECK(counted(8) == MIB, "restored");
  close(fd);
}

/* 70 live groups, 66 of them released: released[] cannot hold them, nor can
 * compaction free anything, so every live group has to count. */
static void overflow(void) {
  int fds[70];
  uint32_t groups[70];
  for (int i = 0; i < 70; i++) {
    groups[i] = orphan_new_group();
    fds[i] = exported(5, MIB, groups[i]);
  }
  for (int i = 0; i < 66; i++) orphan_export_released(groups[i]);
  CHECK(counted(5) == 70 * MIB, "overflow must count every live group: %llu", counted(5) / MIB);
  for (int i = 0; i < 70; i++) close(fds[i]);
  CHECK(counted(5) == 0, "closed");
  /* with nothing left alive the next release starts clean again */
  uint32_t a = orphan_new_group(), b = orphan_new_group();
  int fa = exported(6, MIB, a), fb = exported(6, 2 * MIB, b);
  orphan_export_released(a);
  CHECK(counted(6) == MIB, "overflow stuck after everything closed: %llu", counted(6) / MIB);
  close(fa);
  close(fb);
}

/* Released groups whose fds are gone must be compacted out instead of driving
 * the slot into overflow. */
static void compaction(void) {
  for (int i = 0; i < 3 * ORPHAN_RELEASED; i++) {
    uint32_t g = orphan_new_group();
    int fd = exported(9, MIB, g);
    orphan_export_released(g);
    close(fd);
  }
  uint32_t g = orphan_new_group();
  int fd = exported(9, MIB, g);
  CHECK(counted(9) == 0, "compaction did not keep the slot out of overflow: %llu", counted(9) / MIB);
  close(fd);
}

static void refused(void) {
  CHECK(orphan_export_register(-1, 10, MIB, orphan_new_group()) < 0, "bad fd accepted");
  int fd = eventfd(0, EFD_CLOEXEC);
  CHECK(orphan_export_register(fd, 32, MIB, orphan_new_group()) == -EINVAL, "host index 32");
  CHECK(orphan_export_register(fd, 10, MIB, 0) == -EINVAL, "group 0");
  close(fd);
}

/* The application closed our epoll (closing every fd it did not open, say):
 * the next export must build a new one rather than trust the number. */
static void epoll_closed_behind_our_back(void) {
  uint32_t g = orphan_new_group();
  int fd = exported(11, MIB, g);
  const orphan_registry_t *r = registry();
  const orphan_slot_t *s = slot_of(r, getpid());
  REQUIRE(s != NULL, "no slot");
  int old = s->epfd;
  close(old);
  int squatter = open("/dev/null", O_RDONLY);
  CHECK(squatter == old, "did not take the number (%d, %d)", squatter, old);
  orphan_export_released(g);
  CHECK(counted(11) == 0, "charged from a closed epoll");
  uint32_t h = orphan_new_group();
  int fd2 = exported(11, 2 * MIB, h);
  orphan_export_released(h);
  CHECK(counted(11) == 2 * MIB, "not recovered: %llu", counted(11) / MIB);
  close(fd);
  close(fd2);
  close(squatter);
}

static void fork_and_slots(void) {
  uint32_t g = orphan_new_group();
  int fd = exported(12, 4 * MIB, g);
  orphan_export_released(g);
  const orphan_registry_t *r = registry();
  const orphan_slot_t *mine = slot_of(r, getpid());
  REQUIRE(mine != NULL, "no slot");
  orphan_slot_t before = *mine;

  int release;
  pid_t child = exporter_child(13, 0, &release);
  const orphan_slot_t *theirs = slot_of(r, child);
  CHECK(theirs != NULL, "the child did not take a slot of its own");
  if (theirs) CHECK(theirs->sentinel != before.sentinel, "the child reused the parent's epoll");
  CHECK(memcmp(mine, &before, sizeof(before)) == 0, "the parent's slot changed");
  CHECK(counted(13) == MIB, "child's orphan not counted: %llu", counted(13) / MIB);
  CHECK(counted(12) == 4 * MIB, "parent's orphan not counted");
  int slots = occupied(r);
  reap(child, release);
  CHECK(counted(13) == 0, "dead exporter still charged");

  child = exporter_child(14, 0, &release);
  CHECK(occupied(r) == slots, "the dead process's slot was not reused (%d -> %d)", slots, occupied(r));
  CHECK(slot_of(r, child) != NULL, "no slot for the second child");
  reap(child, release);
  close(fd);
}

/* A slot that has released nothing has no orphan to offer: the accounting side
 * must not read its /proc fdinfo, which every memory query would otherwise pay
 * for as long as anything of the container is exported. */
static void nothing_released_reads_nothing(void) {
  int up[2], down[2];
  REQUIRE(pipe(up) == 0 && pipe(down) == 0, "pipe");
  pid_t holder = fork(); /* exports and keeps it: a slot with nothing released */
  REQUIRE(holder >= 0, "fork");
  if (holder == 0) {
    close(up[0]);
    close(down[1]);
    int fd = eventfd(0, EFD_CLOEXEC);
    if (orphan_export_register(fd, 16, 8 * MIB, orphan_new_group()) != 0) _exit(1);
    char c = 'r';
    if (write(up[1], &c, 1) != 1 || read(down[0], &c, 1) < 0) _exit(1);
    _exit(0);
  }
  close(up[1]);
  close(down[0]);
  char c;
  REQUIRE(read(up[0], &c, 1) == 1, "holder child failed");
  close(up[0]);
  int release;
  pid_t child = exporter_child(17, 0, &release); /* released one: must still be read */

  const orphan_registry_t *r = registry();
  CHECK(slot_of(r, holder) != NULL && slot_of(r, holder)->released_count == 0, "holder slot");
  unsigned long want = 0;
  for (int i = 0; i < ORPHAN_SLOTS; i++) {
    const orphan_slot_t *s = &r->slots[i];
    want += s->pid > 0 && kill(s->pid, 0) == 0 && (s->released_count > 0 || s->overflow);
  }
  unsigned long before = orphan_fdinfo_reads();
  CHECK(counted(16) == 0, "an unreleased export counted");
  CHECK(counted(17) == MIB, "the released orphan was missed: %llu", counted(17) / MIB);
  unsigned long reads = orphan_fdinfo_reads() - before;
  CHECK(reads == 2 * want, "%lu fdinfo reads for two queries, want %lu (slots with releases only)",
        reads, 2 * want);
  reap(child, release);
  reap(holder, down[1]);
}

/* No slot to be had: every export fails, and none of them may leave the epoll
 * and eventfd it built behind -- or a process refused 64 slots runs out of fds.
 * In a child, with every free slot taken by a pid that stays alive. */
static void full_registry_keeps_no_fds(void) {
  pid_t child = fork();
  REQUIRE(child >= 0, "fork");
  if (child == 0) {
    int f = open(session_path(SESSION_ORPHAN_FILE), O_RDWR);
    if (f < 0) _exit(100);
    orphan_registry_t *r = mmap(NULL, ORPHAN_REGISTRY_FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
    close(f);
    if (r == MAP_FAILED) _exit(101);
    int filled[ORPHAN_SLOTS], n = 0;
    for (int i = 0; i < ORPHAN_SLOTS; i++) {
      if (r->slots[i].pid == 0 || kill(r->slots[i].pid, 0) != 0) {
        r->slots[i].pid = 1; /* init: alive, never ours */
        filled[n++] = i;
      }
    }
    FILE *cap = tmpfile();
    if (cap == NULL) _exit(106);
    int saved = dup(STDERR_FILENO);
    dup2(fileno(cap), STDERR_FILENO);
    int base = open_fds(), unwatched = 0;
    for (int i = 0; i < 5; i++) {
      int fd = eventfd(0, EFD_CLOEXEC);
      unwatched += orphan_export_register(fd, 18, MIB, orphan_new_group()) == ORPHAN_UNWATCHED;
      close(fd);
    }
    int leaked = open_fds() - base;
    fflush(stderr);
    dup2(saved, STDERR_FILENO);
    for (int i = 0; i < n; i++) r->slots[filled[i]].pid = 0;
    /* Q-28: let through, counted each time, an ERROR once */
    int errors = count_lines(cap, "vGPU ERROR");
    if (unwatched != 5) _exit(102);
    if (orphan_unwatched_count(ORPHAN_UNWATCHED_SLOTS) != 5) _exit(104);
    if (errors != 1) _exit(105);
    _exit(leaked < 0 ? 103 : leaked > 99 ? 99 : leaked);
  }
  int status;
  REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status), "child");
  int code = WEXITSTATUS(status);
  CHECK(code != 102, "a full registry did not answer ORPHAN_UNWATCHED");
  CHECK(code != 104, "slots-full registrations not counted 5 times");
  CHECK(code != 105, "slots-full not logged as exactly one ERROR");
  CHECK(code < 100 || code == 102 || code == 104 || code == 105, "full registry child setup failed (%d)", code);
  CHECK(code >= 100 || code == 0, "%d fds left behind by 5 refused registrations", code);
}

/* Q-28: as many exporting processes as the library's process cap (MAX_PIDS),
 * not 64. Each claims a slot; the high-water mark follows the highest one;
 * a dead process's slot is reused before the mark grows. */
static void many_exporters(void) {
  enum { N = 200 };
  int up[2], down[2];
  REQUIRE(pipe(up) == 0 && pipe(down) == 0, "pipe");
  enum { WAVE = 25, RELEASING = 150 }; /* children from RELEASING on release their group */
  pid_t kids[N];
  int ok = 0;
  /* in waves: concurrency is not what this case is about, and 200 children
   * polling one lock at once could lose it past its bound on a loaded host --
   * which Q-28 lets through as ORPHAN_UNWATCHED, a legitimate outcome */
  for (int w = 0; w < N; w += WAVE) {
    for (int i = w; i < w + WAVE; i++) {
      kids[i] = fork();
      REQUIRE(kids[i] >= 0, "fork %d", i);
      if (kids[i] == 0) {
        close(up[0]);
        close(down[1]);
        uint32_t g = orphan_new_group();
        int fd = eventfd(0, EFD_CLOEXEC);
        char c = orphan_export_register(fd, 19, MIB, g) == 0 ? 'y' : 'n';
        if (i >= RELEASING) orphan_export_released(g);
        if (write(up[1], &c, 1) != 1) _exit(1);
        if (read(down[0], &c, 1) < 0) _exit(1);
        _exit(0);
      }
    }
    for (int i = w; i < w + WAVE; i++) {
      char c;
      REQUIRE(read(up[0], &c, 1) == 1, "exporter %d", i);
      ok += c == 'y';
    }
  }
  close(up[1]);
  close(down[0]);
  close(up[0]);
  CHECK(ok == N, "%d of %d exporting processes registered", ok, N);
  const orphan_registry_t *r = registry();
  uint32_t high = 0;
  for (uint32_t i = 0; i < ORPHAN_SLOTS; i++) {
    if (r->slots[i].pid != 0) high = i + 1;
  }
  CHECK(r->high_water == high && high >= (uint32_t)N, "high water %u, highest slot in use %u", r->high_water, high);
  /* the orphans of the last 50, all in slots past the old 64, are counted */
  CHECK(counted(19) == (unsigned long long)(N - RELEASING) * MIB, "orphans in high slots: %llu MiB, want %d",
        counted(19) / MIB, N - RELEASING);
  close(down[1]);
  for (int i = 0; i < N; i++) waitpid(kids[i], NULL, 0);

  int release;
  pid_t again = exporter_child(20, 0, &release);
  const orphan_slot_t *mine = slot_of(r, again);
  CHECK(mine != NULL && (uint32_t)(mine - r->slots) < high, "a dead process's slot was not reused");
  CHECK(r->high_water == high, "high water moved from %u to %u", high, r->high_water);
  reap(again, release);
}

/* Q-28: the registry lock held by another process past the bound: let
 * through, counted under LOCK. */
static int lock_held_child(void) {
  int fd = eventfd(0, EFD_CLOEXEC);
  int r = orphan_export_register(fd, 21, MIB, orphan_new_group());
  return r == ORPHAN_UNWATCHED && orphan_unwatched_count(ORPHAN_UNWATCHED_LOCK) == 1 ? 0 : 1;
}

static void lock_held_unwatched(void) {
  int f = open(session_path(SESSION_ORPHAN_FILE), O_RDWR);
  REQUIRE(f >= 0, "open registry");
  struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  REQUIRE(fcntl(f, F_SETLK, &fl) == 0, "take the registry lock");
  CHECK(in_child(lock_held_child) == 0, "a held registry lock refused the export or was not counted");
  close(f); /* releases it */
}

/* Q-28: the registry cannot be created (a directory in its place): let
 * through, counted under REGISTRY. */
static int registry_unusable_child(void) {
  static char base[] = "/tmp/vgpu_orphan_unusable.XXXXXX";
  char session[sizeof(base) + 8];
  if (mkdtemp(base) == NULL) return 2;
  snprintf(session, sizeof(session), "%s/sess", base);
  if (session_make_dirs(session) != 0) return 3;
  setenv(SESSION_PATH_ENV, session, 1);
  session_paths_reset();
  if (mkdir(session_path(SESSION_ORPHAN_FILE), 0755) != 0) return 4;
  FILE *cap = tmpfile();
  if (cap == NULL) return 5;
  int saved = dup(STDERR_FILENO);
  dup2(fileno(cap), STDERR_FILENO);
  int fd = eventfd(0, EFD_CLOEXEC);
  int r = orphan_export_register(fd, 22, MIB, orphan_new_group());
  fflush(stderr);
  dup2(saved, STDERR_FILENO);
  char cmd[sizeof(base) + 16];
  snprintf(cmd, sizeof(cmd), "rm -rf %s", base);
  if (system(cmd) != 0) return 6;
  if (r != ORPHAN_UNWATCHED || orphan_unwatched_count(ORPHAN_UNWATCHED_REGISTRY) != 1) return 1;
  /* one cause, one line: the ERROR, no WARNING besides it */
  return count_lines(cap, "vGPU ERROR") == 1 && count_lines(cap, "vGPU WARNING") == 0 ? 0 : 7;
}

static void registry_unusable_unwatched(void) {
  int code = in_child(registry_unusable_child);
  CHECK(code == 0, "an unusable registry refused the export or was not counted (%d)", code);
}

/* Q-28: the registry exists but this process may not open it (a permission
 * problem, not lock contention): let through, counted under REGISTRY. */
static int registry_unopenable_child(void) {
  int fd = eventfd(0, EFD_CLOEXEC);
  int r = orphan_export_register(fd, 24, MIB, orphan_new_group());
  if (r != ORPHAN_UNWATCHED) return 1;
  if (orphan_unwatched_count(ORPHAN_UNWATCHED_LOCK) != 0) return 2;
  return orphan_unwatched_count(ORPHAN_UNWATCHED_REGISTRY) == 1 ? 0 : 3;
}

static void registry_unopenable_unwatched(void) {
  if (geteuid() == 0) {
    printf("  (registry not openable: not exercised as root)\n");
    return;
  }
  const char *path = session_path(SESSION_ORPHAN_FILE);
  REQUIRE(chmod(path, 0) == 0, "chmod %s", path);
  int code = in_child(registry_unopenable_child);
  REQUIRE(chmod(path, 0666) == 0, "chmod back");
  CHECK(code == 0, "a registry that cannot be opened: %s (%d)",
        code == 2 ? "counted as lock contention" : "not let through as REGISTRY", code);
}

/* EPOLL_CTL_ADD errors: the fd's own (refused) against the kernel's limits
 * (let through) -- ENOSPC is fs.epoll.max_user_watches, shared by the uid. */
static void epoll_errors_classified(void) {
  CHECK(orphan_epoll_error_is_fd(EPERM), "EPERM (not pollable) not the fd's");
  CHECK(orphan_epoll_error_is_fd(EBADF), "EBADF not the fd's");
  CHECK(!orphan_epoll_error_is_fd(ENOSPC), "ENOSPC (watch limit) taken for the fd's");
  CHECK(!orphan_epoll_error_is_fd(ENOMEM), "ENOMEM taken for the fd's");
}

/* The fd's own failure stays an error: a regular file cannot go into epoll. */
static void fd_problem_is_an_error(void) {
  int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
  REQUIRE(fd >= 0, "open");
  int r = orphan_export_register(fd, 23, MIB, orphan_new_group());
  CHECK(r < 0, "a fd epoll refuses answered %d", r);
  close(fd);
}

/* R-3: an exporter whose fdinfo we may not read is skipped, not guessed at. */
static void unreadable_exporter(void) {
  if (geteuid() == 0) {
    printf("  (non-dumpable exporter: not exercised as root)\n");
    return;
  }
  int release;
  pid_t child = exporter_child(15, 1, &release);
  CHECK(counted(15) == 0, "charged from an unreadable fdinfo");
  reap(child, release);
}

/* The hooks' view: create, export, release, by kind and handle. */
static void tracked_objects(void) {
  const uint64_t h = 0x7f0000001000ULL;
  CHECK(orphan_track(ORPHAN_KIND_CUDA, h, 16, 3 * MIB) == 0, "track");
  CHECK(orphan_tracked() == 1, "tracked %zu", orphan_tracked());
  int fd = eventfd(0, EFD_CLOEXEC), twice = eventfd(0, EFD_CLOEXEC);
  REQUIRE(fd >= 0 && twice >= 0, "eventfd");
  CHECK(orphan_track_exported(ORPHAN_KIND_CUDA, h, fd) == 0, "export");
  CHECK(orphan_track_exported(ORPHAN_KIND_CUDA, h, twice) == 0, "second export");
  CHECK(counted(16) == 0, "charged before the release");
  /* the same value in another API is another object */
  CHECK(orphan_track_exported(ORPHAN_KIND_VULKAN, h, fd) == -ENOENT, "kinds mixed up");
  orphan_track_released(ORPHAN_KIND_VULKAN, h);
  CHECK(counted(16) == 0 && orphan_tracked() == 1, "a release of another kind took effect");
  orphan_track_released(ORPHAN_KIND_CUDA, h);
  CHECK(counted(16) == 3 * MIB, "two exports of one object: %llu MiB, want 3", counted(16) / MIB);
  CHECK(orphan_tracked() == 0, "the record outlived the release");
  CHECK(orphan_track_exported(ORPHAN_KIND_CUDA, h, fd) == -ENOENT, "export after the release");
  /* the first export's fd outlives the second: still the object's orphan */
  close(twice);
  CHECK(counted(16) == 3 * MIB, "one fd left keeps the orphan");
  close(fd);
  CHECK(counted(16) == 0, "still charged after every fd closed");

  /* released without ever being exported: nothing to charge, record gone */
  CHECK(orphan_track(ORPHAN_KIND_CUDA, h + 1, 17, 2 * MIB) == 0, "track");
  orphan_track_released(ORPHAN_KIND_CUDA, h + 1);
  CHECK(orphan_tracked() == 0 && counted(17) == 0, "unexported release");

  /* an object nobody tracked: no registration */
  int other = eventfd(0, EFD_CLOEXEC);
  CHECK(orphan_track_exported(ORPHAN_KIND_CUDA, 0xdead, other) == -ENOENT, "untracked export accepted");
  orphan_track_released(ORPHAN_KIND_CUDA, 0xdead);
  close(other);

  /* many objects at once */
  for (uint64_t i = 0; i < 100; i++) CHECK(orphan_track(ORPHAN_KIND_VULKAN, 0x100 + i, 18, MIB) == 0, "track %llu", (unsigned long long)i);
  int fds[100];
  for (int i = 0; i < 100; i++) {
    fds[i] = eventfd(0, EFD_CLOEXEC);
    CHECK(orphan_track_exported(ORPHAN_KIND_VULKAN, 0x100 + (uint64_t)i, fds[i]) == 0, "export %d", i);
  }
  for (int i = 0; i < 100; i += 2) orphan_track_released(ORPHAN_KIND_VULKAN, 0x100 + (uint64_t)i);
  CHECK(counted(18) == 50 * MIB, "half released: %llu MiB", counted(18) / MIB);
  CHECK(orphan_tracked() == 50, "tracked %zu", orphan_tracked());
  for (int i = 1; i < 100; i += 2) orphan_track_released(ORPHAN_KIND_VULKAN, 0x100 + (uint64_t)i);
  for (int i = 0; i < 100; i++) close(fds[i]);
  CHECK(counted(18) == 0 && orphan_tracked() == 0, "all gone");
}

/* A forked child starts with nothing tracked: the parent's objects are not
 * its to release. */
static void tracked_after_fork(void) {
  CHECK(orphan_track(ORPHAN_KIND_CUDA, 0xabc, 19, MIB) == 0, "track");
  pid_t child = fork();
  REQUIRE(child >= 0, "fork");
  if (child == 0) _exit(orphan_tracked() == 0 ? 0 : 1);
  int status;
  REQUIRE(waitpid(child, &status, 0) == child, "waitpid");
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the child inherited the parent's objects");
  orphan_track_released(ORPHAN_KIND_CUDA, 0xabc);
}

int main(void) {
  test_session();
  empty_registry();
  released_only();
  one_group_once();
  renumbered();
  passed_to_another_process();
  sentinel_mismatch();
  overflow();
  compaction();
  refused();
  epoll_closed_behind_our_back();
  fork_and_slots();
  nothing_released_reads_nothing();
  full_registry_keeps_no_fds();
  many_exporters();
  lock_held_unwatched();
  registry_unusable_unwatched();
  registry_unopenable_unwatched();
  epoll_errors_classified();
  fd_problem_is_an_error();
  unreadable_exporter();
  tracked_objects();
  tracked_after_fork();
  return test_report("test_orphan_registry");
}
