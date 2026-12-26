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
 * The checkpoint provider ABI and its fail-closed paths, without a GPU.
 *
 * Covers what the GPU probes cannot isolate cheaply: every invalid session id
 * shape (including the "." / ".." traversal spellings that a charset check
 * alone lets through), missing/empty quota, empty device allowlist, PID
 * registration and pruning, remote-mode env handling, per-session lock files,
 * and the optional downstream provider chain: success ordering, symbol
 * passthrough, refusal rollback of the PID registration, and every way the
 * downstream provider can be configured-but-broken.
 *
 * The downstream provider is a small shared library (session_downstream_fixture.c)
 * whose callbacks record into a log and read failure-injection env vars.
 */

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "include/checkpoint_provider.h"
#include "include/hook.h"
#include "include/session.h"

#define TEST_ROOT "/tmp/.vgpu_session_provider_test"
#define BASE_DIR TEST_ROOT "/base"
#define FIXTURE_LOG TEST_ROOT "/fixture.log"
#define FIXTURE_ENV_OVERRIDE "VGPU_TEST_FIXTURE_PATH"

static int g_checks, g_failures;

#define CHECK(cond, ...)                                                        \
  do {                                                                          \
    g_checks++;                                                                 \
    if (!(cond)) {                                                              \
      g_failures++;                                                             \
      printf("  [FAIL] line %d: ", __LINE__);                                   \
      printf(__VA_ARGS__);                                                      \
      printf("\n");                                                             \
    }                                                                           \
  } while (0)

extern const lupine_checkpoint_provider_v1 *lupinecr_get_lupine_provider_v1(void);
extern void *lupinecr_cuda_symbol_v1(const char *name);

static const lupine_checkpoint_provider_v1 *provider;

static void reset_env(void) {
  unsetenv(SESSION_PATH_ENV);
  unsetenv(REMOTE_MODE_ENV);
  unsetenv("CUDA_VISIBLE_DEVICES");
  unsetenv("VGPU_CHECKPOINT_LIBRARY");
  unsetenv("LUPINE_CHECKPOINT_LIBRARY");
  unsetenv("SESSION_FIXTURE_LOG");
  unsetenv("SESSION_FIXTURE_START_RC");
  unsetenv("SESSION_FIXTURE_RESTORE_RC");
  unsetenv("SESSION_FIXTURE_BAD_ABI");
  unsetenv("SESSION_FIXTURE_NO_PROVIDER");
  unsetenv("SESSION_FIXTURE_SYMBOL");
  setenv(SESSION_BASE_ENV, BASE_DIR, 1);
  session_paths_reset();
}

static const char *fixture_path(void) {
  const char *override = getenv(FIXTURE_ENV_OVERRIDE);
  if (override != NULL && override[0] != '\0') {
    return override;
  }
#ifdef SESSION_FIXTURE_SO_PATH
  return SESSION_FIXTURE_SO_PATH;
#else
  static char path[PATH_MAX];
  ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
  if (n > 0) {
    path[n] = '\0';
    char *slash = strrchr(path, '/');
    if (slash != NULL) {
      snprintf(slash + 1, sizeof(path) - (size_t)(slash + 1 - path),
               "libsession_downstream_fixture.so");
      return path;
    }
  }
  return "libsession_downstream_fixture.so";
#endif
}

static int read_pid_list(const char *path, int *out, int max, int *count) {
  *count = 0;
  FILE *f = fopen(path, "re");
  if (f == NULL) {
    return -1;
  }
  char line[128];
  while (fgets(line, sizeof(line), f) != NULL) {
    char *end = NULL;
    long v = strtol(line, &end, 10);
    if (end == line || v <= 0 || v > INT_MAX) {
      continue;
    }
    if (*count < max) {
      out[*count] = (int)v;
    }
    (*count)++;
  }
  fclose(f);
  return 0;
}

static int pid_list_equals(const char *path, const int *want, int want_count) {
  int got[64];
  int count = 0;
  if (read_pid_list(path, got, 64, &count) != 0 || count != want_count) {
    return 0;
  }
  for (int i = 0; i < want_count; i++) {
    if (got[i] != want[i]) {
      return 0;
    }
  }
  return 1;
}

