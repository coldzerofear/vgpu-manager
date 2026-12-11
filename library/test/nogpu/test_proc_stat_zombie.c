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

/* is_zombie_proc() decides whether a process's vmem record is kicked out, so
 * a false "zombie" drops the record of a live process that still holds
 * memory. Two ways it used to be wrong: it looked at the state of the thread
 * group leader only (which reads 'Z' after the main thread pthread_exit()s
 * under live workers), and it scanned fields by whitespace (a comm such as
 * "x Zed" shifted the state). Pure text cases first, then real processes. */
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

extern int proc_stat_is_zombie(const char *text);
extern int is_zombie_proc(int pid);

static int failures = 0;
static int checks = 0;

#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    checks++;                                                                  \
    if (!(cond)) {                                                             \
      failures++;                                                              \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);                              \
      printf(__VA_ARGS__);                                                     \
      printf("\n");                                                            \
    }                                                                          \
  } while (0)

/* Fields 4..19 (16 of them), then num_threads (20) and a few more. */
#define F4_19 "1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16"

static void text_cases(void) {
  CHECK(proc_stat_is_zombie("42 (bash) S " F4_19 " 1 0 0") == 0, "ordinary process");
  CHECK(proc_stat_is_zombie("42 (bash) Z " F4_19 " 1 0 0") == 1, "Z with one thread");
  CHECK(proc_stat_is_zombie("42 (bash) Z " F4_19 " 0 0 0") == 1, "Z with no threads counted");
  CHECK(proc_stat_is_zombie("42 (bash) Z " F4_19 " 3 0 0") == 0, "Z leader with live workers");
  CHECK(proc_stat_is_zombie("42 (bash) R " F4_19 " 1 0 0") == 0, "running");
  CHECK(proc_stat_is_zombie("42 (a b) Z " F4_19 " 1 0 0") == 1, "comm with a space, zombie");
  CHECK(proc_stat_is_zombie("42 (x Zed) S " F4_19 " 1 0 0") == 0, "comm \"x Zed\" read as state Z");
  CHECK(proc_stat_is_zombie("42 (x Z) S " F4_19 " 1 0 0") == 0, "comm ending in ' Z'");
  CHECK(proc_stat_is_zombie("42 (a) Z (b) S " F4_19 " 1 0 0") == 0, "comm with ') ' inside, live");
  CHECK(proc_stat_is_zombie("42 (a) S) Z " F4_19 " 1 0 0") == 1, "comm with ')' inside, zombie");
  CHECK(proc_stat_is_zombie("42 () Z " F4_19 " 1 0 0") == 1, "empty comm, zombie");
  CHECK(proc_stat_is_zombie("42 (bash) Z " F4_19 " 1\n") == 1, "trailing newline right after num_threads");

  /* unparseable: alive (the conservative side) */
  CHECK(proc_stat_is_zombie(NULL) == 0, "NULL");
  CHECK(proc_stat_is_zombie("") == 0, "empty");
  CHECK(proc_stat_is_zombie("42 (bash") == 0, "no closing paren");
  CHECK(proc_stat_is_zombie("42 (bash)") == 0, "nothing after comm");
  CHECK(proc_stat_is_zombie("42 (bash) Z") == 0, "state only");
  CHECK(proc_stat_is_zombie("42 (bash) Z 1 2 3 4 5") == 0, "truncated before num_threads");
  CHECK(proc_stat_is_zombie("42 (bash) Z " F4_19) == 0, "ends right before num_threads");
  CHECK(proc_stat_is_zombie("42 (bash) Z " F4_19 " x 0") == 0, "num_threads not a number");
  CHECK(proc_stat_is_zombie("42 (bash) Z " F4_19 " -1 0") == 0, "negative num_threads");
}

static void *sleeper(void *arg) {
  (void)arg;
  sleep(30);
  return NULL;
}

/* Waits until /proc says the child is in the wanted state, up to ~5 s. */
static int wait_for_state(pid_t pid, int want_zombie) {
  for (int i = 0; i < 500; i++) {
    int z = is_zombie_proc((int)pid);
    if (z == want_zombie) return 1;
    usleep(10000);
  }
  return 0;
}

static void real_processes(void) {
  /* 1. main thread exits under a live worker: state Z, but not a zombie */
  pid_t kid = fork();
  if (kid == 0) {
    pthread_t t;
    pthread_create(&t, NULL, sleeper, NULL);
    pthread_exit(NULL);
  }
  CHECK(kid > 0, "fork: %s", strerror(errno));
  if (kid > 0) {
    usleep(300000);
    char path[64], line[2048] = "";
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)kid);
    FILE *fp = fopen(path, "r");
    if (fp != NULL) {
      if (fgets(line, sizeof(line), fp) == NULL) line[0] = '\0';
      fclose(fp);
    }
    const char *rp = strrchr(line, ')');
    /* control: the premise holds, the leader really reads Z */
    CHECK(rp != NULL && rp[2] == 'Z', "premise: leader state is not Z in \"%s\"", line);
    CHECK(is_zombie_proc((int)kid) == 0, "live process with an exited main thread judged a zombie");
    kill(kid, SIGKILL);
    waitpid(kid, NULL, 0);
  }

  /* 2. comm that looks like a state */
  kid = fork();
  if (kid == 0) {
    prctl(PR_SET_NAME, "x Zed");
    sleep(30);
    _exit(0);
  }
  CHECK(kid > 0, "fork: %s", strerror(errno));
  if (kid > 0) {
    usleep(300000);
    CHECK(is_zombie_proc((int)kid) == 0, "comm \"x Zed\" judged a zombie");
    kill(kid, SIGKILL);
    waitpid(kid, NULL, 0);
  }

  /* 3. an exited child nobody waited for: a zombie. Same comm trick, to show
   * a real zombie is still found when the comm is hostile. */
  kid = fork();
  if (kid == 0) {
    prctl(PR_SET_NAME, "x (Zed) S");
    _exit(0);
  }
  CHECK(kid > 0, "fork: %s", strerror(errno));
  if (kid > 0) {
    CHECK(wait_for_state(kid, 1), "an unreaped child is not judged a zombie");
    waitpid(kid, NULL, 0);
    CHECK(is_zombie_proc((int)kid) == -1, "a reaped child is not reported as gone");
  }

  CHECK(is_zombie_proc(0) == -1 && is_zombie_proc(-5) == -1, "bad pid");
  CHECK(is_zombie_proc((int)getpid()) == 0, "this process judged a zombie");
}

int main(void) {
  text_cases();
  real_processes();
  printf("test_proc_stat_zombie: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
