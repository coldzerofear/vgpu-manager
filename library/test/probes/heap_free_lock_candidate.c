/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Test-only interposer for ordinary CUDA peer frees and context destroys.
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

static void *downstream(const char *name) {
  void *(*lookup)(void *, const char *) = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
  return lookup ? lookup(RTLD_NEXT, name) : NULL;
}

static int acquire_device_lock(void) {
  const char *path = getenv("VGPU_PROBE_HEAP_DEVICE_LOCK");
  if (!path) return -1;
  int fd = open(path, O_RDWR | O_CLOEXEC);
  if (fd < 0) return -1;
  struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  int rc;
  do {
    rc = fcntl(fd, F_OFD_SETLKW, &lock);
  } while (rc < 0 && errno == EINTR);
  if (rc == 0) return fd;
  close(fd);
  return -1;
}

CUresult cuMemFree_v2(CUdeviceptr ptr) {
  CUresult (*release)(CUdeviceptr) = downstream("cuMemFree_v2");
  if (!release) return CUDA_ERROR_NOT_FOUND;
  int fd = acquire_device_lock();
  if (fd < 0) return CUDA_ERROR_UNKNOWN;
  CUresult result = release(ptr);
  close(fd);
  return result;
}

CUresult cuCtxDestroy_v2(CUcontext ctx) {
  CUresult (*destroy)(CUcontext) = downstream("cuCtxDestroy_v2");
  if (!destroy) return CUDA_ERROR_NOT_FOUND;
  if (!ctx || !getenv("VGPU_PROBE_HEAP_SERIALIZE_DESTROY")) return destroy(ctx);
  int fd = acquire_device_lock();
  if (fd < 0) return CUDA_ERROR_UNKNOWN;
  CUresult result = destroy(ctx);
  close(fd);
  return result;
}
