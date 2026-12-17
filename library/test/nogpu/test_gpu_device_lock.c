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

#include "include/hook.h"

#include <errno.h>
#include <fcntl.h>
#include <semaphore.h>
#include <sys/mman.h>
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

static int force_posix;
static sem_t ready, release;
static int opened_fd;
static _Thread_local int report_wait;
static _Thread_local int report_shared_open;

int __real_pthread_mutex_lock(pthread_mutex_t *mutex);
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex) {
  if (report_shared_open) {
    report_shared_open = 0;
    CHECK(sem_post(&ready) == 0);
  }
  return __real_pthread_mutex_lock(mutex);
}

int __real_fcntl(int fd, int cmd, ...);
int __wrap_fcntl(int fd, int cmd, ...) {
  if (cmd == F_GETFD) return __real_fcntl(fd, cmd);
  va_list ap;
  va_start(ap, cmd);
  struct flock *lock = va_arg(ap, struct flock *);
  va_end(ap);
  if (force_posix && (cmd == F_OFD_SETLK || cmd == F_OFD_SETLKW)) {
    errno = EINVAL;
    return -1;
  }
  if (report_wait && lock->l_type == F_WRLCK) opened_fd = fd;
  return __real_fcntl(fd, cmd, lock);
}

int __real_nanosleep(const struct timespec *req, struct timespec *rem);
int __wrap_nanosleep(const struct timespec *req, struct timespec *rem) {
  if (report_wait) {
    report_wait = 0;
    CHECK(sem_post(&ready) == 0);
  }
  return __real_nanosleep(req, rem);
}

static int external_file_can_lock(const char *path, int inherited_fd) {
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    if (inherited_fd >= 0 && (__real_fcntl(inherited_fd, F_GETFD) != -1 || errno != EBADF)) _exit(2);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) _exit(3);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    int rc = __real_fcntl(fd, F_SETLK, &lock);
    _exit(rc == 0 ? 0 : (errno == EACCES || errno == EAGAIN ? 1 : 4));
  }
  int status;
  CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) <= 1);
  return WEXITSTATUS(status) == 0;
}

static int external_can_lock(int index, int inherited_fd) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/vgpu_%d.lock", session_path(SESSION_LOCK_DIR), index);
  return external_file_can_lock(path, inherited_fd);
}

static void *wait_on_device(void *unused) {
  (void)unused;
  report_wait = 1;
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  int fd = lock_gpu_device(&lock, 0);
  unlock_gpu_device(&lock);
  if (report_wait) CHECK(sem_post(&ready) == 0);
  return fd < 0 ? NULL : (void *)1;
}

static void test_wait_cancel(int posix) {
  force_posix = posix;
  opened_fd = -1;
  gpu_device_lock_t first = GPU_DEVICE_LOCK_INITIALIZER;
  gpu_device_lock_t second = GPU_DEVICE_LOCK_INITIALIZER;
  CHECK(lock_gpu_device(&first, 0) >= 0);
  CHECK(lock_gpu_device(&second, 1) >= 0);
  unlock_gpu_device(&second);
  CHECK(!external_can_lock(0, first.fd));

  pthread_t thread;
  CHECK(pthread_create(&thread, NULL, wait_on_device, NULL) == 0);
  CHECK(sem_wait(&ready) == 0);
  /* POSIX may not open a second fd on the same inode. OFD waits using its
   * own fd, and cancellation must close that fd. */
  CHECK(posix ? opened_fd == -1 : opened_fd >= 0);
  CHECK(pthread_cancel(thread) == 0);
  void *result;
  CHECK(pthread_join(thread, &result) == 0 && result == PTHREAD_CANCELED);
  if (!posix) CHECK(__real_fcntl(opened_fd, F_GETFD) == -1 && errno == EBADF);
  CHECK(!external_can_lock(0, -1));
  unlock_gpu_device(&first);
  CHECK(external_can_lock(0, -1));
  CHECK(lock_gpu_device(&first, 0) >= 0);
  unlock_gpu_device(&first);
  printf("  %s: same-device exclusion, independent devices, fork and wait cancellation passed\n",
         posix ? "POSIX" : "OFD");
}

static void *hold_device_transaction(void *arg) {
  gpu_device_lock_t lock = GPU_DEVICE_LOCK_INITIALIZER;
  CHECK(lock_gpu_device(&lock, 0) >= 0);
  opened_fd = lock.fd;
  CHECK(sem_post(&ready) == 0);
  CHECK(sem_wait(&release) == 0);
  pthread_testcancel();
  *(int *)arg = 1;
  unlock_gpu_device(&lock);
  pthread_testcancel();
  return NULL;
}

static void test_cancel_after_acquire(void) {
  pthread_t thread;
  int committed = 0;
  CHECK(pthread_create(&thread, NULL, hold_device_transaction, &committed) == 0);
  CHECK(sem_wait(&ready) == 0);
  CHECK(pthread_cancel(thread) == 0);
  CHECK(!external_can_lock(0, opened_fd));
  CHECK(sem_post(&release) == 0);
  void *result;
  CHECK(pthread_join(thread, &result) == 0 && result == PTHREAD_CANCELED);
  CHECK(committed && __real_fcntl(opened_fd, F_GETFD) == -1 && errno == EBADF);
  CHECK(external_can_lock(0, -1));
  puts("  cancellation after acquisition let the transaction commit and release the lock");
}

