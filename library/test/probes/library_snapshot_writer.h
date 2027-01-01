/* Controlled updates to a private source only. Both accepted images and their
 * budgets are known to this fixture. A production parser cannot assume this. */
#include <pthread.h>
#include <semaphore.h>

typedef struct {
  unsigned char *data;
  size_t length;
  char *cost;
} writer_image_t;

typedef struct {
  int fd;
  const writer_image_t *replacement;
  sem_t ready;
} writer_job_t;

static void *replace_contents(void *arg) {
  writer_job_t *job = arg;
  REQUIRE(!sem_wait(&job->ready));
  const writer_image_t *next = job->replacement;
  REQUIRE(!ftruncate(job->fd, 0));
  REQUIRE(pwrite(job->fd, next->data, next->length, 0) == (ssize_t)next->length);
  return NULL;
}

enum writer_mode { SEALED, UNBUDGETED, PRIVATE_COPY };

static void writer_case(const writer_image_t *original, const writer_image_t *next,
                        int overlap, enum writer_mode mode, CUcontext ctx, CUcontext peer) {
  int fail_seal = mode != SEALED;
  unsigned char *owned = NULL;
  int src = memfd_create("writer-source", MFD_CLOEXEC);
  REQUIRE(src >= 0);
  REQUIRE(write(src, original->data, original->length) == (ssize_t)original->length);
  struct stat source;
  REQUIRE(!fstat(src, &source));
  writer_job_t job = {.fd = src, .replacement = next};
  REQUIRE(!sem_init(&job.ready, 0, 0));
  pthread_t worker;
  REQUIRE(!pthread_create(&worker, NULL, replace_contents, &job));
  int selected = -1;
  struct stat snapshot;
  for (int attempt = 0; attempt < 2; ++attempt) {
    struct stat before, after;
    REQUIRE(!fstat(src, &before) && before.st_size > 0);
    size_t length = (size_t)before.st_size;
    unsigned char *buf = malloc(length), *verify = malloc(length);
    REQUIRE(buf && verify);
    size_t half = length / 2;
    REQUIRE(pread(src, buf, half, 0) == (ssize_t)half);
    if (!attempt) {
      REQUIRE(!sem_post(&job.ready));
      if (!overlap) REQUIRE(!pthread_join(worker, NULL));
    }
    ssize_t read_back = pread(src, buf + half, length - half, (off_t)half);
    if (!attempt && overlap) REQUIRE(!pthread_join(worker, NULL));
    REQUIRE(read_back >= 0 && !fstat(src, &after));
    int stable = before.st_size == after.st_size && read_back == (ssize_t)(length - half) &&
                 pread(src, verify, length, 0) == (ssize_t)length && !memcmp(buf, verify, length);
    REQUIRE(stable == attempt);
    if (stable) {
      int fd = memfd_create("writer-snapshot", MFD_CLOEXEC | MFD_ALLOW_SEALING);
      REQUIRE(fd >= 0 && !fstat(fd, &snapshot));
      REQUIRE(write(fd, buf, length) == (ssize_t)length);
      int flags = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
      if (fail_seal) REQUIRE(!fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL));
      int rc = fcntl(fd, F_ADD_SEALS, flags);
      if (fail_seal) {
        REQUIRE(rc == -1 && errno == EPERM && !close(fd));
        require_no_alias(&snapshot);
        selected = src;
      } else {
        REQUIRE(!rc && fcntl(fd, F_GET_SEALS) == flags);
        REQUIRE(!close(src));
        selected = fd;
      }
      REQUIRE(length == next->length && pread(selected, verify, length, 0) == (ssize_t)length);
      REQUIRE(!memcmp(verify, next->data, length));
      if (mode == PRIVATE_COPY) {
        owned = buf;
        buf = NULL;
      }
    }
    free(verify);
    free(buf);
  }
  REQUIRE(!sem_destroy(&job.ready) && selected >= 0);
  char path[64];
  int n = snprintf(path, sizeof(path), "/proc/self/fd/%d", selected);
  REQUIRE(n > 0 && (size_t)n < sizeof(path));
  char *args[] = {path, next->cost, next->cost};
  /* check_identity closes the selected descriptor immediately after load. */
  private_image = owned;
  int verdict = check_identity(args, ctx, peer, mode == UNBUDGETED);
  private_image = NULL;
  free(owned);
  REQUIRE(verdict == (mode == UNBUDGETED && strtoull(next->cost, NULL, 10) == 6 * MIB ? 2 : 0));
  require_no_alias(&source);
  require_no_alias(&snapshot);
  printf("writer overlap=%d mode=%d cost=%s verdict=%d\n", overlap, mode, next->cost, verdict);
}

static void check_writer(char **args, CUcontext ctx, CUcontext peer) {
  writer_image_t files[2];
  for (int i = 0; i < 2; ++i) {
    FILE *in = fopen(args[i * 2], "rb");
    struct stat st;
    REQUIRE(in && !fstat(fileno(in), &st) && st.st_size > 1 && st.st_size < (off_t)(8 * MIB));
    size_t length = (size_t)st.st_size;
    unsigned char *data = malloc(length);
    REQUIRE(data && fread(data, 1, length, in) == length && !fclose(in));
    files[i] = (writer_image_t){data, length, args[i * 2 + 1]};
  }
  REQUIRE(files[0].length < files[1].length);
  for (int overlap = 0; overlap < 2; ++overlap)
    for (int fallback = SEALED; fallback <= PRIVATE_COPY; ++fallback)
      for (int i = 0; i < 2; ++i)
        writer_case(&files[i], &files[1 - i], overlap, fallback, ctx, peer);
  for (int i = 0; i < 2; ++i) free(files[i].data);
}
