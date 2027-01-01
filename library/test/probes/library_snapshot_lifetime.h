/* Linux fixture only. The known byte image is an oracle for the budget
 * computed by the runner; no general CUBIN parser is used in this process. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

enum snapshot_case { CLEAN, REWRITE, SHORT_READ, SEAL_FAIL, MISSING_FILE, BAD_IMAGE };

static void require_no_alias(const struct stat *snapshot) {
  DIR *dir = opendir("/proc/self/fd");
  REQUIRE(dir);
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    if (entry->d_name[0] == '.') continue;
    struct stat info;
    if (fstatat(dirfd(dir), entry->d_name, &info, 0)) {
      REQUIRE(errno == ENOENT);
      continue;
    }
    REQUIRE(info.st_dev != snapshot->st_dev || info.st_ino != snapshot->st_ino);
  }
  REQUIRE(!closedir(dir));
}

static int check_snapshot(const unsigned char *reference, size_t length,
                          enum snapshot_case scenario, size_t budget,
                          CUlibrary *lib, int *slot) {
  int src = memfd_create("probe-source", MFD_CLOEXEC);
  REQUIRE(src >= 0);
  int fd = memfd_create("probe-snapshot", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  REQUIRE(fd >= 0);
  struct stat snapshot;
  REQUIRE(!fstat(fd, &snapshot));
  unsigned char *copy = malloc(length);
  REQUIRE(copy);
  int loaded = 0;
  size_t half = length / 2;
  REQUIRE(write(src, reference, length) == (ssize_t)length);
  REQUIRE(pread(src, copy, half, 0) == (ssize_t)half);
  if (scenario == REWRITE) {
    /* Change both sides of the copy boundary without changing file size. */
    unsigned char front = reference[0] ^ 1, back = reference[length - 1] ^ 1;
    REQUIRE(pwrite(src, &front, 1, 0) == 1);
    REQUIRE(pwrite(src, &back, 1, (off_t)length - 1) == 1);
  }
  if (scenario == SHORT_READ) REQUIRE(!ftruncate(src, (off_t)half));
  ssize_t n = pread(src, copy + half, length - half, (off_t)half);
  if (scenario == SHORT_READ) {
    REQUIRE(n == 0);
    goto done;
  }
  REQUIRE(n == (ssize_t)(length - half));
  if (scenario == BAD_IMAGE) {
    static const char invalid[] = ".version invalid\n";
    REQUIRE(write(fd, invalid, sizeof(invalid)) == (ssize_t)sizeof(invalid));
  } else {
    REQUIRE(write(fd, copy, length) == (ssize_t)length);
  }
  int seals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_WRITE | F_SEAL_SEAL;
  if (scenario == SEAL_FAIL) REQUIRE(!fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL));
  int rc = fcntl(fd, F_ADD_SEALS, seals);
  if (scenario == SEAL_FAIL) {
    REQUIRE(rc == -1 && errno == EPERM);
    goto done;
  }
  int applied = fcntl(fd, F_GET_SEALS);
  REQUIRE(!rc && applied >= 0 && (applied & seals) == seals);
  if (scenario != BAD_IMAGE) {
    REQUIRE(pread(fd, copy, length, 0) == (ssize_t)length);
    unsigned char *current = malloc(length);
    REQUIRE(current && pread(src, current, length, 0) == (ssize_t)length);
    int stable = !memcmp(copy, current, length);
    free(current);
    if (scenario == REWRITE) {
      REQUIRE(!stable && copy[0] == reference[0] && copy[length - 1] != reference[length - 1]);
      goto done;
    }
    REQUIRE(stable && !memcmp(copy, reference, length));
    REQUIRE(scenario == CLEAN || scenario == MISSING_FILE);
  }

  char path[64];
  int len = snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
  REQUIRE(len > 0 && (size_t)len < sizeof(path));
  if (scenario == MISSING_FILE) strcpy(path, "/proc/self/fd/999999999");
  /* Invalid PTX has no recognized CUBIN budget, even if lazy load succeeds. */
  paths[0] = scenario == BAD_IMAGE ? NULL : path;
  budgets[0] = budget;
  CUresult result = cuLibraryLoadFromFile(lib, path, NULL, NULL, 0, NULL, NULL, 0);
  paths[0] = NULL;
  if (scenario == BAD_IMAGE) {
    REQUIRE(result == CUDA_SUCCESS && *lib);
    CUdeviceptr ptr;
    size_t bytes;
    REQUIRE(cuLibraryGetGlobal(&ptr, &bytes, *lib, "seed") == CUDA_ERROR_INVALID_PTX);
    CHECK(cuLibraryUnload(*lib));
    *lib = NULL;
  } else if (scenario == MISSING_FILE) {
    REQUIRE(result == CUDA_ERROR_FILE_NOT_FOUND);
  } else {
    REQUIRE(result == CUDA_SUCCESS && *lib);
    loaded = 1;
  }
done:
  free(copy);
  *slot = fd;
  REQUIRE(!close(fd) && !close(src));
  REQUIRE(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
  REQUIRE(fcntl(src, F_GETFD) == -1 && errno == EBADF);
  require_no_alias(&snapshot);
  return loaded;
}

static void check_lifetime(char **args, CUcontext ctx, CUcontext peer) {
  REQUIRE(getenv("EXPECT_LIMIT"));
  size_t budget = strtoull(args[1], NULL, 10);
  REQUIRE(budget == 2 * MIB || budget == 6 * MIB);
  FILE *input = fopen(args[0], "rb");
  REQUIRE(input);
  struct stat st;
  REQUIRE(!fstat(fileno(input), &st) && st.st_size > 1 && st.st_size < (off_t)(8 * MIB));
  size_t length = (size_t)st.st_size;
  unsigned char *reference = malloc(length);
  REQUIRE(reference && fread(reference, 1, length, input) == length);
  REQUIRE(!fclose(input));
  size_t initial = available();
  uint64_t start = used();
  int slot;
  for (int i = 0; i < 4; ++i) {
    for (int scenario = REWRITE; scenario <= BAD_IMAGE; ++scenario) {
      CUlibrary failed = NULL;
      REQUIRE(!check_snapshot(reference, length, scenario, budget, &failed, &slot));
      REQUIRE(!bindings && used() == start && available() == initial);
    }
  }
  CUlibrary lib = NULL;
  REQUIRE(check_snapshot(reference, length, CLEAN, budget, &lib, &slot));
  free(reference);
  REQUIRE(bindings == 1 && used() == start);
  /* Do not overwrite a descriptor owned by the driver. */
  int other = open(args[2], O_RDONLY | O_CLOEXEC);
  REQUIRE(other >= 0);
  int alias = fcntl(other, F_DUPFD_CLOEXEC, slot);
  REQUIRE(alias == slot);
  REQUIRE(!close(other));
  for (int i = 0; i < 2; ++i) {
    CHECK(cuCtxSetCurrent(i ? peer : ctx));
    CUdeviceptr ptr;
    size_t bytes;
    CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "seed"));
    REQUIRE(ptr && bytes == (budget == 2 * MIB ? 65536 : 4194304));
    unsigned char value;
    CHECK(cuMemcpyDtoH(&value, ptr, 1));
    REQUIRE(value == 53 && used() == start + (i + 1) * budget);
  }
  CHECK(cuLibraryUnload(lib));
  CHECK(cuCtxSetCurrent(ctx));
  CHECK(cuCtxSynchronize());
  REQUIRE(!close(alias));
  REQUIRE(used() == start && available() == initial && bindings == 1);
  printf("lifetime budget=%zu failed=20 reused=1 contexts=2\n", budget);
}
