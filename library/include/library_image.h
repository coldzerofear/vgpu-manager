#ifndef VGPU_LIBRARY_IMAGE_H
#define VGPU_LIBRARY_IMAGE_H

#include <elf.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { LIBRARY_PTX_LIMIT = 16384 };

static inline const char *library_ptx_skip_trivia(const char *s, size_t limit) {
  while (limit) {
    if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == '\f' || *s == '\v') {
      ++s;
      --limit;
    } else if (*s == '/' && limit >= 2 && s[1] == '/') {
      while (limit && *s && *s != '\n' && *s != '\r') {
        ++s;
        --limit;
      }
    } else if (*s == '/' && limit >= 2 && s[1] == '*') {
      s += 2;
      limit -= 2;
      while (limit >= 2 && *s && !(*s == '*' && s[1] == '/')) {
        ++s;
        --limit;
      }
      if (limit < 2 || !*s) return 0;
      s += 2;
      limit -= 2;
    } else {
      return s;
    }
  }
  return 0;
}

/* Only inspect driver-accepted inputs. Never search binary data for PTX. */
static inline int library_ptx_prefix(const char *s, size_t limit) {
  if (!s) return 0;
  const char *p = library_ptx_skip_trivia(s, limit);
  return p && limit - (size_t)(p - s) >= 9 && !strncmp(p, ".version", 8) &&
         (p[8] == ' ' || p[8] == '\t');
}

/* Comments and quoted filenames are not storage qualifiers. Keep the
 * conservative managed exclusion anywhere else in the accepted text. */
static inline int library_ptx_plain_global(const char *s, size_t n) {
  const char *end = s + n;
  int global = 0;
  while (s < end) {
    s = library_ptx_skip_trivia(s, (size_t)(end - s));
    if (!s) return global;
    if (*s == '"') {
      ++s;
      while (s < end && *s != '"') {
        if (*s == '\\' && ++s == end) return 0;
        ++s;
      }
      if (s == end) return 0;
    } else if (*s == '.') {
      if (end - s >= 8 && !memcmp(s, ".managed", 8)) return 0;
      if (end - s >= 7 && !memcmp(s, ".global", 7)) global = 1;
    }
    ++s;
  }
  return global;
}

/* For driver-linked or sealed ELF64 images with an explicit length.
 * Never infer a size from a raw CUDA input pointer. Zero denotes an
 * unsupported layout, not a free allocation. */
static int library_image_range(size_t n, uint64_t pos, uint64_t len) {
  return pos <= n && len <= n - pos;
}

static size_t library_image_budget(const unsigned char *image, size_t n, size_t grain) {
  Elf64_Ehdr h;
  if (!image || n < sizeof(h) || grain != (2ULL << 20)) return 0;
  memcpy(&h, image, sizeof(h));
  if (memcmp(h.e_ident, ELFMAG, SELFMAG) || h.e_ident[EI_CLASS] != ELFCLASS64 ||
      h.e_ident[EI_DATA] != ELFDATA2LSB || h.e_machine != 190 /* EM_CUDA */ || h.e_type != ET_EXEC ||
      h.e_ehsize != sizeof(h) || h.e_shentsize != sizeof(Elf64_Shdr) ||
      !h.e_shstrndx || h.e_shstrndx >= h.e_shnum || h.e_shnum >= SHN_LORESERVE ||
      !library_image_range(n, h.e_shoff, h.e_shnum * sizeof(Elf64_Shdr))) return 0;

  const unsigned char *table = image + h.e_shoff;
  Elf64_Shdr names;
  memcpy(&names, table + h.e_shstrndx * sizeof(names), sizeof(names));
  if (names.sh_type != SHT_STRTAB || !library_image_range(n, names.sh_offset, names.sh_size)) return 0;
  const char *strings = (const char *)image + names.sh_offset;
  /* ELF string tables end in NUL. Check once so repeated offsets cannot
   * cause a full scan of the string table for every section. */
  if (!names.sh_size || strings[0] || strings[names.sh_size - 1]) return 0;
  size_t sizes[2] = {0};
  for (unsigned i = 1; i < h.e_shnum; ++i) {
    Elf64_Shdr s;
    memcpy(&s, table + i * sizeof(s), sizeof(s));
    if (s.sh_name >= names.sh_size ||
        (s.sh_type != SHT_NOBITS && !library_image_range(n, s.sh_offset, s.sh_size))) return 0;
    const char *name = strings + s.sh_name;
    if (strncmp(name, ".nv.global", sizeof(".nv.global") - 1)) continue;
    int init = !strcmp(name, ".nv.global.init");
    if ((!init && strcmp(name, ".nv.global")) || sizes[init] ||
        s.sh_type != (init ? SHT_PROGBITS : SHT_NOBITS) ||
        !s.sh_size || s.sh_size > (256ULL << 20)) return 0;
    sizes[init] = s.sh_size;
  }
  size_t total = sizes[0] + sizes[1];
  if (!total) return 0;
  if (total <= grain) return grain;
  return ((sizes[0] + grain - 1) / grain + (sizes[1] + grain - 1) / grain) * grain;
}
#endif
