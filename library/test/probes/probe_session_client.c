/*
Copyright 2026 coldzerofear

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    https://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

/*
 * Session-mode client probe, run by run_session_probes.sh.
 *
 * Under LD_PRELOAD it plays a lupine-server connection child: dlsym() the
 * checkpoint provider exported by libvgpu-control.so, call start() and
 * restore(session_id) before the first CUDA call, then exercise CUDA driver
 * allocations while another worker does the same in the same or another
 * session. Plain native runs (no preload) run the same CUDA sequence as the
 * control that the quota policy, not the card, is what refuses an allocation.
 *
 * Modes:
 *   provider-shared   A|B <session> <dir> <quotaMiB> <firstMiB> <extraMiB>
 *   local-shared      A|B <dir> <quotaMiB> <firstMiB> <extraMiB>
 *   native-shared     A|B <dir> <firstMiB> <extraMiB>
 *   provider-isolated A|B <session> <dir> <quotaMiB> <firstMiB> <secondMiB>
 *   native-isolated   A|B <dir> <firstMiB> <secondMiB>
 *   init
 *   query [expectedQuotaMiB]
 *
 * The two-worker modes synchronize through files in <dir>:
 *   <role>.ready  after provider restore / before cuInit
 *   go            runner starts CUDA only after checking pids.config
 *   <role>.held   after the first allocation
 *   A.extra       after A's over-quota attempt
 *   B.checked     after B sampled cuMemGetInfo while A's extra was refused
 *   A.retry       after A freed its first block and the retry succeeded
 *   B.done        after B freed its first block (still held during A's retry)
 */

#include <cuda.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../include/checkpoint_provider.h"
#include "../../include/session.h"

#define MIB ((size_t)1024 * 1024)

static int g_failures;

#define FAIL(fmt, ...)                                                         \
  do {                                                                         \
    g_failures++;                                                              \
    printf("FAIL(%s:%d): " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__);       \
  } while (0)

#define CHECK(cond, fmt, ...)                                                  \
  do {                                                                         \
    if (!(cond)) {                                                             \
      FAIL(fmt, ##__VA_ARGS__);                                                \
    }                                                                          \
  } while (0)

static const lupine_checkpoint_provider_v1 *g_provider;
static int g_provider_started;
static int g_provider_restored;
static char g_session_id[128];

static void post(const char *dir, const char *name) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  FILE *f = fopen(path, "we");
  if (f == NULL) {
    FAIL("cannot post %s: %s", path, strerror(errno));
    return;
  }
  fclose(f);
}

static int wait_for(const char *dir, const char *name) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  for (int i = 0; i < 2000; i++) {
    if (access(path, F_OK) == 0) {
      return 0;
    }
    usleep(10000);
  }
  FAIL("timed out waiting for %s", path);
  return -1;
}

static void write_pid_and_ready(const char *dir, const char *name) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/%s.pid", dir, name);
  FILE *f = fopen(path, "we");
  if (f == NULL) {
    FAIL("cannot write %s: %s", path, strerror(errno));
    return;
  }
  fprintf(f, "%ld\n", (long)getpid());
  fclose(f);
  char ready[64];
  snprintf(ready, sizeof(ready), "%s.ready", name);
  post(dir, ready);
}

