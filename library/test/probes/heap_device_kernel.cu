/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>

extern "C" __global__ void heap_unused(unsigned *out, size_t bytes) {
  *out = bytes ? 73 : 0;
}

extern "C" __global__ void heap_used(unsigned *out, size_t bytes) {
  volatile unsigned *p = (unsigned *)malloc(bytes);
  if (!p) {
    *out = 0;
    return;
  }
  p[bytes / sizeof(unsigned) - 1] = 73;
  *out = p[bytes / sizeof(unsigned) - 1];
  free((void *)p);
}
