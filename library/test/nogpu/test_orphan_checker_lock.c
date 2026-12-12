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

/* The checking side looks for the registry without holding the module lock
 * (docs/library_orphan_export_accounting_design.md 3.3): while one thread is
 * inside open() of the registry, another thread asking the same question must
 * not wait for it. Every thread that checks before an exporter shows up pays
 * one open(), and serialising those under the lock made eight threads wait
 * for each other (Q-17).
 *
 * open() is interposed here: the library's sources are linked into this
 * program, so their open() calls resolve to the definitions below. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <sys/syscall.h>
#include <time.h>

#include "include/hook.h"
#include "orphan_test.h"

#define HELPER_WAIT_NS 1000000000L /* a free lock answers in microseconds */
#ifndef F_OFD_SETLK
#define F_OFD_SETLK 37
#endif

static pthread_t g_main;
static int g_armed;
static int g_registry_opens; /* by the main thread while armed */
static int g_helper_blocked;
static int g_helper_answer = -1;
static int force_posix;
static sem_t writer_locked, resume_writer, reader_started, reader_closed;
static _Thread_local int pause_writer;
static _Thread_local int observe_reader;
static _Thread_local int reader_fd = -1;

int __real_fcntl(int fd, int cmd, ...);
int __wrap_fcntl(int fd, int cmd, ...) {
  if (cmd == F_GETFD) return __real_fcntl(fd, cmd);
  va_list ap;
  va_start(ap, cmd);
  struct flock *fl = va_arg(ap, struct flock *);
  va_end(ap);
  if (force_posix && cmd == F_OFD_SETLK) {
    errno = EINVAL;
    return -1;
  }
  int rc = __real_fcntl(fd, cmd, fl);
  if (rc == 0 && pause_writer && cmd == F_SETLK && fl->l_type == F_WRLCK) {
    pause_writer = 0;
    if (sem_post(&writer_locked) != 0 || sem_wait(&resume_writer) != 0) _exit(2);
  }
  return rc;
}

int __real_close(int fd);
int __wrap_close(int fd) {
  int rc = __real_close(fd);
  if (observe_reader && fd == reader_fd && rc == 0 && sem_post(&reader_closed) != 0) _exit(2);
  return rc;
}

static void *helper(void *arg) {
  (void)arg;
  __atomic_store_n(&g_helper_answer, orphan_registry_active(), __ATOMIC_RELEASE);
  return NULL;
}

/* Runs on the main thread inside the library's open() of the registry. */
static void ask_from_another_thread(void) {
  pthread_t t;
  REQUIRE(pthread_create(&t, NULL, helper, NULL) == 0, "pthread_create");
  struct timespec deadline;
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_nsec += HELPER_WAIT_NS % 1000000000L;
  deadline.tv_sec += HELPER_WAIT_NS / 1000000000L + deadline.tv_nsec / 1000000000L;
  deadline.tv_nsec %= 1000000000L;
  if (pthread_timedjoin_np(t, NULL, &deadline) != 0) {
    g_helper_blocked = 1;
    pthread_detach(t); /* it finishes once the caller lets go of the lock */
  }
}

static int real_open(const char *path, int flags, mode_t mode) {
  return (int)syscall(SYS_openat, AT_FDCWD, path, flags, mode);
}

static int interposed_open(const char *path, int flags, va_list ap) {
  mode_t mode = (flags & (O_CREAT | O_TMPFILE)) != 0 ? (mode_t)va_arg(ap, int) : 0;
  if (__atomic_load_n(&g_armed, __ATOMIC_ACQUIRE) && pthread_equal(pthread_self(), g_main) &&
      (flags & O_ACCMODE) == O_RDONLY && strcmp(path, session_path(SESSION_ORPHAN_FILE)) == 0) {
    __atomic_store_n(&g_armed, 0, __ATOMIC_RELEASE);
    g_registry_opens++;
    ask_from_another_thread();
  }
  int fd = real_open(path, flags, mode);
  if (observe_reader && strcmp(path, session_path(SESSION_ORPHAN_FILE)) == 0) reader_fd = fd;
  return fd;
}

int open(const char *path, int flags, ...) {
  va_list ap;
  va_start(ap, flags);
  int fd = interposed_open(path, flags, ap);
  va_end(ap);
  return fd;
}

int open64(const char *path, int flags, ...) {
  va_list ap;
  va_start(ap, flags);
  int fd = interposed_open(path, flags, ap);
  va_end(ap);
  return fd;
}

static void arm(void) {
  g_registry_opens = 0;
  g_helper_blocked = 0;
  __atomic_store_n(&g_helper_answer, -1, __ATOMIC_RELEASE);
  __atomic_store_n(&g_armed, 1, __ATOMIC_RELEASE);
}

