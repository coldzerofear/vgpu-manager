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
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <sys/syscall.h>
#include <time.h>

#include "include/hook.h"
#include "orphan_test.h"

#define HELPER_WAIT_NS 1000000000L /* a free lock answers in microseconds */

static pthread_t g_main;
static int g_armed;
static int g_registry_opens; /* by the main thread while armed */
static int g_helper_blocked;
static int g_helper_answer = -1;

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
  return real_open(path, flags, mode);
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

int main(void) {
  g_main = pthread_self();
  test_session();
  without_registry();
  racing_to_map();
  return test_report("test_orphan_checker_lock");
}