static void seed_pids(const char *root, int with_malformed) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/pids.config", root);
  FILE *f = fopen(path, "we");
  if (f == NULL) {
    printf("  [FAIL] cannot seed %s: %s\n", path, strerror(errno));
    g_failures++;
    return;
  }
  fprintf(f, "1\n");
  if (with_malformed) {
    fprintf(f, "900001\nnot-a-pid\n0\n-3\n9999999999999999999999\n900002\n");
  }
  fclose(f);
}

static void write_quota_at(const char *root, const char *uuids[],
                           const int host_indexes[], int count, int mem_mib) {
  CHECK(session_make_dirs(root) == 0, "session_make_dirs(%s): %s", root, strerror(errno));
  setenv(SESSION_PATH_ENV, root, 1);
  session_paths_reset();
  resource_data_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.compatibility_mode = SESSION_COMPATIBILITY_MODE;
  for (int i = 0; i < count; i++) {
    device_t *d = &cfg.devices[host_indexes[i]];
    d->activate = 1;
    snprintf(d->uuid, UUID_BUFFER_SIZE, "%s", uuids[i]);
    if (mem_mib > 0) {
      d->memory_limit = 1;
      d->total_memory = (uint64_t)mem_mib * 1024 * 1024;
      d->real_memory = d->total_memory;
    }
  }
  CHECK(write_file_to_config_path(&cfg) == 0, "write_file_to_config_path(%s) failed", root);
  unsetenv(SESSION_PATH_ENV);
  session_paths_reset();
}

static void write_quota(const char *session_id, int count, int mem_mib) {
  const char *uuids[] = {"GPU-bbbb", "GPU-aaaa", "GPU-cccc", "GPU-dddd"};
  int indexes[] = {0, 2, 1, 3};
  char root[PATH_MAX];
  snprintf(root, sizeof(root), "%s/%s", BASE_DIR, session_id);
  write_quota_at(root, uuids, indexes, count, mem_mib);
}

static void clear_log(void) {
  unlink(FIXTURE_LOG);
}

static void read_log(char *out, size_t out_len) {
  out[0] = '\0';
  FILE *f = fopen(FIXTURE_LOG, "re");
  if (f == NULL) {
    return;
  }
  size_t n = fread(out, 1, out_len - 1, f);
  out[n] = '\0';
  fclose(f);
}

static void check_log(const char *want) {
  char got[4096];
  read_log(got, sizeof(got));
  CHECK(strcmp(got, want) == 0, "fixture log:\n--- got ---\n%s--- want ---\n%s", got, want);
}

static void test_provider_abi(void) {
  printf("provider ABI and basic callbacks:\n");
  reset_env();
  provider = lupinecr_get_lupine_provider_v1();
  CHECK(provider != NULL, "provider symbol returned NULL");
  if (provider == NULL) {
    return;
  }
  CHECK(provider->struct_size >=
            offsetof(lupine_checkpoint_provider_v1, stop) + sizeof(void (*)(void)),
        "struct_size %zu too small", provider->struct_size);
  CHECK(provider->abi_version == LUPINE_CHECKPOINT_PROVIDER_ABI_VERSION,
        "abi_version %u", provider->abi_version);
  CHECK(provider->start != NULL && provider->restore != NULL &&
            provider->checkpoint != NULL && provider->stop != NULL,
        "missing callback");
  CHECK(provider->start() == 0, "start() failed without downstream");
  CHECK(provider->checkpoint(NULL) == 0, "checkpoint(NULL) failed without downstream");
  provider->stop();
  CHECK(lupinecr_cuda_symbol_v1("cuMemFree_v2") == NULL,
        "no downstream should answer NULL");
  reset_env();
}