static void test_child_can_reuse_fd(void) {
  gpu_device_lock_t inherited = GPU_DEVICE_LOCK_INITIALIZER;
  CHECK(lock_gpu_device(&inherited, 0) >= 0);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    int old_fd = inherited.fd;
    int replacement = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (replacement < 0) _exit(1);
    if (replacement != old_fd) {
      if (dup2(replacement, old_fd) != old_fd) _exit(2);
      close(replacement);
    }
    unlock_gpu_device(&inherited);
    if (__real_fcntl(old_fd, F_GETFD) < 0) _exit(3);
    close(old_fd);
    gpu_device_lock_t fresh = GPU_DEVICE_LOCK_INITIALIZER;
    if (lock_gpu_device(&fresh, 1) < 0) _exit(4);
    unlock_gpu_device(&fresh);
    _exit(0);
  }
  int status;
  CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  CHECK(!external_can_lock(0, inherited.fd));
  unlock_gpu_device(&inherited);
  puts("  fork child reused an inherited lock fd number without closing its replacement");
}

static void run_mode(int posix) {
  /* Isolate the mode probe so each run starts with a fresh process. */
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    alarm(15);
    test_wait_cancel(posix);
    test_cancel_after_acquire();
    test_child_can_reuse_fd();
    exit(0);
  }
  int status;
  CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void *open_shared_file(void *arg) {
  session_path_id domain = *(session_path_id *)arg;
  shared_file_t file = SHARED_FILE_INITIALIZER;
  report_shared_open = 1;
  pthread_cleanup_push(shared_file_close, &file);
  if (domain == SESSION_SM_UTIL) {
    CHECK(watcher_file_open(&file, O_RDONLY) >= 0);
  } else {
    CHECK(config_file_open(&file, O_RDONLY) >= 0);
  }
  pthread_cleanup_pop(1);
  if (report_shared_open) CHECK(sem_post(&ready) == 0);
  return NULL;
}

static void test_shared_file_guard(session_path_id domain) {
  force_posix = 1;
  shared_file_t file = SHARED_FILE_INITIALIZER;
  pthread_t thread;
  pthread_cleanup_push(shared_file_close, &file);
  if (domain == SESSION_SM_UTIL) {
    CHECK(device_util_write_lock(&file, 0) >= 0);
  } else {
    CHECK(config_file_open(&file, O_RDWR) >= 0 && shared_file_set_lock(&file, 0, F_WRLCK) == 0);
  }
  CHECK(pthread_create(&thread, NULL, open_shared_file, &domain) == 0);
  CHECK(sem_wait(&ready) == 0);
  struct timespec deadline;
  CHECK(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
  deadline.tv_sec++;
  CHECK(pthread_timedjoin_np(thread, NULL, &deadline) == ETIMEDOUT);
  CHECK(!external_file_can_lock(session_path(domain), file.fd));
  pthread_cleanup_pop(1);
  CHECK(pthread_join(thread, NULL) == 0);
  CHECK(external_file_can_lock(session_path(domain), -1));
  printf("  %s: POSIX lock survived a competing mapping-only open\n",
         domain == SESSION_SM_UTIL ? "SM watcher" : "Configuration");
}

static void test_mapped_config_releases_header_lock(void) {
  /* Keep the mapping alive during a probe from another process. Closing
   * our fd alone would leave the OFD read lock pinned by the mapping. */
  force_posix = 0;
  resource_data_t *config = NULL;
  CHECK(mmap_file_to_config_path(&config) == 0 && config != NULL);
  CHECK(external_file_can_lock(session_path(SESSION_CONFIG), -1));
  CHECK(munmap(config, CONFIG_FILE_SIZE) == 0);
  puts("  configuration mapping released the header lock before unmap");
}

int main(void) {
  char base[] = "/tmp/vgpu-device-lock.XXXXXX";
  CHECK(mkdtemp(base) != NULL);
  char root[PATH_MAX];
  snprintf(root, sizeof(root), "%s/session", base);
  CHECK(session_mkdir_p(root) == 0 && setenv(SESSION_PATH_ENV, root, 1) == 0);
  session_paths_reset();
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/watcher", base);
  CHECK(session_mkdir_p(path) == 0);
  CHECK(sem_init(&ready, 0, 0) == 0 && sem_init(&release, 0, 0) == 0);
  run_mode(1);
  snprintf(path, sizeof(path), "%s/vgpu_0.lock", session_path(SESSION_LOCK_DIR));
  struct flock write_lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  int probe = open(path, O_RDWR | O_CLOEXEC);
  CHECK(probe >= 0);
  int ofd_supported = __real_fcntl(probe, F_OFD_SETLK, &write_lock) == 0;
  CHECK(ofd_supported || errno == EINVAL);
  CHECK(close(probe) == 0);
  if (ofd_supported) run_mode(0);
  else puts("  OFD checks skipped: kernel does not support OFD locks");

  resource_data_t config = {0};
  CHECK(write_file_to_config_path(&config) == 0);
  test_shared_file_guard(SESSION_CONFIG);
  test_shared_file_guard(SESSION_SM_UTIL);
  if (ofd_supported) test_mapped_config_releases_header_lock();

  for (int i = 0; i < 2; ++i) {
    snprintf(path, sizeof(path), "%s/vgpu_%d.lock", session_path(SESSION_LOCK_DIR), i);
    CHECK(unlink(path) == 0);
  }
  CHECK(unlink(session_path(SESSION_CONFIG)) == 0);
  CHECK(unlink(session_path(SESSION_SM_UTIL)) == 0);
  CHECK(rmdir(session_path(SESSION_LOCK_DIR)) == 0);
  CHECK(rmdir(session_path(SESSION_CONFIG_DIR)) == 0);
  snprintf(path, sizeof(path), "%s/watcher", base);
  CHECK(rmdir(path) == 0);
  CHECK(rmdir(root) == 0 && rmdir(base) == 0);
  sem_destroy(&ready);
  sem_destroy(&release);
  return 0;
}