/* No registry yet: the case every checker is in until something is exported. */
static void without_registry(void) {
  arm();
  CHECK(orphan_registry_active() == 0, "active without a registry");
  CHECK(g_registry_opens == 1, "the registry was not looked for (%d opens)", g_registry_opens);
  CHECK(!g_helper_blocked, "a second checker waited while the first was in open()");
  CHECK(__atomic_load_n(&g_helper_answer, __ATOMIC_ACQUIRE) == 0, "the second checker answered %d",
        __atomic_load_n(&g_helper_answer, __ATOMIC_ACQUIRE));
}

/* Two threads map the registry at once: neither waits for the other, both
 * see it, and the answers keep coming from one published view. */
static void racing_to_map(void) {
  int release;
  pid_t child = exporter_child(1, 0, &release);
  arm();
  CHECK(orphan_registry_active() == 1, "the registry is not seen");
  CHECK(g_registry_opens == 1, "the registry was not looked for (%d opens)", g_registry_opens);
  CHECK(!g_helper_blocked, "a second checker waited while the first was in open()");
  CHECK(__atomic_load_n(&g_helper_answer, __ATOMIC_ACQUIRE) == 1, "the second checker answered %d",
        __atomic_load_n(&g_helper_answer, __ATOMIC_ACQUIRE));
  arm();
  CHECK(orphan_registry_active() == 1, "the published view was lost");
  CHECK(g_registry_opens == 0, "the registry was opened again after it was mapped");
  __atomic_store_n(&g_armed, 0, __ATOMIC_RELEASE);
  CHECK(orphan_released_bytes(1) == MIB, "its orphan is not counted: %llu",
        (unsigned long long)orphan_released_bytes(1));
  reap(child, release);
}

static void *registry_writer(void *unused) {
  (void)unused;
  pause_writer = 1;
  int fd = eventfd(0, EFD_CLOEXEC);
  if (fd < 0 || orphan_export_register(fd, 1, MIB, orphan_new_group()) != 0) _exit(2);
  close(fd);
  return NULL;
}

static void *registry_reader(void *unused) {
  (void)unused;
  observe_reader = 1;
  if (sem_post(&reader_started) != 0 || orphan_registry_active() != 1) _exit(2);
  return NULL;
}

static int external_writer_available(void) {
  pid_t pid = fork();
  REQUIRE(pid >= 0, "fork lock probe");
  if (pid == 0) {
    int fd = open(ORPHAN_FILE_PATH, O_RDWR | O_CLOEXEC);
    if (fd < 0) _exit(2);
    struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (__real_fcntl(fd, F_SETLK, &fl) == 0) _exit(0);
    _exit(errno == EAGAIN || errno == EACCES ? 1 : 2);
  }
  int status;
  REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) <= 1,
          "external lock probe");
  return WEXITSTATUS(status) == 0;
}

static void posix_reader_does_not_drop_lock(void) {
  int release;
  pid_t child = exporter_child(1, 0, &release);
  force_posix = 1;
  REQUIRE(sem_init(&writer_locked, 0, 0) == 0 && sem_init(&resume_writer, 0, 0) == 0 &&
          sem_init(&reader_started, 0, 0) == 0 && sem_init(&reader_closed, 0, 0) == 0,
          "semaphores");
  pthread_t writer, reader;
  REQUIRE(pthread_create(&writer, NULL, registry_writer, NULL) == 0 &&
          sem_wait(&writer_locked) == 0, "writer took its POSIX lock");
  REQUIRE(pthread_create(&reader, NULL, registry_reader, NULL) == 0 &&
          sem_wait(&reader_started) == 0, "checker entered the cold path");
  struct timespec deadline;
  REQUIRE(clock_gettime(CLOCK_REALTIME, &deadline) == 0, "clock_gettime");
  deadline.tv_sec++;
  CHECK(sem_timedwait(&reader_closed, &deadline) == -1 && errno == ETIMEDOUT,
        "checker closed the registry while another thread held a POSIX lock");
  CHECK(!external_writer_available(), "another process took the writer's POSIX lock");
  REQUIRE(sem_post(&resume_writer) == 0 && pthread_join(writer, NULL) == 0 &&
          pthread_join(reader, NULL) == 0, "finish writer and checker");
  CHECK(external_writer_available(), "registry stayed locked after the writer completed");
  reap(child, release);
}

int main(void) {
  pid_t posix = fork();
  REQUIRE(posix >= 0, "fork for forced POSIX case");
  if (posix == 0) {
    alarm(10);
    test_session();
    posix_reader_does_not_drop_lock();
    exit(test_report("test_orphan_checker_lock (POSIX)"));
  }
  int status;
  REQUIRE(waitpid(posix, &status, 0) == posix && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "forced POSIX case");
  g_main = pthread_self();
  test_session();
  without_registry();
  racing_to_map();
  return test_report("test_orphan_checker_lock");
}