static void test_invalid_ids(void) {
  printf("invalid session ids and traversal spellings:\n");
  reset_env();
  char too_long[80];
  memset(too_long, 'a', sizeof(too_long));
  too_long[64] = '\0';
  char long63[80];
  memset(long63, 'a', sizeof(long63));
  long63[63] = '\0';
  const char *bad[] = {NULL, "", "a/b", "../x", "x\\y", "a b", "a$b",
                       "a;b", "x\ny", too_long};
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    CHECK(provider->start() == 0, "start failed");
    int rc = provider->restore(bad[i]);
    CHECK(rc != 0, "invalid id #%zu (%s) accepted", i,
          bad[i] != NULL ? bad[i] : "<null>");
    provider->stop();
    reset_env();
  }
  CHECK(access(BASE_DIR "/a$b", F_OK) != 0,
        "invalid id created a session directory");
  CHECK(access(BASE_DIR "/../x", F_OK) != 0,
        "invalid id created a parent directory");

  /* A 63-byte id is the largest accepted (< 64). */
  write_quota(long63, 1, 512);
  seed_pids(BASE_DIR "/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 0);
  CHECK(provider->start() == 0, "start failed");
  CHECK(provider->restore(long63) == 0, "63-byte id rejected");
  CHECK(provider->restore(long63) == 0, "idempotent restore of 63-byte id failed");
  provider->stop();
  char root63[PATH_MAX], pids63[PATH_MAX];
  snprintf(root63, sizeof(root63), "%s/%s", BASE_DIR, long63);
  snprintf(pids63, sizeof(pids63), "%s/pids.config", root63);
  CHECK(pid_list_equals(pids63, (int[]){1}, 1),
        "stop did not remove self from 63-byte session");
  reset_env();

  /*
   * "." and ".." consist only of allowed charset characters, yet as a whole
   * path component they name the session base itself and its parent. Seed a
   * valid quota and anchor in both escaped locations: if restore() accepts
   * them it succeeds there and registers this process in the escaped PID list.
   */
  const char *outside_uuids[] = {"GPU-bbbb"};
  const int outside_indexes[] = {0};
  write_quota_at(BASE_DIR, outside_uuids, outside_indexes, 1, 512);
  seed_pids(BASE_DIR, 0);
  write_quota_at(TEST_ROOT, outside_uuids, outside_indexes, 1, 512);
  seed_pids(TEST_ROOT, 0);

  const char *escaped[] = {".", ".."};
  const char *escaped_pids[] = {BASE_DIR "/pids.config", TEST_ROOT "/pids.config"};
  for (size_t i = 0; i < 2; i++) {
    reset_env();
    setenv("CUDA_VISIBLE_DEVICES", "sentinel", 1);
    CHECK(provider->start() == 0, "start failed");
    int rc = provider->restore(escaped[i]);
    CHECK(rc != 0, "restore(\"%s\") escaped the session base (rc=%d)", escaped[i], rc);
    CHECK(getenv(SESSION_PATH_ENV) == NULL,
          "restore(\"%s\") published a session path", escaped[i]);
    CHECK(getenv("CUDA_VISIBLE_DEVICES") != NULL &&
              strcmp(getenv("CUDA_VISIBLE_DEVICES"), "sentinel") == 0,
          "restore(\"%s\") changed CUDA_VISIBLE_DEVICES to %s", escaped[i],
          getenv("CUDA_VISIBLE_DEVICES") != NULL ? getenv("CUDA_VISIBLE_DEVICES") : "<null>");
    CHECK(pid_list_equals(escaped_pids[i], (int[]){1}, 1),
          "restore(\"%s\") registered into %s", escaped[i], escaped_pids[i]);
    provider->stop(); /* undo a buggy registration if rc == 0 */
    reset_env();
  }
  /* Also test each escaped location is actually usable, so refusal above is
   * not just a missing-quota accident. */
  for (size_t i = 0; i < 2; i++) {
    char root[PATH_MAX];
    if (i == 0) {
      snprintf(root, sizeof(root), "%s/.", BASE_DIR);
    } else {
      snprintf(root, sizeof(root), "%s/..", BASE_DIR);
    }
    setenv(SESSION_PATH_ENV, root, 1);
    session_paths_reset();
    resource_data_t *mapped = NULL;
    CHECK(mmap_file_to_config_path(&mapped) == 0 && mapped != NULL,
          "escaped root %s has no valid quota (test setup broken)", root);
    if (mapped != NULL) {
      munmap(mapped, CONFIG_FILE_SIZE);
    }
    unsetenv(SESSION_PATH_ENV);
    session_paths_reset();
  }
}

