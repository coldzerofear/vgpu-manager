/* Included only in the temporary LAZY layout build, for local fixtures. */
#include <sys/mman.h>
#include <unistd.h>
#define MIB (1ULL << 20)
#define PROBE_SNAPSHOT_HOOK
#include "library_image_budget.h"

static int layout_snapshot(const char *path, CUdevice *device, size_t *cost) {
  CUmemAllocationProp prop = {0};
  prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;
  prop.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  size_t grain = 0;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetDevice, device) != CUDA_SUCCESS) return -1;
  prop.location.id = *device;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemGetAllocationGranularity, &grain, &prop,
                          CU_MEM_ALLOC_GRANULARITY_MINIMUM) != CUDA_SUCCESS || grain != 2 * MIB)
    return -1;

  int src = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (src < 0) return -1;
  int fd = -1;
  struct stat st;
  if (fstat(src, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      st.st_size > (off_t)(256 * MIB)) goto done;
  size_t n = st.st_size;
  fd = memfd_create("layout-cubin", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (fd < 0) goto done;
  unsigned char buffer[16384];
  for (size_t pos = 0; pos < n;) {
    size_t chunk = n - pos < sizeof(buffer) ? n - pos : sizeof(buffer);
    if (read(src, buffer, chunk) != (ssize_t)chunk ||
        write(fd, buffer, chunk) != (ssize_t)chunk) goto done;
    pos += chunk;
  }
  int seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
  if (fcntl(fd, F_ADD_SEALS, seals) || fcntl(fd, F_GET_SEALS) != seals) goto done;
  void *image = mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, 0);
  if (image == MAP_FAILED) goto done;
  *cost = image_budget(image, n, grain);
  munmap(image, n);
done:
  close(src);
  if (!*cost && fd >= 0) {
    close(fd);
    fd = -1;
  }
  return fd;
}
#undef MIB
