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

/* The NSpid line of /proc/<pid>/status, read through the host's /proc, is
 * how a process in a container recognises its own entry among the host PIDs
 * NVML lists: the last field is the pid in the innermost namespace. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int status_nspid_innermost(FILE *fp, int *pid);

static int failures = 0;
static int checks = 0;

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

static int parse(const char *text, int *pid) {
  FILE *fp = fmemopen((void *)text, strlen(text), "r");
  if (fp == NULL) {
    return -2;
  }
  int r = status_nspid_innermost(fp, pid);
  fclose(fp);
  return r;
}

int main(void) {
  int pid = -7;
  CHECK(parse("Name:\tvkcube\nTgid:\t4242\nPid:\t4242\nNSpid:\t4242\t17\nNSpgid:\t4242\t17\n", &pid) == 0 && pid == 17,
        "container process: %d", pid);
  pid = -7;
  CHECK(parse("Name:\tx\nNSpid:\t31337\n", &pid) == 0 && pid == 31337, "host process: %d", pid);
  pid = -7;
  CHECK(parse("Name:\tx\nNSpid:\t900\t50\t3\n", &pid) == 0 && pid == 3, "nested namespaces: %d", pid);
  pid = -7;
  CHECK(parse("Name:\tx\nNSpid:\t900\t50\t3   \n", &pid) == 0 && pid == 3, "trailing blanks: %d", pid);
  /* NSpgid / NSsid must not be taken for NSpid */
  pid = -7;
  CHECK(parse("Name:\tx\nNSpgid:\t1\t2\nNSsid:\t1\t2\n", &pid) == -1 && pid == -7, "no NSpid line: %d", pid);
  CHECK(parse("Name:\tx\nNSpid:\t\n", &pid) == -1, "empty NSpid");
  CHECK(parse("Name:\tx\nNSpid:\tabc\n", &pid) == -1, "not a number");
  CHECK(parse("Name:\tx\nNSpid:\t12x\n", &pid) == -1, "trailing garbage");
  CHECK(parse("Name:\tx\nNSpid:\t0\n", &pid) == -1, "pid 0");
  CHECK(parse("Name:\tx\nNSpid:\t99999999999999\n", &pid) == -1, "out of range");
  CHECK(parse("", &pid) == -1, "empty stream");
  /* the real thing: our own status ends its NSpid in getpid(). Kernels
   * before 4.1 have no NSpid line at all; then the parser must say so. */
  FILE *self = fopen("/proc/self/status", "r");
  if (self != NULL) {
    char line[512];
    int has_nspid = 0;
    while (fgets(line, sizeof(line), self) != NULL) {
      has_nspid |= strncmp(line, "NSpid:", 6) == 0;
    }
    rewind(self);
    pid = -7;
    int r = status_nspid_innermost(self, &pid);
    fclose(self);
    if (has_nspid) {
      CHECK(r == 0 && pid == (int)getpid(), "own status: %d, getpid %d", pid, (int)getpid());
    } else {
      CHECK(r == -1, "own status without NSpid parsed: %d", pid);
      fprintf(stderr, "note: this kernel has no NSpid line in /proc/self/status\n");
    }
  }
  fprintf(stderr, "test_nspid_parse: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