static void test_quota_fail_closed(void) {
  printf("missing/empty/unreadable quota fail-closed:\n");
  reset_env();
  setenv("CUDA_VISIBLE_DEVICES", "sentinel", 1);
  CHECK(provider->start() == 0, "start failed");
  CHECK(provider->restore("no-such-session") != 0,
        "restore succeeded without a quota");
  CHECK(access(BASE_DIR "/no-such-session/pids.config", F_OK) != 0,
        "refused restore registered a pid");
  CHECK(getenv("CUDA_VISIBLE_DEVICES") != NULL &&
            strcmp(getenv("CUDA_VISIBLE_DEVICES"), "sentinel") == 0,
        "refused restore changed visibility");
  provider->stop();
  reset_env();

  write_quota("empty-allowlist", 0, 0);
  seed_pids(BASE_DIR "/empty-allowlist", 0);
  setenv("CUDA_VISIBLE_DEVICES", "sentinel", 1);
  CHECK(provider->start() == 0, "start failed");
  CHECK(provider->restore("empty-allowlist") != 0,
        "restore accepted an empty device allowlist");
  CHECK(pid_list_equals(BASE_DIR "/empty-allowlist/pids.config", (int[]){1}, 1),
        "empty-allowlist restore registered a pid");
  CHECK(getenv("CUDA_VISIBLE_DEVICES") != NULL &&
            strcmp(getenv("CUDA_VISIBLE_DEVICES"), "sentinel") == 0,
        "empty-allowlist restore changed visibility");
  provider->stop();
  reset_env();

  /* A right-sized file with the wrong header/size is unreadable too. */
  char root[PATH_MAX];
  snprintf(root, sizeof(root), "%s/bad-config", BASE_DIR);
  CHECK(session_make_dirs(root) == 0, "mkdir bad-config failed");
  char cfg_path[PATH_MAX];
  snprintf(cfg_path, sizeof(cfg_path), "%s/config/vgpu.config", root);
  FILE *f = fopen(cfg_path, "we");
  if (f != NULL) {
    fclose(f);
  }
  setenv("CUDA_VISIBLE_DEVICES", "sentinel", 1);
  CHECK(provider->start() == 0, "start failed");
  CHECK(provider->restore("bad-config") != 0,
        "restore accepted a zero-byte quota file");
  char bad_pids[PATH_MAX];
  snprintf(bad_pids, sizeof(bad_pids), "%s/pids.config", root);
  CHECK(access(bad_pids, F_OK) != 0,
        "bad-config restore registered a pid");
  provider->stop();
  reset_env();
}

