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

/* Checks shared by the Vulkan layer tests. CHECK is not assert(): the tests are
 * built Release, where -DNDEBUG deletes an assert together with whatever call
 * was written inside it. */
#ifndef VGPU_VK_TEST_H
#define VGPU_VK_TEST_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* For a precondition the rest of the test cannot run without. */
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

static inline int vk_test_report(const char *name) {
  printf("%s: %d checks, %d failures\n", name, g_checks, g_failures);
  return g_failures || g_checks == 0 ? 1 : 0;
}

#endif /* VGPU_VK_TEST_H */