static int setup_provider(const char *session_id, const char *dir, const char *name) {
  void *sym = dlsym(RTLD_DEFAULT, LUPINE_CHECKPOINT_PROVIDER_SYMBOL);
  if (sym == NULL) {
    FAIL("provider symbol %s not found (is the library preloaded?)",
         LUPINE_CHECKPOINT_PROVIDER_SYMBOL);
    return -1;
  }
  g_provider = ((lupine_checkpoint_provider_get_v1_fn)sym)();
  if (g_provider == NULL || g_provider->start == NULL || g_provider->restore == NULL ||
      g_provider->checkpoint == NULL || g_provider->stop == NULL) {
    FAIL("provider ABI unavailable");
    return -1;
  }
  if (g_provider->start() != 0) {
    FAIL("provider start() failed");
    return -1;
  }
  g_provider_started = 1;
  int rc = g_provider->restore(session_id);
  CHECK(rc == 0, "provider restore(%s) -> %d", session_id, rc);
  if (rc != 0) {
    return -1;
  }
  g_provider_restored = 1;
  snprintf(g_session_id, sizeof(g_session_id), "%s", session_id);

  const char *base = getenv(SESSION_BASE_ENV);
  char root[PATH_MAX];
  snprintf(root, sizeof(root), "%s/%s", base != NULL ? base : "", session_id);
  const char *path = getenv(SESSION_PATH_ENV);
  CHECK(path != NULL && strcmp(path, root) == 0,
        "VGPU_CONFIG_SESSION_PATH=%s want=%s",
        path != NULL ? path : "<null>", root);
  const char *remote = getenv(REMOTE_MODE_ENV);
  CHECK(remote != NULL && strcmp(remote, "1") == 0,
        "VGPU_REMOTE_MODE=%s want=1", remote != NULL ? remote : "<null>");
  const char *visible = getenv("CUDA_VISIBLE_DEVICES");
  CHECK(visible != NULL && visible[0] != '\0',
        "provider restore did not publish CUDA_VISIBLE_DEVICES");
  printf("%s: provider restore ok session=%s path=%s remote=%s visible=%s\n",
         name, session_id, path != NULL ? path : "<null>",
         remote != NULL ? remote : "<null>", visible != NULL ? visible : "<null>");
  write_pid_and_ready(dir, name);
  return 0;
}

static void finish_provider(void) {
  if (g_provider == NULL || !g_provider_started) {
    return;
  }
  if (g_provider_restored) {
    int rc = g_provider->checkpoint(g_session_id);
    CHECK(rc == 0, "provider checkpoint(%s) -> %d", g_session_id, rc);
  }
  g_provider->stop();
  g_provider_started = 0;
  g_provider_restored = 0;
}

static int init_cuda(CUdevice *dev, CUcontext *ctx, int provider_mode) {
  CUresult r = cuInit(0);
  CHECK(r == CUDA_SUCCESS, "cuInit -> %d", (int)r);
  if (r != CUDA_SUCCESS) {
    return -1;
  }
  int count = -1;
  r = cuDeviceGetCount(&count);
  CHECK(r == CUDA_SUCCESS, "cuDeviceGetCount -> %d", (int)r);
  CHECK(count == 1, "cuDeviceGetCount=%d, want 1", count);
  if (count != 1) {
    return -1;
  }
  r = cuDeviceGet(dev, 0);
  CHECK(r == CUDA_SUCCESS, "cuDeviceGet -> %d", (int)r);
  if (r != CUDA_SUCCESS) {
    return -1;
  }
  r = cuDevicePrimaryCtxRetain(ctx, *dev);
  CHECK(r == CUDA_SUCCESS, "cuDevicePrimaryCtxRetain -> %d", (int)r);
  if (r != CUDA_SUCCESS) {
    return -1;
  }
  r = cuCtxSetCurrent(*ctx);
  CHECK(r == CUDA_SUCCESS, "cuCtxSetCurrent -> %d", (int)r);
  if (r != CUDA_SUCCESS) {
    return -1;
  }
  if (provider_mode) {
    printf("cuda init ok devices=%d visible=%s\n", count,
           getenv("CUDA_VISIBLE_DEVICES") != NULL ? getenv("CUDA_VISIBLE_DEVICES") : "");
  } else {
    printf("cuda init ok devices=%d (native)\n", count);
  }
  return 0;
}

static void release_cuda(CUdevice dev, CUcontext ctx, int have_ctx) {
  if (!have_ctx) {
    return;
  }
  (void)cuCtxSetCurrent(NULL);
  CUresult r = cuDevicePrimaryCtxRelease(dev);
  CHECK(r == CUDA_SUCCESS, "cuDevicePrimaryCtxRelease -> %d", (int)r);
  (void)ctx;
}

static int alloc_ok(const char *tag, size_t bytes, CUdeviceptr *out) {
  CUdeviceptr p = 0;
  CUresult r = cuMemAlloc(&p, bytes);
  CHECK(r == CUDA_SUCCESS, "%s: cuMemAlloc(%zu MiB) -> %d", tag, bytes / MIB, (int)r);
  if (r != CUDA_SUCCESS) {
    return -1;
  }
  CHECK(p != 0, "%s: cuMemAlloc returned null pointer", tag);
  printf("%s: alloc %zu MiB ok ptr=%llu\n", tag, bytes / MIB,
         (unsigned long long)p);
  *out = p;
  return 0;
}

