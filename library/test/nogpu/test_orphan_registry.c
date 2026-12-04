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
#include <errno.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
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

/* One child registers a released orphan and either exits or waits. */
static pid_t exporter_child(uint32_t host, int nondumpable, int *release) {
  int up[2], down[2];
  REQUIRE(pipe(up) == 0 && pipe(down) == 0, "pipe");
  pid_t child = fork();
  REQUIRE(child >= 0, "fork");
  if (child == 0) {
    close(up[0]);
    close(down[1]);
    uint32_t g = orphan_new_group();
    int fd = eventfd(0, EFD_CLOEXEC);
    if (orphan_export_register(fd, host, MIB, g) != 0) _exit(1);
    orphan_export_released(g);
    if (nondumpable && prctl(PR_SET_DUMPABLE, 0) != 0) _exit(1);
    char c = 'r';
    if (write(up[1], &c, 1) != 1) _exit(1);
    if (read(down[0], &c, 1) < 0) _exit(1);
    _exit(0);
  }
  close(up[1]);
  close(down[0]);
  char c;
  REQUIRE(read(up[0], &c, 1) == 1, "exporter child failed");
  close(up[0]);
  *release = down[1];
  return child;
}

static void reap(pid_t child, int release) {
  close(release);
  int status;
  REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "child");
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
  unreadable_exporter();
  return test_report("test_orphan_registry");
}
