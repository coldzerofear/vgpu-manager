/*
 * Copyright 2026 The vgpu-manager Authors.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Test-only, single-device, single-reservation interposer. Never installed.
 */
#define _GNU_SOURCE
#include <cuda.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#define FIXTURE_HEAP (512UL << 20)
#define FIXTURE_BACKING (514UL << 20)

#define NEXT(name) ((__typeof__(&name))next_symbol(#name))

static void fail(const char *message) {
  fprintf(stderr, "heap handoff candidate: %s\n", message);
  _Exit(3);
}

static void *next_symbol(const char *name) {
  /* The downstream library interposes dlsym for CUDA callers. Resolve the
   * glibc entry directly so the fixture does not re-enter its own wrappers. */
  void *(*lookup)(void *, const char *) = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
  if (!lookup) fail("cannot resolve glibc dlsym");
  void *symbol = lookup(RTLD_NEXT, name);
  if (!symbol) fail(name);
  return symbol;
}

static int lock_state(int report_wait) {
  const char *path = getenv("VGPU_TEST_HEAP_HANDOFF_FILE");
  if (!path) fail("missing fixture state file");
  int fd = open(path, O_RDWR | O_CLOEXEC);
  if (fd < 0) fail("cannot open fixture state");
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    if (errno != EWOULDBLOCK) fail("cannot try fixture lock");
    if (report_wait) {
      puts("handoff: allocation waiting");
      fflush(stdout);
    }
    while (flock(fd, LOCK_EX) != 0) {
      if (errno != EINTR) fail("cannot acquire fixture lock");
    }
  }
  return fd;
}

static size_t reservation(int fd) {
  size_t pending;
  if (pread(fd, &pending, sizeof(pending), 0) != sizeof(pending)) fail("cannot read fixture state");
  return pending;
}

static void publish(int fd, size_t pending) {
  if (pwrite(fd, &pending, sizeof(pending), 0) != sizeof(pending)) fail("cannot publish fixture state");
}

/* The controller uses one explicitly configured target per fresh state file. */
static CUcontext reservation_owner;
static size_t recovery_room;
static int needs_recovery;

static CUresult get_room(size_t *room, size_t *total) {
  return NEXT(cuMemGetInfo_v2)(room, total);
}

CUresult cuMemGetInfo_v2(size_t *room, size_t *total) {
  int fd = lock_state(0);
  CUresult rc = get_room(room, total);
  if (rc == CUDA_SUCCESS) {
    size_t pending = reservation(fd);
    *room = *room > pending ? *room - pending : 0;
  }
  close(fd);
  return rc;
}

CUresult cuMemAlloc_v2(CUdeviceptr *ptr, size_t bytes) {
  int fd = lock_state(1);
  size_t room, total;
  CUresult rc = get_room(&room, &total);
  if (rc == CUDA_SUCCESS) {
    size_t pending = reservation(fd);
    if (pending > room || bytes > room - pending) {
      rc = CUDA_ERROR_OUT_OF_MEMORY;
    } else {
      rc = NEXT(cuMemAlloc_v2)(ptr, bytes);
    }
  }
  close(fd);
  return rc;
}

CUresult cuCtxSetLimit(CUlimit limit, size_t value) {
  if (limit != CU_LIMIT_MALLOC_HEAP_SIZE || value != FIXTURE_HEAP)
    return NEXT(cuCtxSetLimit)(limit, value);
  int fd = lock_state(0);
  size_t room, total;
  CUresult rc = get_room(&room, &total);
  if (rc == CUDA_SUCCESS && reservation(fd) != 0) fail("unexpected existing reservation");
  if (rc == CUDA_SUCCESS && room < FIXTURE_BACKING) {
    rc = CUDA_ERROR_OUT_OF_MEMORY;
  } else if (rc == CUDA_SUCCESS) {
    rc = NEXT(cuCtxSetLimit)(limit, value);
    if (rc == CUDA_SUCCESS) {
      size_t effective;
      if (cuCtxGetLimit(&effective, limit) != CUDA_SUCCESS || effective != FIXTURE_HEAP)
        fail("unexpected effective heap size");
      if (cuCtxGetCurrent(&reservation_owner) != CUDA_SUCCESS || !reservation_owner)
        fail("missing reservation context");
      publish(fd, FIXTURE_BACKING);
    }
  }
  close(fd);
  return rc;
}

