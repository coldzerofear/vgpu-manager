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

/* A surviving signal must keep a live process's virtual-memory charge.
 * A normal exit must remove the whole PID slot, including any live charge. */
#include <cuda.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test_ledger.h"
#include "test_utils.h"

#define ALLOC_BYTES (32LL * 1024 * 1024)

static volatile sig_atomic_t signal_seen;

static void remember_signal(int signum) {
  signal_seen = signum;
}

static int expect_charge(const char *stage, long long expected) {
  long long actual = ledger_used_self();
  printf("  %s: %lld bytes (expected %lld)\n", stage, actual, expected);
  return actual == expected ? 0 : 1;
}

static int exercise_signal_and_exit(void) {
  struct sigaction action = {.sa_handler = remember_signal};
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGTERM, &action, NULL) != 0) {
    perror("sigaction");
    return 1;
  }

  CUdevice device;
  CUcontext context;
  CUdeviceptr first, second;
  CHECK_DRV_API(cuInit(0));
  CHECK_DRV_API(cuDeviceGet(&device, TEST_DEVICE_ID));
  CHECK_DRV_API(CUCTX_CREATE(&context, 0, device));
  CHECK_DRV_API(cuMemAllocManaged(&first, ALLOC_BYTES, CU_MEM_ATTACH_GLOBAL));
  CHECK_DRV_API(cuMemAllocManaged(&second, ALLOC_BYTES, CU_MEM_ATTACH_GLOBAL));
  ledger_open();
  int failed = expect_charge("before SIGTERM", 2 * ALLOC_BYTES);

  if (raise(SIGTERM) != 0 || signal_seen != SIGTERM) {
    fprintf(stderr, "application SIGTERM handler did not run\n");
    return 1;
  }
  failed |= expect_charge("after the application SIGTERM handler returned", 2 * ALLOC_BYTES);
  CHECK_DRV_API(cuMemFree(first));
  failed |= expect_charge("after one explicit free", ALLOC_BYTES);
  /* The second allocation stays live until the process exits. */
  return failed;
}

static int expect_pid_removed(pid_t child) {
  ledger_open();
  if (g_ledger == NULL) {
    fprintf(stderr, "could not inspect the shared ledger after the child exited\n");
    return 1;
  }
  /* Read the file directly. A CUDA call in this parent could reap the
   * stale PID and conceal a failure of the child's atexit cleanup. */
  for (int d = 0; d < LEDGER_MAX_DEVICES; d++) {
    unsigned int count = g_ledger->devices[d].processes_size;
    if (count > LEDGER_MAX_PIDS) return 1;
    for (unsigned int i = 0; i < count; i++) {
      if (g_ledger->devices[d].processes[i].pid == child) {
        fprintf(stderr, "  exited child still holds %zu bytes in device slot %d\n",
                g_ledger->devices[d].processes[i].used, d);
        return 1;
      }
    }
  }
  puts("  child's shared ledger entries removed by normal exit");
  return 0;
}

int main(int argc, char **argv) {
  if (argc == 2 && strcmp(argv[1], "--child") == 0) {
    return exercise_signal_and_exit();
  }
  VGPU_REQUIRE_PRELOAD();
  pid_t child = fork();
  if (child < 0) {
    perror("fork");
    return 1;
  }
  if (child == 0) {
    /* Start with a fresh CUDA driver rather than running CUDA after fork. */
    execl("/proc/self/exe", argv[0], "--child", (char *)NULL);
    _exit(127);
  }

  int status;
  pid_t waited;
  do {
    waited = waitpid(child, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited != child) {
    perror("waitpid");
    return 1;
  }
  if (!WIFEXITED(status)) {
    fprintf(stderr, "child did not exit normally\n");
    return 1;
  }
  int failed = WEXITSTATUS(status) != 0;
  failed |= expect_pid_removed(child);
  return vgpu_test_verdict(failed, 0);
}
