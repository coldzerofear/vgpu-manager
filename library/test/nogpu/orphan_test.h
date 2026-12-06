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

/* Helpers shared by the orphaned export tests. CHECK is not assert(): the tests
 * are built Release, where -DNDEBUG deletes an assert with its side effects. */
#ifndef VGPU_ORPHAN_TEST_H
#define VGPU_ORPHAN_TEST_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "include/orphan.h"

#include "include/session.h"

static int g_checks, g_failures;

#define CHECK(cond, ...)                                                        \
  do {                                                                          \
    g_checks++;                                                                 \
    if (!(cond)) {                                                              \
      g_failures++;                                                             \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                      \
      fprintf(stderr, __VA_ARGS__);                                             \
      fputc('\n', stderr);                                                      \
    }                                                                           \
  } while (0)

#define REQUIRE(cond, ...)                                                      \
  do {                                                                          \
    g_checks++;                                                                 \
    if (!(cond)) {                                                              \
      fprintf(stderr, "FATAL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                             \
      fputc('\n', stderr);                                                      \
      exit(1);                                                                  \
    }                                                                           \
  } while (0)

#define MIB (1ULL << 20)

/* A session of its own under a fresh temporary base, so a test never touches
 * the container's real registry. Call before anything reads session_path(). */
static inline void test_session(void) {
  static char base[] = "/tmp/vgpu_orphan_test.XXXXXX";
  static char session[sizeof(base) + 8];
  REQUIRE(mkdtemp(base) != NULL, "mkdtemp");
  snprintf(session, sizeof(session), "%s/sess", base);
  REQUIRE(session_make_dirs(session) == 0, "session_make_dirs %s", session);
  setenv(SESSION_PATH_ENV, session, 1);
  session_paths_reset();
}

/* One child registers a released orphan and either exits or waits. */
static inline pid_t exporter_child(uint32_t host, int nondumpable, int *release) {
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

static inline void reap(pid_t child, int release) {
  close(release);
  int status;
  REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "child");
}

static inline int test_report(const char *name) {
  printf("%s: %d checks, %d failures\n", name, g_checks, g_failures);
  return g_failures || g_checks == 0 ? 1 : 0;
}

#endif /* VGPU_ORPHAN_TEST_H */
