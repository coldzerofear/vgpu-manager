#ifndef VGPU_LIBRARY_SNAPSHOT_H
#define VGPU_LIBRARY_SNAPSHOT_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "library_image.h"

typedef struct {
  int src, fd;
  char path[64];
  char *ptx;
  size_t cost;
} library_snapshot_t;

static void library_snapshot_close(int *slot) {
  int fd = *slot;
  *slot = -1;
  if (fd >= 0) close(fd);
}

static void library_snapshot_cleanup(void *arg) {
  library_snapshot_t *s = arg;
  library_snapshot_close(&s->src);
  library_snapshot_close(&s->fd);
  free(s->ptx);
  s->ptx = NULL;
}

/* Parse exactly the bytes passed to the native file entry. Metadata checks
 * reject observed source changes, but cannot serialize external writers. */
static void library_snapshot_open(library_snapshot_t *s, const char *path, size_t grain) {
#if defined(SYS_memfd_create) && defined(F_ADD_SEALS) && defined(F_GET_SEALS)
  struct stat before, after;
  if (stat(path, &before) || !S_ISREG(before.st_mode) ||
      before.st_size <= 0 || before.st_size > (256LL << 20)) return;
  s->src = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
  if (s->src < 0 || fstat(s->src, &after) || after.st_dev != before.st_dev ||
      after.st_ino != before.st_ino || !S_ISREG(after.st_mode)) return;
  size_t n = before.st_size;
  int cubin = 0;
  unsigned char buffer[8192];
  for (size_t pos = 0; pos < n;) {
    unsigned int chunk = n - pos < sizeof(buffer) ? n - pos : sizeof(buffer);
    unsigned int got = 0;
    while (got < chunk) {
      ssize_t nr = read(s->src, buffer + got, chunk - got);
      if (nr < 0 && errno == EINTR) continue;
      if (nr <= 0 || (size_t)nr > chunk - got) return;
      got += nr;
    }
    if (!pos) {
      if (got >= SELFMAG && !memcmp(buffer, ELFMAG, SELFMAG)) {
        Elf64_Ehdr h;
        if (got < sizeof(h)) return;
        memcpy(&h, buffer, sizeof(h));
        if (h.e_machine != 190 || h.e_type != ET_EXEC || (h.e_flags & 255) != 61) return;
        cubin = 1;
      } else if (n >= LIBRARY_PTX_LIMIT) return;
      /* MFD_CLOEXEC | MFD_ALLOW_SEALING, including pre-glibc 2.27. */
      s->fd = syscall(SYS_memfd_create, "vgpu-cubin", 3U);
      if (s->fd < 0) return;
    }
    for (size_t off = 0; off < got;) {
      ssize_t wrote = write(s->fd, buffer + off, got - off);
      if (wrote < 0 && errno == EINTR) continue;
      if (wrote <= 0 || (size_t)wrote > got - off) return;
      off += wrote;
    }
    pos += got;
  }
  if (fstat(s->src, &after) || after.st_size != before.st_size ||
      after.st_mtim.tv_sec != before.st_mtim.tv_sec || after.st_mtim.tv_nsec != before.st_mtim.tv_nsec ||
      after.st_ctim.tv_sec != before.st_ctim.tv_sec || after.st_ctim.tv_nsec != before.st_ctim.tv_nsec) return;
  int seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
  if (fcntl(s->fd, F_ADD_SEALS, seals) || fcntl(s->fd, F_GET_SEALS) != seals) return;
  snprintf(s->path, sizeof(s->path), "/proc/self/fd/%d", s->fd);
  if (stat(s->path, &before) || fstat(s->fd, &after) ||
      before.st_dev != after.st_dev || before.st_ino != after.st_ino) return;
  void *image = mmap(NULL, n, PROT_READ, MAP_PRIVATE, s->fd, 0);
  if (image == MAP_FAILED) return;
  if (cubin) {
    s->cost = library_image_budget(image, n, grain);
  } else if (library_ptx_prefix(image, n) && !memchr(image, 0, n - 1)) {
    /* A PTX file need not have a terminator. Keep the sealed file intact
     * and terminate only the private input for the prediction linker. */
    char *text = malloc(n + 1);
    if (text) {
      memcpy(text, image, n);
      text[n] = 0;
      if (strstr(text, ".global") && !strstr(text, ".managed")) s->ptx = text;
      else free(text);
    }
  }
  munmap(image, n);
#else
  (void)s;
  (void)path;
  (void)grain;
#endif
}
#endif