static void test_restore_stop_and_visibility(void) {
  printf("valid restore/stop, visibility and PID pruning:\n");
  reset_env();
  write_quota("sess-valid", 2, 512);
  seed_pids(BASE_DIR "/sess-valid", 1);
  CHECK(provider->start() == 0, "start failed");
  CHECK(provider->restore("sess-valid") == 0, "restore failed");
  char root[PATH_MAX];
  snprintf(root, sizeof(root), "%s/sess-valid", BASE_DIR);
  CHECK(getenv(SESSION_PATH_ENV) != NULL &&
            strcmp(getenv(SESSION_PATH_ENV), root) == 0,
        "session path %s", getenv(SESSION_PATH_ENV));
  CHECK(getenv(REMOTE_MODE_ENV) != NULL &&
            strcmp(getenv(REMOTE_MODE_ENV), "1") == 0,
        "remote mode %s", getenv(REMOTE_MODE_ENV));
  CHECK(session_remote_mode() == 1, "session_remote_mode() %d", session_remote_mode());
  CHECK(getenv("CUDA_VISIBLE_DEVICES") != NULL &&
            strcmp(getenv("CUDA_VISIBLE_DEVICES"), "GPU-bbbb,GPU-aaaa") == 0,
        "visible list %s",
        getenv("CUDA_VISIBLE_DEVICES") != NULL ? getenv("CUDA_VISIBLE_DEVICES") : "<null>");
  char lock_dir[PATH_MAX], vmem_dir[PATH_MAX], sm_dir[PATH_MAX], pids_path[PATH_MAX];
  snprintf(lock_dir, sizeof(lock_dir), "%s/.vgpu_lock", root);
  snprintf(vmem_dir, sizeof(vmem_dir), "%s/.vmem_node", root);
  snprintf(sm_dir, sizeof(sm_dir), "%s/.sm_node", root);
  snprintf(pids_path, sizeof(pids_path), "%s/pids.config", root);
  CHECK(access(lock_dir, F_OK) == 0 && access(vmem_dir, F_OK) == 0 &&
            access(sm_dir, F_OK) == 0,
        "session subdirectories missing");
  int pids[8], count = 0;
  CHECK(read_pid_list(pids_path, pids, 8, &count) == 0 && count == 2 &&
            pids[0] == 1 && pids[1] == (int)getpid(),
        "pids after restore: count=%d %d,%d", count, count > 0 ? pids[0] : -1,
        count > 1 ? pids[1] : -1);
  CHECK(provider->checkpoint("sess-valid") == 0, "checkpoint failed");
  CHECK(provider->restore("sess-valid") == 0, "second restore failed");
  CHECK(read_pid_list(pids_path, pids, 8, &count) == 0 && count == 2,
        "idempotent restore duplicated pid (count=%d)", count);
  provider->stop();
  CHECK(pid_list_equals(pids_path, (int[]){1}, 1),
        "stop did not remove this pid");
  CHECK(getenv(SESSION_PATH_ENV) != NULL &&
            strcmp(getenv(SESSION_PATH_ENV), root) == 0,
        "stop unset the session path");
  provider->stop();
  CHECK(pid_list_equals(pids_path, (int[]){1}, 1),
        "second stop corrupted the pid list");
  reset_env();

  /* Remote mode is set with overwrite=0: a pre-set "0" stays "0". */
  setenv(REMOTE_MODE_ENV, "0", 1);
  CHECK(provider->start() == 0, "start failed");
  CHECK(provider->restore("sess-valid") == 0, "restore with REMOTE_MODE=0 failed");
  CHECK(getenv(REMOTE_MODE_ENV) != NULL && strcmp(getenv(REMOTE_MODE_ENV), "0") == 0,
        "pre-set REMOTE_MODE=0 was overwritten");
  CHECK(session_remote_mode() == 0, "REMOTE_MODE=0 reported remote mode");
  provider->stop();
  reset_env();

  setenv(REMOTE_MODE_ENV, "1", 1);
  CHECK(provider->start() == 0, "start failed");
  CHECK(provider->restore("sess-valid") == 0, "restore with REMOTE_MODE=1 failed");
  CHECK(getenv(REMOTE_MODE_ENV) != NULL && strcmp(getenv(REMOTE_MODE_ENV), "1") == 0,
        "pre-set REMOTE_MODE=1 changed");
  provider->stop();
  reset_env();
}

static void test_registration_failure(void) {
  printf("PID registration failure fail-closed:\n");
  reset_env();
  write_quota("sess-regfail", 1, 512);
  char pids_path[PATH_MAX];
  snprintf(pids_path, sizeof(pids_path), "%s/sess-regfail/pids.config", BASE_DIR);
  CHECK(mkdir(pids_path, 0755) == 0, "mkdir pids.config failed");
  CHECK(provider->start() == 0, "start failed");
  CHECK(provider->restore("sess-regfail") != 0,
        "restore succeeded although PID registration failed");
  provider->stop();
  reset_env();
}

static void test_session_lock_isolation(void) {
  printf("per-session lock files and shared sm_util:\n");
  reset_env();
  write_quota("sess-lock-a", 1, 512);
  write_quota("sess-lock-b", 1, 512);
  char root_a[PATH_MAX], root_b[PATH_MAX];
  snprintf(root_a, sizeof(root_a), "%s/sess-lock-a", BASE_DIR);
  snprintf(root_b, sizeof(root_b), "%s/sess-lock-b", BASE_DIR);

  setenv(SESSION_PATH_ENV, root_a, 1);
  session_paths_reset();
  char sm_util_a[PATH_MAX];
  snprintf(sm_util_a, sizeof(sm_util_a), "%s", session_path(SESSION_SM_UTIL));
  gpu_device_lock_t dev_lock_a = GPU_DEVICE_LOCK_INITIALIZER;
  int fd_a = lock_gpu_device(&dev_lock_a, 0);
  CHECK(fd_a >= 0, "lock in session A failed");

  setenv(SESSION_PATH_ENV, root_b, 1);
  session_paths_reset();
  CHECK(strcmp(sm_util_a, session_path(SESSION_SM_UTIL)) == 0,
        "sm_util differs between sessions: %s vs %s", sm_util_a,
        session_path(SESSION_SM_UTIL));
  gpu_device_lock_t dev_lock_b = GPU_DEVICE_LOCK_INITIALIZER;
  int fd_b = lock_gpu_device(&dev_lock_b, 0);
  CHECK(fd_b >= 0, "lock in session B failed while A holds its own");

  char lock_a[PATH_MAX], lock_b[PATH_MAX];
  snprintf(lock_a, sizeof(lock_a), "%s/.vgpu_lock/vgpu_0.lock", root_a);
  snprintf(lock_b, sizeof(lock_b), "%s/.vgpu_lock/vgpu_0.lock", root_b);
  CHECK(access(lock_a, F_OK) == 0, "session A lock file missing at %s", lock_a);
  CHECK(access(lock_b, F_OK) == 0, "session B lock file missing at %s", lock_b);
  CHECK(strcmp(lock_a, lock_b) != 0, "lock paths equal");
  unlock_gpu_device(&dev_lock_a);
  unlock_gpu_device(&dev_lock_b);
  unsetenv(SESSION_PATH_ENV);
  session_paths_reset();
}

