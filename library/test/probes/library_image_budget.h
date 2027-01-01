/* Only for the generated ELF64 CUBIN fixtures. Zero means unsupported,
 * never a zero-cost admission. This is not a general CUDA image validator. */
#include <elf.h>
#include <sys/stat.h>

static int image_range(size_t n, uint64_t pos, uint64_t len) {
  return pos <= n && len <= n - pos;
}

static size_t image_budget(const unsigned char *image, size_t n, size_t grain) {
  Elf64_Ehdr h;
  if (!image || n < sizeof(h) || grain != 2 * MIB) return 0;
  memcpy(&h, image, sizeof(h));
  if (memcmp(h.e_ident, ELFMAG, SELFMAG) || h.e_ident[EI_CLASS] != ELFCLASS64 ||
      h.e_ident[EI_DATA] != ELFDATA2LSB || h.e_machine != EM_CUDA || h.e_type != ET_EXEC ||
      h.e_ehsize != sizeof(h) || h.e_shentsize != sizeof(Elf64_Shdr) ||
      !h.e_shstrndx || h.e_shstrndx >= h.e_shnum || h.e_shnum >= SHN_LORESERVE ||
      !image_range(n, h.e_shoff, h.e_shnum * sizeof(Elf64_Shdr))) return 0;

  const unsigned char *table = image + h.e_shoff;
  Elf64_Shdr names;
  memcpy(&names, table + h.e_shstrndx * sizeof(names), sizeof(names));
  if (names.sh_type != SHT_STRTAB || !image_range(n, names.sh_offset, names.sh_size)) return 0;
  const char *strings = (const char *)image + names.sh_offset;
  size_t sizes[2] = {0};
  for (unsigned i = 1; i < h.e_shnum; ++i) {
    Elf64_Shdr s;
    memcpy(&s, table + i * sizeof(s), sizeof(s));
    if (s.sh_name >= names.sh_size ||
        (s.sh_type != SHT_NOBITS && !image_range(n, s.sh_offset, s.sh_size))) return 0;
    const char *name = strings + s.sh_name;
    if (!memchr(name, 0, names.sh_size - s.sh_name)) return 0;
    if (strncmp(name, ".nv.global", sizeof(".nv.global") - 1)) continue;
    int init = !strcmp(name, ".nv.global.init");
    if ((!init && strcmp(name, ".nv.global")) || sizes[init] ||
        s.sh_type != (init ? SHT_PROGBITS : SHT_NOBITS) ||
        !s.sh_size || s.sh_size > 256 * MIB) return 0;
    sizes[init] = s.sh_size;
  }
  size_t total = sizes[0] + sizes[1];
  if (!total) return 0;
  if (total <= grain) return grain;
  return ((sizes[0] + grain - 1) / grain + (sizes[1] + grain - 1) / grain) * grain;
}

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