static int begin_use(size_t *room) {
  if (!reservation_owner) return -1;
  CUcontext current;
  if (cuCtxGetCurrent(&current) != CUDA_SUCCESS || current != reservation_owner) return -1;
  int fd = lock_state(0);
  size_t total;
  if (get_room(room, &total) != CUDA_SUCCESS) fail("cannot sample before first use");
  return fd;
}

static void finish_use(int fd, size_t before, CUresult result) {
  if (fd < 0) return;
  if (result == CUDA_SUCCESS && getenv("VGPU_TEST_HEAP_HANDOFF_SAMPLE_LOSS")) {
    recovery_room = before;
    needs_recovery = 1;
    puts("handoff: backing sample unavailable");
    fflush(stdout);
    close(fd);
    return;
  }
  size_t room, total;
  if (result == CUDA_SUCCESS && get_room(&room, &total) == CUDA_SUCCESS && room < before) {
    if (before - room != FIXTURE_BACKING || reservation(fd) != FIXTURE_BACKING)
      fail("unexpected isolated fixture growth");
    int pause = getenv("VGPU_TEST_HEAP_HANDOFF_PAUSE") != NULL;
    if (pause) {
      puts("handoff: driver returned");
      fflush(stdout);
      char command[16];
      if (!fgets(command, sizeof(command), stdin) || strcmp(command, "publish\n"))
        fail("missing publish command");
    }
    publish(fd, 0);
    reservation_owner = NULL;
    if (pause) {
      puts("handoff: published");
      fflush(stdout);
    }
  }
  close(fd);
}

CUresult cuCtxSynchronize(void) {
  CUresult rc = NEXT(cuCtxSynchronize)();
  if (rc != CUDA_SUCCESS || !needs_recovery) return rc;
  int fd = lock_state(0);
  size_t room, total;
  if (get_room(&room, &total) == CUDA_SUCCESS && recovery_room >= room &&
      recovery_room - room == FIXTURE_BACKING && reservation(fd) == FIXTURE_BACKING) {
    publish(fd, 0);
    needs_recovery = 0;
    reservation_owner = NULL;
  }
  close(fd);
  return rc;
}

CUresult cuCtxDestroy_v2(CUcontext ctx) {
  if (!reservation_owner || ctx != reservation_owner) return NEXT(cuCtxDestroy_v2)(ctx);
  int fd = lock_state(0);
  CUresult rc = NEXT(cuCtxDestroy_v2)(ctx);
  if (rc == CUDA_SUCCESS) {
    publish(fd, 0);
    reservation_owner = NULL;
    needs_recovery = 0;
  }
  close(fd);
  return rc;
}

CUresult cuLaunchKernel(CUfunction function, unsigned gx, unsigned gy, unsigned gz,
                        unsigned bx, unsigned by, unsigned bz, unsigned shared,
                        CUstream stream, void **params, void **extra) {
  size_t room = 0;
  /* The ordinary fixture uses the NULL stream; the capture fixture has its
   * own explicit stream and transitions at instantiation. */
  int fd = stream == NULL ? begin_use(&room) : -1;
  CUresult rc = NEXT(cuLaunchKernel)(function, gx, gy, gz, bx, by, bz,
                                    shared, stream, params, extra);
  finish_use(fd, room, rc);
  return rc;
}

CUresult cuGraphInstantiateWithFlags(CUgraphExec *exec, CUgraph graph, unsigned long long flags) {
  size_t room = 0;
  int fd = begin_use(&room);
  CUresult rc = NEXT(cuGraphInstantiateWithFlags)(exec, graph, flags);
  finish_use(fd, room, rc);
  return rc;
}