static int alloc_oom(const char *tag, size_t bytes) {
  const CUdeviceptr sentinel = (CUdeviceptr)0x12345000ULL;
  CUdeviceptr p = sentinel;
  CUresult r = cuMemAlloc(&p, bytes);
  CHECK(r == CUDA_ERROR_OUT_OF_MEMORY,
        "%s: cuMemAlloc(%zu MiB) -> %d, want CUDA_ERROR_OUT_OF_MEMORY(2)",
        tag, bytes / MIB, (int)r);
  CHECK(p == sentinel, "%s: refused cuMemAlloc changed output to %llu",
        tag, (unsigned long long)p);
  printf("%s: alloc %zu MiB -> %d (dptr %s)\n", tag, bytes / MIB, (int)r,
         p == sentinel ? "unchanged" : "changed");
  return r == CUDA_ERROR_OUT_OF_MEMORY && p == sentinel ? 0 : -1;
}

static void mem_info(const char *tag, size_t *free_out, size_t *total_out) {
  size_t freeb = 0, total = 0;
  CUresult r = cuMemGetInfo(&freeb, &total);
  CHECK(r == CUDA_SUCCESS, "%s: cuMemGetInfo -> %d", tag, (int)r);
  printf("%s: mem_info free_bytes=%zu total_bytes=%zu (%.2f / %.2f MiB)\n",
         tag, freeb, total, (double)freeb / (double)MIB, (double)total / (double)MIB);
  if (free_out != NULL) {
    *free_out = freeb;
  }
  if (total_out != NULL) {
    *total_out = total;
  }
}

static int shared_worker(const char *role, const char *session_id, const char *dir,
                         int quota_mib, size_t first_bytes,
                         size_t extra_bytes) {
  int limited = quota_mib > 0;
  CUdevice dev = 0;
  CUcontext ctx = NULL;
  CUdeviceptr first = 0, extra = 0;
  int first_held = 0, extra_held = 0, have_ctx = 0;
  int rc = 1;
  int is_a = role[0] == 'A';
  char held_name[32];

  if (session_id != NULL) {
    if (setup_provider(session_id, dir, role) != 0) {
      goto DONE;
    }
  } else {
    write_pid_and_ready(dir, role);
  }
  if (wait_for(dir, "go") != 0) {
    goto DONE;
  }
  if (init_cuda(&dev, &ctx, limited) != 0) {
    goto DONE;
  }
  have_ctx = 1;

  snprintf(held_name, sizeof(held_name), "%s.held", role);

  if (alloc_ok(role, first_bytes, &first) != 0) {
    goto DONE;
  }
  first_held = 1;
  post(dir, held_name);

  if (is_a) {
    if (wait_for(dir, "B.held") != 0) {
      goto DONE;
    }
    size_t before = 0, after = 0;
    if (limited) {
      mem_info("A before refusal", &before, NULL);
      CHECK(before < extra_bytes && before + first_bytes >= extra_bytes,
            "A: peer allocation must make the difference for admission");
      if (alloc_oom("A", extra_bytes) != 0) {
        goto DONE;
      }
      mem_info("A after refusal", &after, NULL);
      CHECK(after == before, "A: refusal changed headroom from %zu to %zu", before, after);
    } else {
      if (alloc_ok("A", extra_bytes, &extra) != 0) {
        goto DONE;
      }
      extra_held = 1;
    }
    post(dir, "A.extra");
    if (wait_for(dir, "B.checked") != 0) {
      goto DONE;
    }
    CHECK(cuMemFree(first) == CUDA_SUCCESS, "A: cuMemFree(first) failed");
    first_held = 0;
    if (limited) {
      mem_info("A after free", &after, NULL);
      CHECK(after >= before && after - before == first_bytes,
            "A: freeing first allocation changed headroom from %zu to %zu", before, after);
      if (alloc_ok("A", extra_bytes, &extra) != 0) {
        goto DONE;
      }
      extra_held = 1;
    }
    post(dir, "A.retry");
    if (wait_for(dir, "B.done") != 0) {
      goto DONE;
    }
  } else {
    if (wait_for(dir, "A.held") != 0) {
      goto DONE;
    }
    if (wait_for(dir, "A.extra") != 0) {
      goto DONE;
    }
    size_t freeb = 0, total = 0;
    mem_info("B", &freeb, &total);
    if (limited) {
      size_t quota = (size_t)quota_mib * MIB;
      CHECK(total == quota, "B: total_bytes=%zu want quota=%zu", total, quota);
      CHECK(freeb > 0 && freeb <= quota - 2 * first_bytes,
            "B: free_bytes=%zu does not reflect both allocations", freeb);
    }
    post(dir, "B.checked");
    if (wait_for(dir, "A.retry") != 0) {
      goto DONE;
    }
    CHECK(cuMemFree(first) == CUDA_SUCCESS, "B: cuMemFree(first) failed");
    first_held = 0;
    post(dir, "B.done");
  }

  rc = g_failures == 0 ? 0 : 1;

DONE:
  if (first_held) {
    (void)cuMemFree(first);
  }
  if (extra_held) {
    (void)cuMemFree(extra);
  }
  release_cuda(dev, ctx, have_ctx);
  finish_provider();
  return rc || g_failures;
}