static void test_downstream_chain(void) {
  printf("downstream provider chain, symbol passthrough and cleanup:\n");
  reset_env();
  const char *fixture = fixture_path();
  CHECK(access(fixture, F_OK) == 0, "downstream fixture missing at %s", fixture);
  write_quota("sess-chain", 1, 512);
  seed_pids(BASE_DIR "/sess-chain", 0);
  clear_log();
  setenv("VGPU_CHECKPOINT_LIBRARY", fixture, 1);
  setenv("SESSION_FIXTURE_LOG", FIXTURE_LOG, 1);
  CHECK(provider->start() == 0, "start with downstream fixture failed");
  check_log("start:\n");
  CHECK(provider->restore("sess-chain") == 0, "restore through chain failed");
  CHECK(provider->checkpoint("sess-chain") == 0, "checkpoint through chain failed");
  CHECK(lupinecr_cuda_symbol_v1("cuMemFree_v2") == NULL,
        "symbol passthrough default should be NULL");
  setenv("SESSION_FIXTURE_SYMBOL", "1", 1);
  void *sym = lupinecr_cuda_symbol_v1("cuMemFree_v2");
  CHECK(sym == (void *)(uintptr_t)0x5151, "symbol passthrough value %p", sym);
  unsetenv("SESSION_FIXTURE_SYMBOL");
  provider->stop();
  check_log("start:\nrestore:sess-chain\ncheckpoint:sess-chain\n"
            "symbol:cuMemFree_v2\nsymbol:cuMemFree_v2\nstop:\n");
  CHECK(pid_list_equals(BASE_DIR "/sess-chain/pids.config", (int[]){1}, 1),
        "stop through chain did not remove pid");
  /* After stop the downstream handle is gone: symbol lookup is NULL and does
   * not reach the fixture. */
  CHECK(lupinecr_cuda_symbol_v1("post-stop") == NULL,
        "post-stop symbol lookup not NULL");
  provider->stop();
  check_log("start:\nrestore:sess-chain\ncheckpoint:sess-chain\n"
            "symbol:cuMemFree_v2\nsymbol:cuMemFree_v2\nstop:\n");
  reset_env();
}

