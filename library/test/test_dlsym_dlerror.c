/*
 * Copyright 2026 coldzerofear
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * dlsym hijack: what dlerror() says after a lookup must be the lookup's own
 * answer, not something the library left behind while loading itself.
 *
 * Triton (3.x, getLaunchKernelExHandle) resolves cuLaunchKernelEx like this:
 *     h = dlopen("libcuda.so.1"); dlerror(); f = dlsym(h, name);
 *     if (dlerror()) fail;
 * On the first hooked lookup the library loads the driver and opens itself by
 * its deployment path; where the library is not installed there (a host run,
 * any LD_PRELOAD of another path) that dlopen fails, and its error used to be
 * what the caller's dlerror() returned -- a successful lookup read as a
 * failure, and Triton then crashed setting the exception without the GIL.
 *
 * Also: a lookup that really fails keeps its own error message.
 *
 * Meaningful where the library is NOT at its deployment path; where it is,
 * the internal dlopen succeeds and the checks pass either way.
 *
 * Run:
 *   LD_PRELOAD=<build>/libvgpu-control.so ./test_dlsym_dlerror
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_utils.h" /* VGPU_TEST_RC_SKIP */

static int failures;

/* The caller pattern: clear, look up, check. */
static void lookup_clean(void *handle, const char *where, const char *symbol) {
  dlerror();
  void *f = dlsym(handle, symbol);
  const char *e = dlerror();
  if (f == NULL || e != NULL) {
    printf("FAIL %s %s: ptr=%p dlerror=%s\n", where, symbol, f, e ? e : "(none)");
    failures++;
  } else {
    printf("ok   %s %s\n", where, symbol);
  }
}

static void lookup_fails(void *handle, const char *where, const char *symbol) {
  dlerror();
  void *f = dlsym(handle, symbol);
  const char *e = dlerror();
  if (f != NULL || e == NULL || strstr(e, symbol) == NULL) {
    printf("FAIL %s %s (missing): ptr=%p dlerror=%s\n", where, symbol, f, e ? e : "(none)");
    failures++;
  } else {
    printf("ok   %s %s fails with its own message\n", where, symbol);
  }
}

int main(void) {
  const char *preload = getenv("LD_PRELOAD");
  if (preload == NULL || strstr(preload, "libvgpu-control") == NULL) {
    printf("SKIP (needs LD_PRELOAD=libvgpu-control.so)\n");
    return VGPU_TEST_RC_SKIP;
  }
  void *cuda = dlopen("libcuda.so.1", RTLD_LAZY);
  if (cuda == NULL) {
    printf("SKIP (no libcuda.so.1)\n");
    return VGPU_TEST_RC_SKIP;
  }
  /* the first hooked lookup is the one that loads everything */
  lookup_clean(cuda, "libcuda", "cuLaunchKernelEx");
  lookup_clean(cuda, "libcuda", "cuLaunchKernel");
  lookup_clean(cuda, "libcuda", "cuMemAlloc_v2");
  lookup_clean(RTLD_DEFAULT, "RTLD_DEFAULT", "cuInit");
  lookup_clean(RTLD_DEFAULT, "RTLD_DEFAULT", "nvmlInit_v2");
  lookup_clean(RTLD_DEFAULT, "RTLD_DEFAULT", "malloc");
  lookup_clean(RTLD_NEXT, "RTLD_NEXT", "malloc");
  lookup_fails(cuda, "libcuda", "cuVgpuNoSuchEntryPoint");
  lookup_fails(RTLD_DEFAULT, "RTLD_DEFAULT", "vgpu_no_such_symbol");
  lookup_fails(RTLD_NEXT, "RTLD_NEXT", "vgpu_no_such_symbol_next");
  /* and once more, after everything is loaded */
  lookup_clean(cuda, "libcuda", "cuLaunchKernelEx");
  printf("test_dlsym_dlerror: %d failures\n", failures);
  return failures ? 1 : 0;
}