static int isolated_worker(const char *role, const char *session_id, const char *dir,
                           int use_provider, int quota_mib, size_t first_bytes,
                           size_t second_bytes) {
  CUdevice dev = 0;
  CUcontext ctx = NULL;
  CUdeviceptr first = 0, second = 0;
  int first_held = 0, second_held = 0, have_ctx = 0;
  int rc = 1;
  char held_name[32];

  if (use_provider) {
    if (setup_provider(session_id, dir, role) != 0) {
      goto DONE;
    }
  } else {
    write_pid_and_ready(dir, role);
  }
  if (wait_for(dir, "go") != 0) {
    goto DONE;
  }
  if (init_cuda(&dev, &ctx, use_provider) != 0) {
    goto DONE;
  }
  have_ctx = 1;

  if (alloc_ok(role, first_bytes, &first) != 0) {
    goto DONE;
  }
  first_held = 1;
  snprintf(held_name, sizeof(held_name), "%s.held", role);
  post(dir, held_name);
  const char *peer = strcmp(role, "A") == 0 ? "B" : "A";
  char peer_marker[32];
  snprintf(peer_marker, sizeof(peer_marker), "%s.held", peer);
  if (wait_for(dir, peer_marker) != 0) {
    goto DONE;
  }

  size_t freeb = 0, total = 0;
  mem_info(role, &freeb, &total);
  if (use_provider) {
    size_t quota = (size_t)quota_mib * MIB;
    CHECK(total == quota, "%s: total_bytes=%zu want quota=%zu", role, total, quota);
    /* Each allocation fits alone; together they exceed either quota. */
    CHECK(freeb > 32 * MIB && freeb <= quota - first_bytes,
          "%s: free_bytes=%zu does not reflect exactly one session's allocation", role, freeb);
    if (alloc_oom(role, second_bytes) != 0) {
      goto DONE;
    }
    size_t after = 0;
    mem_info("after refusal", &after, NULL);
    CHECK(after == freeb, "%s: refusal changed headroom from %zu to %zu", role, freeb, after);
  } else {
    if (alloc_ok(role, second_bytes, &second) != 0) {
      goto DONE;
    }
    second_held = 1;
  }

  char checked[32];
  snprintf(checked, sizeof(checked), "%s.checked", role);
  post(dir, checked);
  snprintf(peer_marker, sizeof(peer_marker), "%s.checked", peer);
  if (wait_for(dir, peer_marker) != 0) {
    goto DONE;
  }
  CHECK(cuMemFree(first) == CUDA_SUCCESS, "%s: cuMemFree(first) failed", role);
  first_held = 0;
  if (use_provider) {
    size_t after = 0;
    mem_info("after free", &after, NULL);
    CHECK(after >= freeb && after - freeb == first_bytes,
          "%s: freeing first allocation changed headroom from %zu to %zu", role, freeb, after);
    if (alloc_ok(role, second_bytes, &second) != 0) {
      goto DONE;
    }
    second_held = 1;
  }
  rc = g_failures == 0 ? 0 : 1;

DONE:
  if (first_held) {
    (void)cuMemFree(first);
  }
  if (second_held) {
    (void)cuMemFree(second);
  }
  release_cuda(dev, ctx, have_ctx);
  finish_provider();
  return rc || g_failures;
}

