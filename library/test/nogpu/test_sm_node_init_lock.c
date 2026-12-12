/*
Copyright 2024-2026 coldzerofear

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

#include "hook.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef F_OFD_SETLK
#define F_OFD_SETLK 37
#endif
#ifndef F_OFD_SETLKW
#define F_OFD_SETLKW 38
#endif

#define CHECK(expr) do { \
  if (!(expr)) { \
    fprintf(stderr, "line %d: %s failed (errno=%d)\n", __LINE__, #expr, errno); \
    exit(1); \
  } \
} while (0)

enum map_stage {
  MAP_NORMALLY,
  PAUSE_BEFORE_MAP,
  PAUSE_AFTER_MAP,
};

extern resource_data_t *g_vgpu_config;
static resource_data_t g_test_config;
static int g_force_posix;
static enum map_stage g_stage;
static int g_worker_channel;

int __real_fcntl(int fd, int cmd, ...);
int __wrap_fcntl(int fd, int cmd, ...) {
  if (cmd == F_GETFD) return __real_fcntl(fd, cmd);
  if (g_force_posix && (cmd == F_OFD_SETLK || cmd == F_OFD_SETLKW)) {
    errno = EINVAL;
    return -1;
  }
  va_list ap;
  va_start(ap, cmd);
  struct flock *fl = va_arg(ap, struct flock *);
  va_end(ap);
  return __real_fcntl(fd, cmd, fl);
}

static void send_event(int fd, char event) {
  CHECK(write(fd, &event, 1) == 1);
}

static void expect_event(int fd, char expected) {
  char event;
  CHECK(read(fd, &event, 1) == 1 && event == expected);
}

void *__real_sm_node_file_map(shared_file_t *file);
void *__wrap_sm_node_file_map(shared_file_t *file) {
  if (g_stage == PAUSE_BEFORE_MAP) {
    send_event(g_worker_channel, 'M');
    expect_event(g_worker_channel, 'C');
  }
  void *region = __real_sm_node_file_map(file);
  if (g_stage == PAUSE_AFTER_MAP) {
    CHECK(region != MAP_FAILED);
    send_event(g_worker_channel, 'M');
    expect_event(g_worker_channel, 'C');
  }
  return region;
}

static void *initialize_region(void *unused) {
  (void)unused;
  sm_node_region_t *region = NULL;
  CHECK(map_sm_node_region(&region) == 0 && region != NULL);
  CHECK(region->magic == SM_NODE_MAGIC && region->layout_version == SM_NODE_LAYOUT_VERSION);
  CHECK(region->devices[0].up_limit == g_test_config.devices[0].hard_core);
  return region;
}

/* Probe the far end of the file so a byte-zero-only lock also fails the test. */
static int try_region_lock(int cmd) {
  int fd = open(SM_NODE_FILE_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  CHECK(fd >= 0);
  struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = SM_NODE_FILE_SIZE - 1, .l_len = 1};
  int rc = fcntl(fd, cmd, &fl);
  int error = errno;
  CHECK(close(fd) == 0);
  if (rc == 0) return 1;
  if (error == EACCES || error == EAGAIN) return 0;
  errno = error;
  return -1;
}

static void run_owner(int control, enum map_stage stage, int posix) {
  alarm(10);
  int worker[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, worker) == 0);
  g_stage = stage;
  g_worker_channel = worker[1];
  g_force_posix = posix;
  pthread_t thread;
  CHECK(pthread_create(&thread, NULL, initialize_region, NULL) == 0);
  expect_event(worker[0], 'M');

  if (posix) {
    send_event(control, 'R');
    expect_event(control, 'C');
    send_event(worker[0], 'C');
    void *region;
    CHECK(pthread_join(thread, &region) == 0);
    /* Keep the mapping live while the test verifies the lock was released. */
    send_event(control, 'D');
    char event;
    CHECK(read(control, &event, 1) == 0);
    CHECK(munmap(region, SM_NODE_FILE_SIZE) == 0);
    _exit(0);
  }

  pid_t survivor = fork();
  CHECK(survivor >= 0);
  if (survivor == 0) {
    alarm(8);
    send_event(control, 'R');
    char event;
    CHECK(read(control, &event, 1) == 0);
    _exit(0);
  }
  for (;;) pause();
}

static void test_initializer(enum map_stage stage, int posix) {
  int control[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, control) == 0);
  pid_t owner = fork();
  CHECK(owner >= 0);
  if (owner == 0) {
    close(control[0]);
    run_owner(control[1], stage, posix);
    _exit(1);
  }
  close(control[1]);
  expect_event(control[0], 'R');
  /* POSIX and OFD record locks conflict over the same range. */
  CHECK(try_region_lock(F_SETLK) == 0);

  int status;
  if (posix) {
    send_event(control[0], 'C');
    expect_event(control[0], 'D');
  } else {
    CHECK(kill(owner, SIGKILL) == 0 && waitpid(owner, &status, 0) == owner &&
          WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
  }
  int acquired = try_region_lock(F_SETLK);
  if (acquired == 1) {
    void *region = initialize_region(NULL);
    CHECK(munmap(region, SM_NODE_FILE_SIZE) == 0);
  }
  close(control[0]);
  /* Reap either the normal POSIX initializer or the adopted OFD child. */
  CHECK(waitpid(posix ? owner : -1, &status, 0) > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  CHECK(acquired == 1);
  printf("sm_node: %s retained whole-file exclusion and released the lock with a live mapping/child\n",
         posix ? "POSIX after mapping" : stage == PAUSE_BEFORE_MAP ? "OFD before mapping" : "OFD after mapping");
}

int main(void) {
  alarm(25);
  CHECK(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
  char root[] = "/tmp/vgpu-sm-init-lock.XXXXXX";
  CHECK(mkdtemp(root) != NULL && setenv(SESSION_PATH_ENV, root, 1) == 0);
  CHECK(session_mkdir_p(SM_NODE_PATH) == 0);
  g_vgpu_config = &g_test_config;
  g_test_config.devices[0].hard_core = 13;
  int ofd = try_region_lock(F_OFD_SETLK);
  CHECK(ofd == 1 || (ofd < 0 && errno == EINVAL));
  if (ofd == 1) {
    test_initializer(PAUSE_BEFORE_MAP, 0);
    CHECK(unlink(SM_NODE_FILE_PATH) == 0);
    test_initializer(PAUSE_AFTER_MAP, 0);
    CHECK(unlink(SM_NODE_FILE_PATH) == 0);
  } else {
    puts("sm_node: SKIP native OFD cases, kernel does not support OFD locks");
  }
  test_initializer(PAUSE_AFTER_MAP, 1);
  CHECK(unlink(SM_NODE_FILE_PATH) == 0 && rmdir(SM_NODE_PATH) == 0 && rmdir(root) == 0);
  return 0;
}
