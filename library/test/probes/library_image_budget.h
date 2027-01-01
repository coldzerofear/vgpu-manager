#include "../../include/library_image.h"
#define image_budget library_image_budget
#include <sys/stat.h>

#ifndef PROBE_SNAPSHOT_HOOK
static size_t private_cost;

static void bind_copy(const unsigned char *image, size_t n) {
  CUmemAllocationProp prop = {0};
  prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;
  prop.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
  CHECK(cuCtxGetDevice(&prop.location.id));
  size_t grain = 0;
  CHECK(cuMemGetAllocationGranularity(&grain, &prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM));
  REQUIRE(!private_image);
  private_cost = image_budget(image, n, grain);
  REQUIRE(private_cost);
  private_image = image;
}

static unsigned char *load_copy(const char *path, size_t expected) {
  FILE *in = fopen(path, "rb");
  struct stat st;
  REQUIRE(in && !fstat(fileno(in), &st) && st.st_size > 0 && st.st_size <= (off_t)(256 * MIB));
  size_t n = st.st_size;
  unsigned char *image = malloc(n);
  REQUIRE(image && fread(image, 1, n, in) == n && !fclose(in));
  REQUIRE(!image_budget(image, sizeof(Elf64_Ehdr) - 1, 2 * MIB));
  REQUIRE(!image_budget(image, n, MIB));
  Elf64_Ehdr h;
  memcpy(&h, image, sizeof(h));
  REQUIRE(h.e_shoff < n && !image_budget(image, h.e_shoff, 2 * MIB));
  bind_copy(image, n);
  REQUIRE(private_cost == expected);
  return image;
}
#endif