static int remote_init(void) {
  CUresult r = cuInit(0);
  CHECK(r == CUDA_SUCCESS, "cuInit -> %d", (int)r);
  int count = -1;
  if (r == CUDA_SUCCESS) {
    r = cuDeviceGetCount(&count);
    CHECK(r == CUDA_SUCCESS, "cuDeviceGetCount -> %d", (int)r);
  }
  printf("init: cuInit -> %d devices=%d\n", (int)r, count);
  return g_failures == 0 ? 0 : 1;
}

static int remote_query(int quota_mib) {
  CUdevice dev = 0;
  CUcontext ctx = NULL;
  CUresult r = cuInit(0);
  CHECK(r == CUDA_SUCCESS, "cuInit -> %d", (int)r);
  if (r != CUDA_SUCCESS) {
    return 1;
  }
  r = cuDeviceGet(&dev, 0);
  CHECK(r == CUDA_SUCCESS, "cuDeviceGet -> %d", (int)r);
  if (r != CUDA_SUCCESS) {
    return 1;
  }
  r = cuDevicePrimaryCtxRetain(&ctx, dev);
  CHECK(r == CUDA_SUCCESS, "cuDevicePrimaryCtxRetain -> %d", (int)r);
  if (r != CUDA_SUCCESS) {
    return 1;
  }
  r = cuCtxSetCurrent(ctx);
  CHECK(r == CUDA_SUCCESS, "cuCtxSetCurrent -> %d", (int)r);
  if (r == CUDA_SUCCESS) {
    size_t freeb = 0, total = 0;
    mem_info("query", &freeb, &total);
    if (quota_mib > 0) {
      size_t quota = (size_t)quota_mib * MIB;
      CHECK(total == quota, "query: total_bytes=%zu want quota=%zu", total, quota);
    }
    printf("RESULT free=%zu total=%zu\n", freeb, total);
  }
  release_cuda(dev, ctx, 1);
  return g_failures == 0 ? 0 : 1;
}

static unsigned long parse_mib(const char *s) {
  char *end = NULL;
  unsigned long v = strtoul(s, &end, 10);
  if (end == s || *end != '\0' || v == 0 || v > 1024 * 1024) {
    FAIL("bad MiB value: %s", s);
    return 0;
  }
  return v;
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc < 2) {
    printf("usage: %s <mode> ...\n", argv[0]);
    return 2;
  }
  const char *mode = argv[1];
  if ((strcmp(mode, "provider-shared") == 0 && argc == 8) ||
      (strcmp(mode, "local-shared") == 0 && argc == 7)) {
    int last = argc - 1;
    unsigned long quota = parse_mib(argv[last - 2]);
    unsigned long first = parse_mib(argv[last - 1]);
    unsigned long extra = parse_mib(argv[last]);
    if (g_failures || first * 2 >= quota) return 2;
    return shared_worker(argv[2], argc == 8 ? argv[3] : NULL, argv[last - 3], (int)quota,
                         (size_t)first * MIB, (size_t)extra * MIB);
  }
  if (strcmp(mode, "native-shared") == 0 && argc == 6) {
    unsigned long first = parse_mib(argv[4]);
    unsigned long extra = parse_mib(argv[5]);
    if (g_failures) return 2;
    return shared_worker(argv[2], NULL, argv[3], 0,
                         (size_t)first * MIB, (size_t)extra * MIB);
  }
  if (strcmp(mode, "provider-isolated") == 0 && argc == 8) {
    unsigned long quota = parse_mib(argv[5]);
    unsigned long first = parse_mib(argv[6]);
    unsigned long second = parse_mib(argv[7]);
    return isolated_worker(argv[2], argv[3], argv[4], 1, (int)quota,
                           (size_t)first * MIB, (size_t)second * MIB);
  }
  if (strcmp(mode, "native-isolated") == 0 && argc == 6) {
    unsigned long first = parse_mib(argv[4]);
    unsigned long second = parse_mib(argv[5]);
    return isolated_worker(argv[2], "", argv[3], 0, 0,
                           (size_t)first * MIB, (size_t)second * MIB);
  }
  if (strcmp(mode, "init") == 0 && argc == 2) {
    return remote_init();
  }
  if (strcmp(mode, "query") == 0 && (argc == 2 || argc == 3)) {
    int quota = argc == 3 ? (int)parse_mib(argv[2]) : 0;
    return remote_query(quota);
  }
  printf("usage: %s <mode> ...\n", argv[0]);
  return 2;
}
