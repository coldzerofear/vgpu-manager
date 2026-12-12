/*
 * Copyright (c) 2024, vgpu-manager Authors. All Rights Reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* CUDA checkpoint research probe. Build with nvcc or a host C compiler and libcuda. */
#include <cuda.h>
#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t stop;
static const size_t bytes = 64 * 1024 * 1024;
static const uint32_t pattern = 0x51474d31;

static void terminate(int sig) {
  (void)sig;
  stop = 1;
}

static void check(const char *name, CUresult result) {
  if (result != CUDA_SUCCESS) {
    const char *description = NULL;
    cuGetErrorName(result, &description);
    fprintf(stderr, "%s failed: %d (%s)\n", name, result,
            description ? description : "unknown");
    exit(1);
  }
}

#define CHECK(call) check(#call, (call))

static void verify(CUdeviceptr pointer) {
  uint32_t actual = 0;
  CHECK(cuMemcpyDtoH(&actual, pointer + bytes - sizeof(actual), sizeof(actual)));
  if (actual != pattern) {
    fprintf(stderr, "GPU data mismatch: %08x\n", actual);
    exit(2);
  }
  size_t available, total;
  CHECK(cuMemGetInfo(&available, &total));
  printf("verified pid=%ld free=%zu total=%zu\n", (long)getpid(), available, total);
}

static void checkpoint_self(void) {
  typedef CUresult (*checkpoint_fn)(int, void *);
  const char *const names[] = {"cuCheckpointProcessLock", "cuCheckpointProcessCheckpoint",
                               "cuCheckpointProcessRestore", "cuCheckpointProcessUnlock"};
  checkpoint_fn calls[sizeof(names) / sizeof(names[0])];
  for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
    calls[i] = (checkpoint_fn)dlsym(RTLD_DEFAULT, names[i]);
    if (calls[i] == NULL) {
      fprintf(stderr, "missing checkpoint function: %s\n", names[i]);
      exit(3);
    }
  }
  for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
    check(names[i], calls[i](getpid(), NULL));
    printf("completed %s\n", names[i]);
  }
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  signal(SIGTERM, terminate);
  signal(SIGINT, terminate);
  CUdevice device;
  CUcontext context;
  CUdeviceptr pointer;
  CHECK(cuInit(0));
  CHECK(cuDeviceGet(&device, 0));
  CHECK(cuDevicePrimaryCtxRetain(&context, device));
  CHECK(cuCtxSetCurrent(context));
  if (argc == 3 && strcmp(argv[1], "budget") == 0) {
    size_t available, total;
    CHECK(cuMemGetInfo(&available, &total));
    printf("budget pid=%ld free=%zu total=%zu\n", (long)getpid(), available, total);
    size_t requested = (size_t)strtoull(argv[2], NULL, 10);
    if (requested != 0) {
      CHECK(cuMemAlloc(&pointer, requested));
      CHECK(cuMemFree(pointer));
    }
    CHECK(cuDevicePrimaryCtxRelease(device));
    return 0;
  }
  CHECK(cuMemAlloc(&pointer, bytes));
  CHECK(cuMemsetD32(pointer, pattern, bytes / sizeof(pattern)));
  verify(pointer);
  if (argc > 1 && strcmp(argv[1], "self") == 0) {
    checkpoint_self();
    verify(pointer);
  } else {
    for (unsigned tick = 0; !stop; tick++) {
      printf("cpu tick=%u\n", tick);
      sleep(1);
      if (!stop) verify(pointer);
    }
  }
  CHECK(cuMemFree(pointer));
  CHECK(cuDevicePrimaryCtxRelease(device));
  return 0;
}
