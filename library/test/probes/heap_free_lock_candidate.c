/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Test-only interposer for ordinary CUDA peer frees in a one-device fixture.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cuda.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

CUresult cuMemFree_v2(CUdeviceptr ptr) {
  void *(*lookup)(void *, const char *) = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
  if (lookup == NULL) return CUDA_ERROR_UNKNOWN;
  CUresult (*release)(CUdeviceptr) = lookup(RTLD_NEXT, "cuMemFree_v2");
  if (release == NULL) return CUDA_ERROR_NOT_FOUND;

  const char *path = getenv("VGPU_PROBE_HEAP_DEVICE_LOCK");
  if (!path) return CUDA_ERROR_INVALID_VALUE;
  int fd = open(path, O_RDWR | O_CLOEXEC);
  if (fd < 0) return CUDA_ERROR_UNKNOWN;
  struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  int rc;
  do {
    rc = fcntl(fd, F_OFD_SETLKW, &lock);
  } while (rc < 0 && errno == EINTR);
  CUresult result = rc == 0 ? release(ptr) : CUDA_ERROR_UNKNOWN;
  close(fd);
  return result;
}
