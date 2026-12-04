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
#include <unistd.h>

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

static inline int test_report(const char *name) {
  printf("%s: %d checks, %d failures\n", name, g_checks, g_failures);
  return g_failures || g_checks == 0 ? 1 : 0;
}

#endif /* VGPU_ORPHAN_TEST_H */
