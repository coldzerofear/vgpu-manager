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

/* The checking side of the orphaned export registry has no side effects
 * (docs/library_orphan_export_accounting_design.md 3.3): it creates neither the
 * directory nor the file, sees a registry an exporter creates later, and reads
 * one it may not write. A process of its own, so that nothing has mapped the
 * registry before these run. */
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>

#include "include/hook.h"
#include "orphan_test.h"

static void query(void) {
  for (int i = 0; i < 3; i++) {
    CHECK(orphan_registry_active() == 0, "active without a registry");
    CHECK(orphan_released_bytes(0) == 0, "bytes without a registry");
  }
}

static int entries(const char *dir) {
  DIR *d = opendir(dir);
  REQUIRE(d != NULL, "opendir %s: %s", dir, strerror(errno));
  int n = 0;
  for (struct dirent *e; (e = readdir(d)) != NULL;) {
    n += strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0;
  }
  closedir(d);
  return n;
}

/* The vmem directory is the plugin's to make: a checker must not. */
static void no_directory(const char *session) {
  const char *dir = session_path(SESSION_VMEM_DIR);
  REQUIRE(rmdir(dir) == 0, "rmdir %s: %s", dir, strerror(errno));
  query();
  struct stat st;
  CHECK(stat(dir, &st) != 0 && errno == ENOENT, "the checker created %s", dir);
  REQUIRE(session_make_dirs(session) == 0, "session_make_dirs");
}

static void no_file(void) {
  const char *dir = session_path(SESSION_VMEM_DIR);
  struct stat before, after;
  REQUIRE(stat(dir, &before) == 0, "stat %s", dir);
  int n = entries(dir);
  query();
  REQUIRE(stat(dir, &after) == 0, "stat %s", dir);
  CHECK(entries(dir) == n, "the checker left %d entries in %s", entries(dir) - n, dir);
  CHECK(before.st_mtim.tv_sec == after.st_mtim.tv_sec && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec,
        "the checker changed %s", dir);
  CHECK(access(session_path(SESSION_ORPHAN_FILE), F_OK) != 0, "the checker created the registry");
  CHECK(orphan_fdinfo_reads() == 0, "fdinfo read without a registry");
}

/* "No registry" is not remembered: an exporter may create it any time. */
static void created_later(void) {
  int release;
  pid_t child = exporter_child(1, 0, &release);
  CHECK(orphan_registry_active() == 1, "a registry created later is not seen");
  CHECK(orphan_released_bytes(1) == MIB, "its orphan is not counted: %llu",
        (unsigned long long)orphan_released_bytes(1));
  reap(child, release);
}

/* A checker that may only read the registry (a read-only mount, another uid)
 * still counts. Its own process, so it opens the registry afresh. */
static void read_only(void) {
  if (geteuid() == 0) {
    printf("  (read-only registry: not exercised as root)\n");
    return;
  }
  int release;
  pid_t exporter = exporter_child(2, 0, &release);
  const char *dir = session_path(SESSION_VMEM_DIR), *file = session_path(SESSION_ORPHAN_FILE);
  REQUIRE(chmod(file, 0444) == 0 && chmod(dir, 0555) == 0, "chmod: %s", strerror(errno));
  pid_t checker = fork();
  REQUIRE(checker >= 0, "fork");
  if (checker == 0) {
    _exit(orphan_registry_active() == 1 && orphan_released_bytes(2) == MIB ? 0 : 1);
  }
  int status;
  REQUIRE(waitpid(checker, &status, 0) == checker, "waitpid");
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a read-only checker did not count");
  REQUIRE(chmod(dir, 0755) == 0 && chmod(file, 0666) == 0, "chmod back");
  reap(exporter, release);
}

/* A file that is not a registry of this layout is not read as one. A process
 * and a session of its own, so the checker opens it afresh. */
static void foreign_file(void) {
  pid_t child = fork();
  REQUIRE(child >= 0, "fork");
  if (child == 0) {
    char base[] = "/tmp/vgpu_orphan_foreign.XXXXXX", session[64];
    if (mkdtemp(base) == NULL) _exit(2);
    snprintf(session, sizeof(session), "%s/sess", base);
    if (session_make_dirs(session) != 0) _exit(2);
    setenv(SESSION_PATH_ENV, session, 1);
    session_paths_reset();
    static unsigned char junk[ORPHAN_REGISTRY_FILE_SIZE];
    memset(junk, 0xff, sizeof(junk));
    FILE *f = fopen(session_path(SESSION_ORPHAN_FILE), "w");
    if (f == NULL || fwrite(junk, 1, sizeof(junk), f) != sizeof(junk) || fclose(f) != 0) _exit(2);
    _exit(orphan_registry_active() == 0 && orphan_released_bytes(0) == 0 ? 0 : 1);
  }
  int status;
  REQUIRE(waitpid(child, &status, 0) == child, "waitpid");
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a foreign file was read as a registry (%d)",
        WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

int main(void) {
  test_session();
  char session[512];
  snprintf(session, sizeof(session), "%s", getenv(SESSION_PATH_ENV));
  no_directory(session);
  no_file();
  created_later();
  read_only();
  foreign_file();
  return test_report("test_orphan_checker");
}
