/*
Copyright 2026 coldzerofear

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

/*
 * Stand-in downstream checkpoint provider for test_session_provider.c.
 *
 * Compiled as a shared library (not named test_*.c so the Makefile does not
 * try to run it as a test). Records every callback to SESSION_FIXTURE_LOG so
 * the test can verify chaining order, symbol passthrough and cleanup, and uses
 * environment variables to inject refusal, bad ABI and start failures.
 */

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "include/checkpoint_provider.h"

static void fixture_log(const char *tag, const char *arg) {
  const char *path = getenv("SESSION_FIXTURE_LOG");
  if (path == NULL || path[0] == '\0') {
    return;
  }
  int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (fd < 0) {
    return;
  }
  char line[320];
  int n = snprintf(line, sizeof(line), "%s:%s\n", tag, arg != NULL ? arg : "");
  if (n > 0) {
    if ((size_t)n > sizeof(line)) {
      n = (int)sizeof(line);
    }
    ssize_t w = write(fd, line, (size_t)n);
    (void)w;
  }
  close(fd);
}

static int env_rc(const char *name) {
  const char *v = getenv(name);
  return (v != NULL && v[0] != '\0') ? atoi(v) : 0;
}

static int fixture_start(void) {
  fixture_log("start", "");
  return env_rc("SESSION_FIXTURE_START_RC");
}

static int fixture_restore(const char *connection_id) {
  fixture_log("restore", connection_id);
  return env_rc("SESSION_FIXTURE_RESTORE_RC");
}

static int fixture_checkpoint(const char *connection_id) {
  fixture_log("checkpoint", connection_id);
  return 0;
}

static void fixture_stop(void) {
  fixture_log("stop", "");
}

static const lupine_checkpoint_provider_v1 fixture_provider = {
    sizeof(fixture_provider), LUPINE_CHECKPOINT_PROVIDER_ABI_VERSION,
    fixture_start, fixture_restore, fixture_checkpoint, fixture_stop};

static const lupine_checkpoint_provider_v1 wrong_abi_provider = {
    sizeof(wrong_abi_provider), LUPINE_CHECKPOINT_PROVIDER_ABI_VERSION + 1,
    fixture_start, fixture_restore, fixture_checkpoint, fixture_stop};

/* Anything shorter than offsetof(stop) is missing a required callback. */
static const lupine_checkpoint_provider_v1 short_provider = {
    offsetof(lupine_checkpoint_provider_v1, stop),
    LUPINE_CHECKPOINT_PROVIDER_ABI_VERSION,
    fixture_start, fixture_restore, fixture_checkpoint, fixture_stop};

const lupine_checkpoint_provider_v1 *lupinecr_get_lupine_provider_v1(void) {
  if (env_rc("SESSION_FIXTURE_NO_PROVIDER")) {
    return NULL;
  }
  int abi = env_rc("SESSION_FIXTURE_BAD_ABI");
  if (abi == 2) {
    return &wrong_abi_provider;
  }
  if (abi == 3) {
    return &short_provider;
  }
  return &fixture_provider;
}

void *lupinecr_cuda_symbol_v1(const char *name) {
  fixture_log("symbol", name);
  if (env_rc("SESSION_FIXTURE_SYMBOL")) {
    return (void *)(uintptr_t)0x5151;
  }
  return NULL;
}
