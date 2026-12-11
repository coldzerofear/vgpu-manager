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

/* Whether a launch is left uncharged because it is being captured. The
 * decision is the only part with a trap: a failed query must charge. */
#include <stdio.h>

#include "include/capture_charge.h"

static int checks, failures;
#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    checks++;                                                                  \
    if (!(cond)) {                                                             \
      failures++;                                                              \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fprintf(stderr, "\n");                                                   \
    }                                                                          \
  } while (0)

int main(void) {
  CHECK(capture_launch_uncharged(1, CU_STREAM_CAPTURE_STATUS_ACTIVE) == 1, "active capture is charged");
  CHECK(capture_launch_uncharged(1, CU_STREAM_CAPTURE_STATUS_INVALIDATED) == 1,
        "an invalidated capture refuses the launch, nothing runs");
  CHECK(capture_launch_uncharged(1, CU_STREAM_CAPTURE_STATUS_NONE) == 0, "a normal stream must be charged");
  /* the control for the next two: the status alone would say "capturing" */
  CHECK(capture_launch_uncharged(0, CU_STREAM_CAPTURE_STATUS_ACTIVE) == 0,
        "a failed query skipped the charge: a way around the limit");
  CHECK(capture_launch_uncharged(0, CU_STREAM_CAPTURE_STATUS_NONE) == 0, "a failed query on a normal stream");
  printf("test_capture_charge: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
