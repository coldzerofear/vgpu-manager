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
  int in_place;
} writer_job_t;

static void *replace_contents(void *arg) {
  writer_job_t *job = arg;
  REQUIRE(!sem_wait(&job->ready));
  const writer_image_t *next = job->replacement;
  if (!job->in_place) REQUIRE(!ftruncate(job->fd, 0));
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
  if (owned) {
    bind_copy(owned, next->length);
    REQUIRE(private_cost == strtoull(next->cost, NULL, 10));
  }
  int verdict = check_identity(args, ctx, peer, mode == UNBUDGETED, 0);
  private_image = NULL;
  free(owned);
  REQUIRE(verdict == (mode == UNBUDGETED && strtoull(next->cost, NULL, 10) == 6 * MIB ? 2 : 0));
  require_no_alias(&source);
  require_no_alias(&snapshot);
  printf("writer overlap=%d mode=%d cost=%s verdict=%d\n", overlap, mode, next->cost, verdict);
}

/* Keep the image live across both contexts and through unload, even when
 * the driver elects to borrow it instead of making a private copy. */
static void check_options(const char *path, writer_image_t image, CUcontext ctx, CUcontext peer) {
  size_t cost = strtoull(image.cost, NULL, 10);
  size_t seed = cost == 2 * MIB ? 65536 : 4 * MIB;
  enum { DEFAULTS, OPT_LEVEL, PRESERVED, BAD_OPTION, HOST_TABLE };
  for (int option = DEFAULTS; option <= HOST_TABLE; ++option) {
    for (int data = 0; data <= 1; ++data) {
      CUlibrary lib = NULL;
      CUjit_option jit = CU_JIT_OPTIMIZATION_LEVEL;
      void *level = (void *)(uintptr_t)3;
      CUlibraryHostUniversalFunctionAndDataTable table = {0};
      CUlibraryOption key = option == PRESERVED ? CU_LIBRARY_BINARY_IS_PRESERVED :
                            option == HOST_TABLE ? CU_LIBRARY_HOST_UNIVERSAL_FUNCTION_AND_DATA_TABLE :
                            CU_LIBRARY_NUM_OPTIONS;
      void *value = option == HOST_TABLE ? (void *)&table : NULL;
      unsigned j = option == OPT_LEVEL, l = option >= PRESERVED;
      CHECK(cuCtxSetCurrent(ctx));
      uint64_t base = used();
      CUresult rc = data ?
          cuLibraryLoadData(&lib, image.data, j ? &jit : NULL, j ? &level : NULL, j,
                            l ? &key : NULL, l ? &value : NULL, l) :
          cuLibraryLoadFromFile(&lib, path, j ? &jit : NULL, j ? &level : NULL, j,
                                l ? &key : NULL, l ? &value : NULL, l);
      printf("options limited=%d cost=%zu option=%d data=%d rc=%d\n",
             getenv("EXPECT_LIMIT") != NULL, cost, option, data, rc);
      fflush(stdout);
      int invalid = option == BAD_OPTION || (option == PRESERVED && !data);
      REQUIRE(rc == (invalid ? CUDA_ERROR_INVALID_VALUE : CUDA_SUCCESS));
      if (rc == CUDA_SUCCESS) {
        REQUIRE(lib && used() == base);
        for (int i = 0; i < 2; ++i) {
          CHECK(cuCtxSetCurrent(i ? peer : ctx));
          CUdeviceptr ptr = 0;
          size_t bytes = 0;
          unsigned char first = 0;
          CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "seed"));
          REQUIRE(ptr && bytes == seed && used() == base + (i + 1) * cost);
          CHECK(cuMemcpyDtoH(&first, ptr, 1));
          REQUIRE(first == 53);
        }
        CHECK(cuLibraryUnload(lib));
      }
      REQUIRE(used() == base);
    }
  }
  CHECK(cuCtxSetCurrent(ctx));
}

/* Force a torn read on each selected attempt without ever changing st_size. */
static void rewrite_case(writer_image_t files[2], int start, int continuous,
                         CUcontext ctx, CUcontext peer) {
  size_t n = files[0].length, split = 0;
  REQUIRE(n == files[1].length);
  while (split < n && files[0].data[split] == files[1].data[split]) ++split;
  REQUIRE(++split < n && memcmp(files[0].data + split, files[1].data + split, n - split));
  unsigned char *copy = malloc(n), *verify = malloc(n);
  int fd = memfd_create("rewrite", MFD_CLOEXEC);
  REQUIRE(copy && verify && fd >= 0 && write(fd, files[start].data, n) == (ssize_t)n);
  struct stat source;
  REQUIRE(!fstat(fd, &source));
  unsigned prior = bindings;
  uint64_t base = used();
  int current = start, accepted = -1;
  for (int attempt = 0; attempt < 2; ++attempt) {
    REQUIRE(pread(fd, copy, split, 0) == (ssize_t)split);
    if (!attempt || continuous) {
      current ^= 1;
      writer_job_t job = {.fd = fd, .replacement = &files[current], .in_place = 1};
      pthread_t worker;
      REQUIRE(!sem_init(&job.ready, 0, 0));
      REQUIRE(!pthread_create(&worker, NULL, replace_contents, &job));
      REQUIRE(!sem_post(&job.ready) && !pthread_join(worker, NULL));
      REQUIRE(!sem_destroy(&job.ready));
    }
    struct stat after;
    REQUIRE(!fstat(fd, &after) && after.st_size == source.st_size);
    REQUIRE(pread(fd, copy + split, n - split, split) == (ssize_t)(n - split));
    REQUIRE(pread(fd, verify, n, 0) == (ssize_t)n && !memcmp(verify, files[current].data, n));
    if (memcmp(copy, verify, n)) {
      REQUIRE(memcmp(copy, files[0].data, n) && memcmp(copy, files[1].data, n));
      continue;
    }
    accepted = !memcmp(copy, files[0].data, n) ? 0 : 1;
    REQUIRE(!memcmp(copy, files[accepted].data, n));
    break;
  }
  REQUIRE(!close(fd));
  require_no_alias(&source);
  REQUIRE(accepted == (continuous ? -1 : 1 - start));
  if (accepted >= 0) {
    char *args[] = {"private", files[accepted].cost, files[accepted].cost};
    bind_copy(copy, n);
    REQUIRE(private_cost == strtoull(files[accepted].cost, NULL, 10));
    REQUIRE(!check_identity(args, ctx, peer, 0, 1));
    private_image = NULL;
  }
  REQUIRE(bindings == prior + !continuous && used() == base);
  printf("rewrite start=%d continuous=%d accepted=%d\n", start, continuous, accepted);
  free(verify);
  free(copy);
}

static void check_images(char **args, CUcontext ctx, CUcontext peer, const char *mode) {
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
  if (strcmp(mode, "rewrite")) REQUIRE(files[0].length < files[1].length);
  if (!strcmp(mode, "rewrite")) {
    for (int i = 0; i < 2; ++i)
      for (int continuous = 0; continuous < 2; ++continuous)
        rewrite_case(files, i, continuous, ctx, peer);
  } else if (!strcmp(mode, "options")) {
    for (int i = 0; i < 2; ++i) check_options(args[2 * i], files[i], ctx, peer);
  } else {
    for (int overlap = 0; overlap < 2; ++overlap)
      for (int fallback = SEALED; fallback <= PRIVATE_COPY; ++fallback)
        for (int i = 0; i < 2; ++i)
          writer_case(&files[i], &files[1 - i], overlap, fallback, ctx, peer);
  }
  for (int i = 0; i < 2; ++i) free(files[i].data);
}