static void test_downstream_refusal(void) {
  printf("downstream refusal rolls back registration; broken downstream refuses:\n");
  reset_env();
  const char *fixture = fixture_path();
  write_quota("sess-chain-ref", 1, 512);
  seed_pids(BASE_DIR "/sess-chain-ref", 0);
  clear_log();
  setenv("VGPU_CHECKPOINT_LIBRARY", fixture, 1);
  setenv("SESSION_FIXTURE_LOG", FIXTURE_LOG, 1);
  setenv("SESSION_FIXTURE_RESTORE_RC", "1", 1);
  CHECK(provider->start() == 0, "start with refusing downstream returned failure");
  CHECK(provider->restore("sess-chain-ref") != 0,
        "restore accepted downstream refusal");
  CHECK(pid_list_equals(BASE_DIR "/sess-chain-ref/pids.config", (int[]){1}, 1),
        "downstream refusal left this pid registered");
  check_log("start:\nrestore:sess-chain-ref\n");
  provider->stop();
  check_log("start:\nrestore:sess-chain-ref\nstop:\n");
  reset_env();

  struct {
    const char *name;
    int set_library;
    const char *bad_path;
    int bad_abi;
    int no_provider;
    int start_rc;
    int outer_same;
    const char *want_log;
  } cases[] = {
      {"missing library", 1, TEST_ROOT "/no-such-downstream.so", 0, 0, 0, 0, ""},
      {"wrong ABI version", 1, NULL, 2, 0, 0, 0, ""},
      {"short provider struct", 1, NULL, 3, 0, 0, 0, ""},
      {"provider symbol NULL", 1, NULL, 0, 1, 0, 0, ""},
      {"start() failure", 1, NULL, 0, 0, 1, 0, "start:\n"},
      {"same library as outer", 1, NULL, 0, 0, 0, 1, ""},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    reset_env();
    clear_log();
    const char *lib = cases[i].bad_path != NULL ? cases[i].bad_path : fixture;
    setenv("VGPU_CHECKPOINT_LIBRARY", lib, 1);
    if (cases[i].outer_same) {
      setenv("LUPINE_CHECKPOINT_LIBRARY", lib, 1);
    }
    setenv("SESSION_FIXTURE_LOG", FIXTURE_LOG, 1);
    if (cases[i].bad_abi != 0) {
      char v[16];
      snprintf(v, sizeof(v), "%d", cases[i].bad_abi);
      setenv("SESSION_FIXTURE_BAD_ABI", v, 1);
    }
    if (cases[i].no_provider) {
      setenv("SESSION_FIXTURE_NO_PROVIDER", "1", 1);
    }
    if (cases[i].start_rc != 0) {
      char v[16];
      snprintf(v, sizeof(v), "%d", cases[i].start_rc);
      setenv("SESSION_FIXTURE_START_RC", v, 1);
    }
    CHECK(provider->start() == 0, "%s: start() should return 0", cases[i].name);
    CHECK(provider->restore("sess-chain-ref") != 0,
          "%s: restore() did not refuse", cases[i].name);
    CHECK(pid_list_equals(BASE_DIR "/sess-chain-ref/pids.config", (int[]){1}, 1),
          "%s: restore registered a pid before refusing", cases[i].name);
    CHECK(getenv(SESSION_PATH_ENV) == NULL,
          "%s: restore published a session path before refusing", cases[i].name);
    check_log(cases[i].want_log);
    provider->stop();
    check_log(cases[i].want_log);
  }

  /* stop() resets the broken state so a later good provider can be used. */
  reset_env();
  clear_log();
  setenv("VGPU_CHECKPOINT_LIBRARY", fixture, 1);
  setenv("SESSION_FIXTURE_LOG", FIXTURE_LOG, 1);
  CHECK(provider->start() == 0, "recovery start failed");
  CHECK(provider->restore("sess-chain-ref") == 0,
        "restore failed after broken downstream was cleared by stop()");
  provider->stop();
  check_log("start:\nrestore:sess-chain-ref\nstop:\n");
  CHECK(pid_list_equals(BASE_DIR "/sess-chain-ref/pids.config", (int[]){1}, 1),
        "recovery stop did not remove pid");
  reset_env();
}

int main(void) {
  if (system("rm -rf " TEST_ROOT) != 0) {
    /* first run: nothing to remove */
  }
  setenv(SESSION_BASE_ENV, BASE_DIR, 1);
  if (session_mkdir_p(BASE_DIR) != 0) {
    printf("[FAIL] could not create %s: %s\n", BASE_DIR, strerror(errno));
    return 1;
  }
  reset_env();
  provider = lupinecr_get_lupine_provider_v1();
  if (provider == NULL) {
    printf("[FAIL] provider unavailable\n");
    return 1;
  }

  test_provider_abi();
  test_invalid_ids();
  test_quota_fail_closed();
  test_restore_stop_and_visibility();
  test_registration_failure();
  test_session_lock_isolation();
  test_downstream_chain();
  test_downstream_refusal();

  if (g_failures != 0) {
    printf("\ntest_session_provider: %d checks, %d failure(s)\n", g_checks, g_failures);
    return 1;
  }
  printf("\ntest_session_provider: %d checks, 0 failures\n", g_checks);
  return 0;
}
