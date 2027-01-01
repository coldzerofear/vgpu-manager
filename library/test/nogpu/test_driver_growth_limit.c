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

/* Driver calls that take device memory on their own -- creating a context,
 * loading a module, raising a context limit -- against the memory limit. The
 * hooks run for real over a fake driver and a fake NVML that share one usage
 * figure: what takes the container past its limit is undone and reported as
 * out of memory, anything else is left alone. No GPU. */
#include <errno.h>
#include <elf.h>
#include "include/library_image.h"
#include <stddef.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>

#include "include/cuda-helper.h"
#include "include/hook.h"
#include "include/nvml-helper.h"
#include "orphan_test.h"

extern entry_t cuda_library_entry[];
extern entry_t nvml_library_entry[];
extern resource_data_t *g_vgpu_config;
/* The fixture installs its own configuration and CUDA/NVML tables. */
void __wrap_load_necessary_data(void) {}

/* Restrict only this thread's slot-table growth while exercising pressure. */
static __thread size_t fail_cells;
void *__real_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size) {
  if (fail_cells && count == fail_cells) return NULL;
  return __real_calloc(count, size);
}
void test_build_driver_routes(void);
nvmlReturn_t nvmlDeviceGetCount(unsigned int *count);
nvmlReturn_t nvmlDeviceGetCount_v2(unsigned int *count);
nvmlReturn_t nvmlDeviceGetHandleByIndex(unsigned int index, nvmlDevice_t *device);
nvmlReturn_t nvmlDeviceGetIndex(nvmlDevice_t device, unsigned int *index);
nvmlReturn_t nvmlDeviceGetMemoryInfo(nvmlDevice_t device, nvmlMemory_t *memory);
nvmlReturn_t nvmlDeviceGetMemoryInfo_v2(nvmlDevice_t device, nvmlMemory_v2_t *memory);
nvmlReturn_t nvmlDeviceSetComputeMode(nvmlDevice_t device, nvmlComputeMode_t mode);
void formatUuid(CUuuid uuid, char *uuid_str, int len);
void init_devices_mapping(void);

/* The hooks. */
CUresult cuCtxCreate_v2(CUcontext *pctx, unsigned int flags, CUdevice dev);
CUresult cuCtxCreate_v3(CUcontext *pctx, CUexecAffinityParam *params, int n, unsigned int flags, CUdevice dev);
CUresult cuCtxCreate_v4(CUcontext *pctx, CUctxCreateParams *params, unsigned int flags, CUdevice dev);
CUresult cuCtxGetDevice_v2(CUdevice *device, CUcontext ctx);
CUresult cuCtxSynchronize_v2(CUcontext ctx);
CUresult cuCtxSynchronize(void);
CUresult cuIpcOpenEventHandle(CUevent *phEvent, CUipcEventHandle handle);
CUresult cuEventCreate(CUevent *phEvent, unsigned int Flags);
CUresult cuEventRecord(CUevent hEvent, CUstream hStream);
CUresult cuEventRecord_ptsz(CUevent hEvent, CUstream hStream);
CUresult cuEventQuery(CUevent hEvent);
CUresult cuEventSynchronize(CUevent hEvent);
CUresult cuEventDestroy_v2(CUevent hEvent);
CUresult cuEventDestroy(CUevent hEvent);
CUresult cuEventRecordWithFlags(CUevent hEvent, CUstream hStream, unsigned int flags);
CUresult cuEventRecordWithFlags_ptsz(CUevent hEvent, CUstream hStream, unsigned int flags);
CUresult cuStreamQuery(CUstream stream);
CUresult cuStreamQuery_ptsz(CUstream stream);
CUresult cuStreamSynchronize(CUstream stream);
CUresult cuStreamSynchronize_ptsz(CUstream stream);
CUresult cuMemFreeAsync(CUdeviceptr ptr, CUstream stream);
CUresult cuMemFreeAsync_ptsz(CUdeviceptr ptr, CUstream stream);
CUresult cuMemCreate(CUmemGenericAllocationHandle *handle, size_t size,
                     const CUmemAllocationProp *prop, unsigned long long flags);
CUresult cuMemRelease(CUmemGenericAllocationHandle handle);
CUresult cuMemPoolCreate(CUmemoryPool *pool, const CUmemPoolProps *props);
CUresult cuMemPoolDestroy(CUmemoryPool pool);
CUresult cuMemPoolTrimTo(CUmemoryPool pool, size_t keep);
CUresult cuMemGetDefaultMemPool(CUmemoryPool *pool, CUmemLocation *location, CUmemAllocationType type);
CUresult cuMemGetMemPool(CUmemoryPool *pool, CUmemLocation *location, CUmemAllocationType type);
CUresult cuMemAllocFromPoolAsync(CUdeviceptr *ptr, size_t bytes, CUmemoryPool pool, CUstream stream);
CUresult cuMemAllocFromPoolAsync_ptsz(CUdeviceptr *ptr, size_t bytes, CUmemoryPool pool, CUstream stream);
CUresult cuGraphAddMemAllocNode(CUgraphNode *node, CUgraph graph, const CUgraphNode *deps,
                                size_t dep_count, CUDA_MEM_ALLOC_NODE_PARAMS *params);
CUresult cuGraphUpload(CUgraphExec exec, CUstream stream);
CUresult cuGreenCtxCreate(CUgreenCtx *pctx, CUdevResourceDesc desc, CUdevice dev, unsigned int flags);
CUresult cuGreenCtxDestroy(CUgreenCtx ctx);
CUresult cuDevicePrimaryCtxRetain(CUcontext *pctx, CUdevice dev);
CUresult cuDevicePrimaryCtxRelease_v2(CUdevice dev);
CUresult cuDevicePrimaryCtxReset_v2(CUdevice dev);
CUresult cuModuleLoad(CUmodule *module, const char *fname);
CUresult cuModuleLoadData(CUmodule *module, const void *image);
CUresult cuModuleLoadDataEx(CUmodule *module, const void *image, unsigned int n, CUjit_option *options, void **values);
CUresult cuModuleLoadFatBinary(CUmodule *module, const void *fatCubin);
CUresult cuCtxSetLimit(CUlimit limit, size_t value);
CUresult cuLaunchKernel(CUfunction f, unsigned int gx, unsigned int gy, unsigned int gz,
                        unsigned int bx, unsigned int by, unsigned int bz, unsigned int shared,
                        CUstream stream, void **params, void **extra);
CUresult cuLaunchKernel_ptsz(CUfunction f, unsigned int gx, unsigned int gy, unsigned int gz,
                             unsigned int bx, unsigned int by, unsigned int bz, unsigned int shared,
                             CUstream stream, void **params, void **extra);
CUresult cuMemAllocPitch_v2(CUdeviceptr *ptr, size_t *pitch, size_t width, size_t height, unsigned int element);
CUresult cuMemAlloc_v2(CUdeviceptr *ptr, size_t bytes);
CUresult cuMemAlloc(CUdeviceptr_v1 *ptr, unsigned int bytes);
CUresult cuMemAllocPitch(CUdeviceptr_v1 *ptr, unsigned int *pitch, unsigned int width,
                        unsigned int height, unsigned int element);
CUresult cuMemFree(CUdeviceptr_v1 ptr);
CUresult cuMemFree_v2(CUdeviceptr ptr);
CUresult cuDeviceTotalMem(unsigned int *bytes, CUdevice dev);
CUresult cuArrayCreate(CUarray *array, const CUDA_ARRAY_DESCRIPTOR_v1 *desc);
CUresult cuArray3DCreate(CUarray *array, const CUDA_ARRAY3D_DESCRIPTOR_v1 *desc);
CUresult cuMemHostAlloc(void **ptr, size_t bytes, unsigned int flags);
CUresult cuMemHostRegister_v2(void *ptr, size_t bytes, unsigned int flags);
CUresult cuArrayCreate_v2(CUarray *array, const CUDA_ARRAY_DESCRIPTOR *desc);
CUresult cuArray3DCreate_v2(CUarray *array, const CUDA_ARRAY3D_DESCRIPTOR *desc);
CUresult cuLibraryLoadFromFile(CUlibrary *, const char *, CUjit_option *, void **, unsigned int,
                               CUlibraryOption *, void **, unsigned int);
CUresult cuLibraryLoadData(CUlibrary *library, const void *code,
                           CUjit_option *jit, void **jit_values, unsigned int jit_count,
                           CUlibraryOption *opts, void **values, unsigned int count);
CUresult cuLibraryGetKernel(CUkernel *kernel, CUlibrary library, const char *name);
CUresult cuKernelGetFunction(CUfunction *fn, CUkernel kernel);
CUresult cuLibraryGetGlobal(CUdeviceptr *dptr, size_t *bytes, CUlibrary library, const char *name);
CUresult cuKernelGetParamInfo(CUkernel kernel, size_t paramIndex, size_t *offset, size_t *size);
CUresult cuLibraryGetModule(CUmodule *mod, CUlibrary library);
CUresult cuLibraryUnload(CUlibrary library);
CUresult cuCtxDestroy_v2(CUcontext ctx);
CUresult cuCtxDestroy(CUcontext ctx);
CUresult cuDevicePrimaryCtxReset(CUdevice dev);
CUresult cuMemGetInfo(unsigned int *free, unsigned int *total);
CUresult cuMemGetInfo_v2(size_t *free, size_t *total);
CUresult cuMemcpyHtoD(CUdeviceptr_v1 dst, const void *src, unsigned int bytes);
CUresult cuMemcpyHtoD_v2(CUdeviceptr dst, const void *src, size_t bytes);
CUresult cuMipmappedArrayCreate(CUmipmappedArray *array, const CUDA_ARRAY3D_DESCRIPTOR *desc,
                               unsigned int levels);
CUresult cuGraphInstantiateWithFlags(CUgraphExec *exec, CUgraph graph, unsigned long long flags);
CUresult cuGraphExecDestroy(CUgraphExec exec);
void child_after_fork(void);

#define LIMIT (512 * MIB)
#define CTX ((CUcontext)0x100)
#define CTX_B ((CUcontext)0x101)
#define CTX_C ((CUcontext)0x102)
#define CTX_D ((CUcontext)0x103)
#define CTX_E ((CUcontext)0x104)
#define GREEN_CTX ((CUgreenCtx)0x105)
#define GREEN_DESC ((CUdevResourceDesc)0x106)
#define MOD ((CUmodule)0x200)
#define LIBRARY ((CUlibrary)0x700)
#define KERNEL ((CUkernel)0x710)
#define KERNEL_B ((CUkernel)0x711)
#define FUNCTION ((CUfunction)0x900)
#define GRAPH ((CUgraph)0x810)
#define GRAPH_EXEC ((CUgraphExec)0x820)
#define GRAPH_NODE ((CUgraphNode)0x830)
#define LOCK_FILE_FORMAT "%s/vgpu_%d.lock" /* src/lock.c */

static unsigned long long g_used;   /* what NVML reports */
static unsigned long long g_takes;  /* what the next driver call takes */
static CUresult g_driver_ret;       /* what the next driver call returns */
static int g_nvml_calls, g_undone, g_primary_refs, g_sets;
static int g_lock_free_in_call;     /* the device lock, seen from inside the driver call */
static pthread_mutex_t g_limit_test_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_limit_test_cond = PTHREAD_COND_INITIALIZER;
static int g_limit_test_hold, g_limit_test_entered, g_limit_test_release;
static int g_hold_graph, g_graph_entered, g_graph_release, g_probe_done;
static size_t g_stack = 1024;       /* 1 KiB of device memory per byte of stack */
static size_t g_heap;
static int g_heap_sets;
static unsigned long long g_pool;   /* idle graph pool, part of g_used */
static CUresult g_pitch_free_ret;
static int g_pitch_alloc_calls, g_pitch_free_calls;
static char g_host_buffer;
static CUresult g_host_undo_ret;
static CUresult g_array_undo_ret;
static CUresult g_library_undo_ret;
static CUresult g_ctx_destroy_ret;
static CUresult g_green_destroy_ret;
static CUresult g_module_unload_ret;
static CUresult g_primary_release_ret;
static CUresult g_primary_reset_ret;
static int g_primary_retain_calls, g_primary_release_calls, g_primary_reset_calls;
static int g_primary_created;
static int g_nvml_hold_primary, g_nvml_primary_entered, g_nvml_primary_release;
static __thread int tls_primary_state_hold;
static int g_primary_state_entered, g_primary_state_release;
static CUresult g_limit_restore_ret;
static int g_undo_attempts;
static int g_visible_devices = 1;
static unsigned long long g_lazy_takes;     /* memory a library takes in each fresh context */
static unsigned int g_lazy_loaded_mask;     /* fake contexts holding the library */
static int g_lazy_contexts;
static int g_lazy_take_on_failure;          /* driver materializes before returning an error */
static int g_kernel_get_calls;
static int g_library_get_global_calls, g_kernel_get_param_calls;
static int g_library_get_module_calls, g_kernel_get_library_calls;
static int g_nvml_delay;                    /* hide new usage from NVML */
static unsigned long long g_nvml_pending;
static unsigned long long g_driver_take_pending; /* part of the current call hidden from NVML */
static int g_lock_probe_may_fail;            /* the lock path is deliberately unusable */
static unsigned int g_nvml_compute_seq, g_nvml_graphics_seq, g_nvml_handle_seq;
static unsigned int g_nvml_compute_fail_mask, g_nvml_graphics_fail_mask, g_nvml_handle_fail_mask;
static int g_nvml_failures;                  /* injected NVML failures that fired */
static unsigned long long g_graphics_part;   /* part of g_used reported in the graphics list */
static unsigned int g_graph_instantiated, g_graph_destroyed;
static __thread CUcontext g_current_ctx = CTX;

static int nvml_mask_hit(unsigned int mask, unsigned int seq) {
  return seq != 0 && (mask & (1u << ((seq - 1) & 31u))) != 0;
}

static int fake_ctx_bit(CUcontext ctx) {
  switch ((uintptr_t)ctx) {
    case (uintptr_t)CTX: return 1 << 0;
    case (uintptr_t)CTX_B: return 1 << 1;
    case (uintptr_t)CTX_C: return 1 << 2;
    case (uintptr_t)CTX_D: return 1 << 3;
    case (uintptr_t)CTX_E: return 1 << 4;
    default: return 0;
  }
}

static CUresult drv_ctx_get_current(CUcontext *ctx) {
  *ctx = g_current_ctx;
  return CUDA_SUCCESS;
}

static int report_self;
static nvmlReturn_t fake_compute(nvmlDevice_t d, unsigned int *n, nvmlProcessInfo_t *p) {
  (void)d;
  g_nvml_calls++;
  g_nvml_compute_seq++;
  if (g_nvml_hold_primary && g_primary_refs > 0) {
    pthread_mutex_lock(&g_limit_test_mutex);
    g_nvml_primary_entered = 1;
    pthread_cond_broadcast(&g_limit_test_cond);
    while (!g_nvml_primary_release) {
      pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
    }
    pthread_mutex_unlock(&g_limit_test_mutex);
  }
  if (nvml_mask_hit(g_nvml_compute_fail_mask, g_nvml_compute_seq)) {
    g_nvml_failures++;
    *n = 7;   /* NVML may rewrite the count on failure; the hook must reset it */
    return NVML_ERROR_UNKNOWN;
  }
  unsigned long long visible = g_used > g_nvml_pending ? g_used - g_nvml_pending : 0;
  unsigned long long graphics = g_graphics_part < visible ? g_graphics_part : visible;
  memset(p, 0, sizeof(*p));
  p[0].pid = report_self ? (unsigned)getpid() : 101;
  p[0].usedGpuMemory = visible - graphics;
  *n = 1;
  return NVML_SUCCESS;
}
static nvmlReturn_t fake_graphics(nvmlDevice_t d, unsigned int *n, nvmlProcessInfo_t *p) {
  (void)d;
  g_nvml_graphics_seq++;
  if (nvml_mask_hit(g_nvml_graphics_fail_mask, g_nvml_graphics_seq)) {
    g_nvml_failures++;
    *n = 9;
    return NVML_ERROR_UNKNOWN;
  }
  unsigned long long visible = g_used > g_nvml_pending ? g_used - g_nvml_pending : 0;
  unsigned long long graphics = g_graphics_part < visible ? g_graphics_part : visible;
  memset(p, 0, sizeof(*p));
  if (graphics == 0) {
    *n = 0;
    return NVML_SUCCESS;
  }
  p[0].pid = 202;
  p[0].usedGpuMemory = graphics;
  *n = 1;
  return NVML_SUCCESS;
}
static CUuuid g_uuid = {{0x11, 0x22, 0x33, 0x44}};
static nvmlReturn_t fake_init(unsigned int flags) { (void)flags; return NVML_SUCCESS; }
static nvmlReturn_t fake_count(unsigned int *n) { *n = 1; return NVML_SUCCESS; }
static nvmlReturn_t fake_legacy_count(unsigned int *n) {
  if (n == NULL) return NVML_ERROR_INVALID_ARGUMENT;
  *n = 3;
  return NVML_SUCCESS;
}
static nvmlReturn_t fake_handle(unsigned int i, nvmlDevice_t *d) {
  g_nvml_handle_seq++;
  if (nvml_mask_hit(g_nvml_handle_fail_mask, g_nvml_handle_seq)) {
    g_nvml_failures++;
    *d = NULL;
    return NVML_ERROR_UNKNOWN;
  }
  *d = (nvmlDevice_t)(uintptr_t)(i + 1);
  return i == 0 ? NVML_SUCCESS : NVML_ERROR_INVALID_ARGUMENT;
}
static nvmlReturn_t fake_index(nvmlDevice_t d, unsigned int *i) { (void)d; *i = 0; return NVML_SUCCESS; }
static nvmlReturn_t fake_uuid(nvmlDevice_t d, char *u, unsigned int n) {
  char buf[64];
  (void)d;
  formatUuid(g_uuid, buf, sizeof(buf));
  snprintf(u, n, "%s", buf);
  return NVML_SUCCESS;
}

/* Whether another open file description could take the device lock now. */
static int device_lock_free(void) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), LOCK_FILE_FORMAT, session_path(SESSION_LOCK_DIR), 0);
  int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0 && g_lock_probe_may_fail) return -1;
  REQUIRE(fd >= 0, "open %s: %s", path, strerror(errno));
  struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  int r = fcntl(fd, 37 /* F_OFD_SETLK */, &fl);
  int error = errno;
  close(fd);
  REQUIRE(r == 0 || error == EAGAIN || error == EACCES || error == EINVAL, "probe: %s", strerror(error));
  return r == 0 || error == EINVAL;
}

static CUresult driver_takes(void) {
  g_lock_free_in_call = device_lock_free();
  g_driver_take_pending = 0;
  if (g_driver_ret == CUDA_SUCCESS) {
    g_used += g_takes;
    if (g_nvml_delay) {
      g_nvml_pending += g_takes;
      g_driver_take_pending = g_takes;
    }
  }
  return g_driver_ret;
}
static CUresult undo(void) {
  g_undone++;
  g_used -= g_takes;
  if (g_nvml_pending >= g_driver_take_pending) g_nvml_pending -= g_driver_take_pending;
  else g_nvml_pending = 0;
  g_driver_take_pending = 0;
  return CUDA_SUCCESS;
}
static void lazy_take(void) {
  g_used += g_lazy_takes;
  if (g_nvml_delay) g_nvml_pending += g_lazy_takes;
}
static void lazy_release(void) {
  g_used -= g_lazy_takes;
  if (g_nvml_pending >= g_lazy_takes) g_nvml_pending -= g_lazy_takes;
}

static CUresult drv_uuid(CUuuid *uuid, CUdevice dev) {
  if (dev != 0) return CUDA_ERROR_INVALID_DEVICE;
  *uuid = g_uuid;
  return CUDA_SUCCESS;
}
static CUresult drv_ctx_device(CUdevice *dev) { *dev = 0; return CUDA_SUCCESS; }
static CUresult drv_ctx_push(CUcontext ctx) { g_current_ctx = ctx; return CUDA_SUCCESS; }
static CUresult drv_ctx_pop(CUcontext *ctx) {
  if (ctx != NULL) *ctx = g_current_ctx;
  return CUDA_SUCCESS;
}
static CUresult drv_graph_get_nodes(CUgraph graph, CUgraphNode *nodes, size_t *count) {
  if (graph != GRAPH || count == NULL) return CUDA_ERROR_INVALID_HANDLE;
  if (nodes == NULL) {
    *count = 1;
    return CUDA_SUCCESS;
  }
  if (*count < 1) return CUDA_ERROR_INVALID_VALUE;
  nodes[0] = GRAPH_NODE;
  *count = 1;
  return CUDA_SUCCESS;
}
static CUresult drv_graph_node_type(CUgraphNode node, CUgraphNodeType *type) {
  if (node != GRAPH_NODE || type == NULL) return CUDA_ERROR_INVALID_HANDLE;
  *type = CU_GRAPH_NODE_TYPE_KERNEL;
  return CUDA_SUCCESS;
}
static CUresult drv_graph_kernel_params(CUgraphNode node, CUDA_KERNEL_NODE_PARAMS *params) {
  if (node != GRAPH_NODE || params == NULL) return CUDA_ERROR_INVALID_HANDLE;
  memset(params, 0, sizeof(*params));
  params->ctx = CTX;
  params->gridDimX = params->gridDimY = params->gridDimZ = 1;
  params->blockDimX = params->blockDimY = params->blockDimZ = 1;
  return CUDA_SUCCESS;
}
/* Instantiating a kernel graph raises the context stack from 1 KiB to 64 KiB. */
static CUresult drv_graph_instantiate(CUgraphExec *exec, CUgraph graph, unsigned long long flags) {
  (void)flags;
  if (exec == NULL || graph != GRAPH) return CUDA_ERROR_INVALID_HANDLE;
  pthread_mutex_lock(&g_limit_test_mutex);
  if (g_hold_graph) {
    g_graph_entered = 1;
    pthread_cond_broadcast(&g_limit_test_cond);
    while (!g_graph_release) pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
  }
  pthread_mutex_unlock(&g_limit_test_mutex);
  g_graph_instantiated++;
  if (g_stack < 64 * 1024) {
    g_used += (unsigned long long)(64 * 1024 - g_stack) * 1024;
    g_stack = 64 * 1024;
  }
  *exec = GRAPH_EXEC;
  return CUDA_SUCCESS;
}
static CUresult drv_graph_exec_destroy(CUgraphExec exec) {
  if (exec != GRAPH_EXEC) return CUDA_ERROR_INVALID_HANDLE;
  g_graph_destroyed++;
  return CUDA_SUCCESS;
}

static CUresult drv_device_count(int *count) {
  *count = g_visible_devices;
  return CUDA_SUCCESS;
}

static CUresult drv_device_get(CUdevice *device, int ordinal) {
  if (ordinal != 0) return CUDA_ERROR_INVALID_DEVICE;
  *device = 0;
  return CUDA_SUCCESS;
}

static CUresult drv_library_load(CUlibrary *out, const void *code,
                                 CUjit_option *jit, void **jit_values, unsigned int jit_count,
                                 CUlibraryOption *opts, void **values, unsigned int count) {
  (void)jit;
  (void)jit_values;
  (void)jit_count;
  (void)opts;
  (void)values;
  (void)count;
  if (out == NULL || code == NULL) return CUDA_ERROR_INVALID_VALUE;
  CUresult ret = driver_takes();
  if (ret == CUDA_SUCCESS) *out = LIBRARY;
  return ret;
}

static CUresult drv_library_unload(CUlibrary library) {
  CHECK(library == LIBRARY && device_lock_free(), "wrong library or lock during rollback");
  if (g_library_undo_ret != CUDA_SUCCESS) return g_library_undo_ret;
  if (g_takes > 0) return undo();
  g_undone++;
  while (g_lazy_contexts > 0) {
    lazy_release();
    g_lazy_contexts--;
  }
  g_lazy_loaded_mask = 0;
  g_lazy_contexts = 0;
  return CUDA_SUCCESS;
}

static CUresult drv_library_get_kernel(CUkernel *out, CUlibrary library, const char *name) {
  if (out == NULL || library != LIBRARY || name == NULL) return CUDA_ERROR_INVALID_VALUE;
  *out = KERNEL;
  return CUDA_SUCCESS;
}

/* A library materializes in a context on the first materializing call there,
 * taking g_lazy_takes bytes. Later calls in that context take nothing. */
static CUresult lazy_materialize(void) {
  int bit = fake_ctx_bit(g_current_ctx);
  if (bit == 0) return CUDA_ERROR_INVALID_CONTEXT;
  if (!(g_lazy_loaded_mask & (unsigned int)bit)) {
    g_lazy_loaded_mask |= (unsigned int)bit;
    g_lazy_contexts++;
    lazy_take();
  }
  return CUDA_SUCCESS;
}
static CUresult drv_kernel_get_function(CUfunction *out, CUkernel kernel) {
  g_kernel_get_calls++;
  if (g_current_ctx == NULL) return CUDA_ERROR_INVALID_CONTEXT;
  if (out == NULL || kernel == NULL || kernel != KERNEL) return CUDA_ERROR_INVALID_VALUE;
  g_lock_free_in_call = device_lock_free();
  if (g_driver_ret != CUDA_SUCCESS) {
    if (g_lazy_take_on_failure) (void)lazy_materialize();
    return g_driver_ret;
  }
  *out = FUNCTION;
  return lazy_materialize();
}
static CUresult drv_library_get_library(CUlibrary *out, CUkernel kernel) {
  g_kernel_get_library_calls++;
  if (out == NULL) return CUDA_ERROR_INVALID_VALUE;
  if (kernel != KERNEL && kernel != KERNEL_B) return CUDA_ERROR_INVALID_HANDLE;
  *out = LIBRARY;
  return CUDA_SUCCESS;
}
static CUresult drv_library_get_global(CUdeviceptr *dptr, size_t *bytes,
                                       CUlibrary library, const char *name) {
  g_library_get_global_calls++;
  if (g_current_ctx == NULL) return CUDA_ERROR_INVALID_CONTEXT;
  if (library != LIBRARY || name == NULL || (dptr == NULL && bytes == NULL)) {
    return CUDA_ERROR_INVALID_VALUE;
  }
  g_lock_free_in_call = device_lock_free();
  if (g_driver_ret != CUDA_SUCCESS) {
    if (g_lazy_take_on_failure) (void)lazy_materialize();
    return g_driver_ret;
  }
  if (dptr != NULL) *dptr = 0x1234;
  if (bytes != NULL) *bytes = g_lazy_takes;
  return lazy_materialize();
}
static CUresult drv_kernel_get_param_info(CUkernel kernel, size_t index,
                                          size_t *offset, size_t *size) {
  g_kernel_get_param_calls++;
  if (g_current_ctx == NULL) return CUDA_ERROR_INVALID_CONTEXT;
  if ((kernel != KERNEL && kernel != KERNEL_B) || index != 0 || offset == NULL) {
    return CUDA_ERROR_INVALID_VALUE;
  }
  g_lock_free_in_call = device_lock_free();
  if (g_driver_ret != CUDA_SUCCESS) {
    if (g_lazy_take_on_failure) (void)lazy_materialize();
    return g_driver_ret;
  }
  *offset = 8;
  if (size != NULL) *size = 8;
  return lazy_materialize();
}
static CUresult drv_library_get_module(CUmodule *out, CUlibrary library) {
  g_library_get_module_calls++;
  if (g_current_ctx == NULL) return CUDA_ERROR_INVALID_CONTEXT;
  if (out == NULL || library != LIBRARY) return CUDA_ERROR_INVALID_VALUE;
  g_lock_free_in_call = device_lock_free();
  if (g_driver_ret != CUDA_SUCCESS) {
    if (g_lazy_take_on_failure) (void)lazy_materialize();
    return g_driver_ret;
  }
  *out = MOD;
  return lazy_materialize();
}

static CUresult drv_alloc_pitch(CUdeviceptr *ptr, size_t *pitch, size_t width,
                                size_t height, unsigned int element) {
  g_pitch_alloc_calls++;
  if (ptr == NULL || pitch == NULL || width != 1 || height != 32768 || element != 4) {
    return CUDA_ERROR_INVALID_VALUE;
  }
  CUresult ret = driver_takes();
  if (ret == CUDA_SUCCESS) {
    *ptr = 0x8000;
    *pitch = 512;
  }
  return ret;
}

static CUresult drv_free_pitch(CUdeviceptr ptr) {
  CHECK(ptr == 0x8000 && device_lock_free(), "rollback pointer or lock state is wrong");
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  CHECK(cancel_state == PTHREAD_CANCEL_DISABLE, "cancellation was enabled during rollback");
  pthread_setcancelstate(cancel_state, NULL);
  g_pitch_free_calls++;
  return g_pitch_free_ret == CUDA_SUCCESS ? undo() : g_pitch_free_ret;
}

static CUresult drv_host_register(void *ptr, size_t bytes, unsigned int flags) {
  (void)bytes;
  (void)flags;
  CHECK(ptr == &g_host_buffer, "unexpected host buffer");
  return driver_takes();
}

static CUresult drv_host_alloc(void **ptr, size_t bytes, unsigned int flags) {
  CUresult ret = drv_host_register(&g_host_buffer, bytes, flags);
  if (ret == CUDA_SUCCESS) *ptr = &g_host_buffer;
  return ret;
}

static CUresult drv_host_undo(void *ptr) {
  CHECK(ptr == &g_host_buffer && device_lock_free(), "wrong host rollback pointer or lock state");
  return g_host_undo_ret == CUDA_SUCCESS ? undo() : g_host_undo_ret;
}

static CUresult drv_array_create(CUarray *out, const CUDA_ARRAY_DESCRIPTOR *desc) {
  if (out == NULL || desc == NULL) return CUDA_ERROR_INVALID_VALUE;
  CUresult ret = driver_takes();
  if (ret == CUDA_SUCCESS) *out = (CUarray)0x500;
  return ret;
}

static CUresult drv_array3d_create(CUarray *out, const CUDA_ARRAY3D_DESCRIPTOR *desc) {
  if (out == NULL || desc == NULL) return CUDA_ERROR_INVALID_VALUE;
  CUresult ret = driver_takes();
  if (ret == CUDA_SUCCESS) *out = (CUarray)0x500;
  return ret;
}

static CUresult drv_array_destroy(CUarray array) {
  CHECK(array == (CUarray)0x500 && device_lock_free(), "wrong array or lock during rollback");
  return g_array_undo_ret == CUDA_SUCCESS ? undo() : g_array_undo_ret;
}

static CUresult drv_mipmap_create(CUmipmappedArray *out, const CUDA_ARRAY3D_DESCRIPTOR *desc,
                                  unsigned int levels) {
  if (out == NULL || desc == NULL || levels == 0) return CUDA_ERROR_INVALID_VALUE;
  CUresult ret = driver_takes();
  if (ret == CUDA_SUCCESS) *out = (CUmipmappedArray)0x600;
  return ret;
}

static CUresult drv_mipmap_destroy(CUmipmappedArray array) {
  CHECK(array == (CUmipmappedArray)0x600 && device_lock_free(), "wrong mipmap or lock during rollback");
  return g_array_undo_ret == CUDA_SUCCESS ? undo() : g_array_undo_ret;
}

static CUresult drv_ctx_create(CUcontext *pctx, unsigned int flags, CUdevice dev) {
  (void)flags; (void)dev;
  *pctx = CTX;
  g_current_ctx = CTX;
  return driver_takes();
}
static CUresult drv_ctx_create3(CUcontext *pctx, CUexecAffinityParam *p, int n, unsigned int flags, CUdevice dev) {
  (void)p; (void)n;
  return drv_ctx_create(pctx, flags, dev);
}
static CUresult drv_ctx_create4(CUcontext *pctx, CUctxCreateParams *p, unsigned int flags, CUdevice dev) {
  (void)p;
  return drv_ctx_create(pctx, flags, dev);
}
static CUresult drv_ctx_destroy(CUcontext ctx) {
  int bit = fake_ctx_bit(ctx);
  CHECK(bit != 0, "another context destroyed: %p", (void *)ctx);
  g_undo_attempts++;
  if (g_ctx_destroy_ret != CUDA_SUCCESS) return g_ctx_destroy_ret;
  if (g_lazy_loaded_mask & (unsigned int)bit) {
    g_lazy_loaded_mask &= ~(unsigned int)bit;
    g_lazy_contexts--;
    lazy_release();
  }
  if (g_current_ctx == ctx) g_current_ctx = NULL;
  return undo();
}
static CUresult drv_green_create(CUgreenCtx *ctx, CUdevResourceDesc desc, CUdevice dev,
                                 unsigned int flags) {
  CHECK(desc == GREEN_DESC && dev == 0 && flags == 1, "wrong green context arguments");
  CUresult ret = driver_takes();
  if (ret == CUDA_SUCCESS) *ctx = GREEN_CTX;
  return ret;
}
static CUresult drv_green_destroy(CUgreenCtx ctx) {
  CHECK(ctx == GREEN_CTX && device_lock_free(), "wrong green handle or lock during destroy");
  g_undo_attempts++;
  if (g_green_destroy_ret != CUDA_SUCCESS) return g_green_destroy_ret;
  return undo();
}
static CUresult drv_primary_state(CUdevice dev, unsigned int *flags, int *active) {
  (void)dev;
  *flags = 0;
  *active = g_primary_refs > 0;
  if (tls_primary_state_hold) {
    pthread_mutex_lock(&g_limit_test_mutex);
    g_primary_state_entered = 1;
    pthread_cond_broadcast(&g_limit_test_cond);
    while (!g_primary_state_release) {
      pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
    }
    pthread_mutex_unlock(&g_limit_test_mutex);
  }
  return CUDA_SUCCESS;
}
static CUresult drv_primary_retain(CUcontext *pctx, CUdevice dev) {
  (void)dev;
  g_primary_retain_calls++;
  *pctx = CTX;
  if (g_primary_refs > 0) { g_primary_refs++; return CUDA_SUCCESS; }
  CUresult r = driver_takes();
  if (r == CUDA_SUCCESS) {
    g_primary_refs = 1;
    g_primary_created++;
  }
  return r;
}
static CUresult drv_primary_release(CUdevice dev) {
  (void)dev;
  g_primary_release_calls++;
  g_undo_attempts++;
  if (g_primary_release_ret != CUDA_SUCCESS) return g_primary_release_ret;
  if (g_primary_refs > 0) g_primary_refs--;
  if (g_primary_refs > 0) return CUDA_SUCCESS;
  return undo();
}
static CUresult drv_primary_reset(CUdevice dev) {
  (void)dev;
  g_primary_reset_calls++;
  g_undo_attempts++;
  if (g_primary_reset_ret != CUDA_SUCCESS) return g_primary_reset_ret;
  if (g_primary_refs > 0) {
    g_primary_refs = 0;
    return undo();
  }
  return CUDA_SUCCESS;
}
static CUresult drv_load(CUmodule *module, const void *image) {
  (void)image;
  *module = MOD;
  return driver_takes();
}
static CUresult drv_load_ex(CUmodule *module, const void *image, unsigned int n, CUjit_option *o, void **v) {
  (void)n; (void)o; (void)v;
  return drv_load(module, image);
}
static CUresult drv_unload(CUmodule module) {
  CHECK(module == MOD, "another module unloaded: %p", (void *)module);
  g_undo_attempts++;
  if (g_module_unload_ret != CUDA_SUCCESS) return g_module_unload_ret;
  return undo();
}
static CUresult drv_get_limit(size_t *value, CUlimit limit) {
  if (limit == CU_LIMIT_MALLOC_HEAP_SIZE) {
    *value = g_heap;
    return CUDA_SUCCESS;
  }
  if (limit != CU_LIMIT_STACK_SIZE) return CUDA_ERROR_UNSUPPORTED_LIMIT;
  *value = g_stack;
  return CUDA_SUCCESS;
}
static CUresult drv_set_limit(CUlimit limit, size_t value) {
  if (limit == CU_LIMIT_MALLOC_HEAP_SIZE) {
    g_heap_sets++;
    g_lock_free_in_call = device_lock_free();
    if (g_driver_ret != CUDA_SUCCESS) return g_driver_ret;
    g_heap = value;  /* The heap is backed later, on its first use. */
    return CUDA_SUCCESS;
  }
  if (limit != CU_LIMIT_STACK_SIZE) return CUDA_ERROR_UNSUPPORTED_LIMIT;
  g_sets++;
  if (g_sets == 2) {
    g_undo_attempts++;
    if (g_limit_restore_ret != CUDA_SUCCESS) return g_limit_restore_ret;
  }
  g_lock_free_in_call = device_lock_free();
  pthread_mutex_lock(&g_limit_test_mutex);
  if (g_limit_test_hold == g_sets) {
    g_limit_test_entered = 1;
    pthread_cond_broadcast(&g_limit_test_cond);
    while (!g_limit_test_release) {
      pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
    }
    g_limit_test_hold = 0;
  }
  pthread_mutex_unlock(&g_limit_test_mutex);
  long long delta = ((long long)value - (long long)g_stack) * 1024;
  if (g_nvml_delay && delta > 0) g_nvml_pending += (unsigned long long)delta;
  if (delta < 0) {
    unsigned long long released = (unsigned long long)(-delta);
    g_nvml_pending = g_nvml_pending > released ? g_nvml_pending - released : 0;
  }
  g_used = g_used - g_stack * 1024 + value * 1024 + g_takes;   /* g_takes: another process */
  g_stack = value;
  return CUDA_SUCCESS;
}
static CUresult drv_graph_attr(CUdevice dev, CUgraphMem_attribute attr, void *value) {
  (void)dev; (void)attr;
  *(cuuint64_t *)value = g_pool;
  return CUDA_SUCCESS;
}
static CUresult drv_graph_trim(CUdevice dev) {
  (void)dev;
  g_used -= g_pool;
  g_pool = 0;
  return CUDA_SUCCESS;
}

static resource_data_t g_config;

#define CUDA_FAKE(sym, fn) cuda_library_entry[CUDA_ENTRY_ENUM(sym)].fn_ptr = (void *)(fn)
#define NVML_FAKE(sym, fn) nvml_library_entry[NVML_ENTRY_ENUM(sym)].fn_ptr = (void *)(fn)

static void legacy_nvml_count(void) {
  unsetenv(SESSION_PATH_ENV);
  session_paths_reset();
  REQUIRE(!session_enabled() && g_vgpu_config == NULL, "legacy count must run without session or quota config");
  NVML_FAKE(nvmlDeviceGetCount, fake_legacy_count);
  NVML_FAKE(nvmlDeviceGetCount_v2, fake_count);
  unsigned int count = 0;
  CHECK(nvmlDeviceGetCount(&count) == NVML_SUCCESS && count == 3, "legacy wrapper called the wrong driver entry");
  CHECK(nvmlDeviceGetCount_v2(&count) == NVML_SUCCESS && count == 1, "v2 wrapper called the wrong driver entry");
  NVML_FAKE(nvmlDeviceGetCount_v2, NULL);
  CHECK(nvmlDeviceGetCount(&count) == NVML_SUCCESS && count == 3, "legacy-only driver count changed");
  count = 0;
  CHECK(nvmlDeviceGetCount_v2(&count) == NVML_ERROR_FUNCTION_NOT_FOUND && count == 0,
        "missing v2 count fell back to the legacy entry");
  CHECK(nvmlDeviceGetCount(NULL) == NVML_ERROR_INVALID_ARGUMENT, "legacy driver error changed");
  NVML_FAKE(nvmlDeviceGetCount, NULL);
  CHECK(nvmlDeviceGetCount(&count) == NVML_ERROR_FUNCTION_NOT_FOUND && count == 0,
        "missing driver entries changed the count");
}

static void install(void) {
  g_config.compatibility_mode = HOST_COMPATIBILITY_MODE;
  g_config.device_count = 1;
  g_config.devices[0].activate = 1;
  g_config.devices[0].memory_limit = 1;
  g_config.devices[0].total_memory = LIMIT;
  g_config.devices[0].real_memory = LIMIT;
  formatUuid(g_uuid, g_config.devices[0].uuid, sizeof(g_config.devices[0].uuid));
  g_vgpu_config = &g_config;

  NVML_FAKE(nvmlInitWithFlags, fake_init);
  NVML_FAKE(nvmlDeviceGetCount_v2, fake_count);
  NVML_FAKE(nvmlDeviceGetCount, fake_count);
  NVML_FAKE(nvmlDeviceGetHandleByIndex_v2, fake_handle);
  NVML_FAKE(nvmlDeviceGetHandleByIndex, fake_handle);
  NVML_FAKE(nvmlDeviceGetIndex, fake_index);
  NVML_FAKE(nvmlDeviceGetUUID, fake_uuid);
  NVML_FAKE(nvmlDeviceGetComputeRunningProcesses_v3, fake_compute);
  NVML_FAKE(nvmlDeviceGetGraphicsRunningProcesses_v3, fake_graphics);

  CUDA_FAKE(cuDeviceGetUuid_v2, drv_uuid);
  CUDA_FAKE(cuDeviceGetCount, drv_device_count);
  CUDA_FAKE(cuDeviceGet, drv_device_get);
  CUDA_FAKE(cuLibraryLoadData, drv_library_load);
  CUDA_FAKE(cuLibraryUnload, drv_library_unload);
  CUDA_FAKE(cuLibraryGetKernel, drv_library_get_kernel);
  CUDA_FAKE(cuKernelGetFunction, drv_kernel_get_function);
  CUDA_FAKE(cuKernelGetLibrary, drv_library_get_library);
  CUDA_FAKE(cuLibraryGetGlobal, drv_library_get_global);
  CUDA_FAKE(cuKernelGetParamInfo, drv_kernel_get_param_info);
  CUDA_FAKE(cuLibraryGetModule, drv_library_get_module);
  CUDA_FAKE(cuCtxGetCurrent, drv_ctx_get_current);
  CUDA_FAKE(cuCtxGetDevice, drv_ctx_device);
  CUDA_FAKE(cuCtxPushCurrent_v2, drv_ctx_push);
  CUDA_FAKE(cuCtxPopCurrent_v2, drv_ctx_pop);
  CUDA_FAKE(cuGraphGetNodes, drv_graph_get_nodes);
  CUDA_FAKE(cuGraphNodeGetType, drv_graph_node_type);
  CUDA_FAKE(cuGraphKernelNodeGetParams_v2, drv_graph_kernel_params);
  CUDA_FAKE(cuGraphInstantiateWithFlags, drv_graph_instantiate);
  CUDA_FAKE(cuGraphExecDestroy, drv_graph_exec_destroy);
  CUDA_FAKE(cuMemAllocPitch_v2, drv_alloc_pitch);
  CUDA_FAKE(cuMemFree_v2, drv_free_pitch);
  CUDA_FAKE(cuMemHostRegister_v2, drv_host_register);
  CUDA_FAKE(cuMemHostAlloc, drv_host_alloc);
  CUDA_FAKE(cuMemHostUnregister, drv_host_undo);
  CUDA_FAKE(cuMemFreeHost, drv_host_undo);
  CUDA_FAKE(cuArrayCreate_v2, drv_array_create);
  CUDA_FAKE(cuArray3DCreate_v2, drv_array3d_create);
  CUDA_FAKE(cuArrayDestroy, drv_array_destroy);
  CUDA_FAKE(cuMipmappedArrayCreate, drv_mipmap_create);
  CUDA_FAKE(cuMipmappedArrayDestroy, drv_mipmap_destroy);
  CUDA_FAKE(cuCtxCreate_v2, drv_ctx_create);
  CUDA_FAKE(cuCtxCreate_v3, drv_ctx_create3);
  CUDA_FAKE(cuCtxCreate_v4, drv_ctx_create4);
  CUDA_FAKE(cuCtxDestroy_v2, drv_ctx_destroy);
  CUDA_FAKE(cuGreenCtxCreate, drv_green_create);
  CUDA_FAKE(cuGreenCtxDestroy, drv_green_destroy);
  CUDA_FAKE(cuDevicePrimaryCtxGetState, drv_primary_state);
  CUDA_FAKE(cuDevicePrimaryCtxRetain, drv_primary_retain);
  CUDA_FAKE(cuDevicePrimaryCtxRelease_v2, drv_primary_release);
  CUDA_FAKE(cuDevicePrimaryCtxReset_v2, drv_primary_reset);
  CUDA_FAKE(cuModuleLoad, drv_load);
  CUDA_FAKE(cuModuleLoadData, drv_load);
  CUDA_FAKE(cuModuleLoadDataEx, drv_load_ex);
  CUDA_FAKE(cuModuleLoadFatBinary, drv_load);
  CUDA_FAKE(cuModuleUnload, drv_unload);
  CUDA_FAKE(cuCtxGetLimit, drv_get_limit);
  CUDA_FAKE(cuCtxSetLimit, drv_set_limit);
  CUDA_FAKE(cuDeviceGetGraphMemAttribute, drv_graph_attr);
  CUDA_FAKE(cuDeviceGraphMemTrim, drv_graph_trim);
}

static void state(unsigned long long used, unsigned long long takes) {
  g_used = used;
  g_takes = takes;
  g_driver_ret = CUDA_SUCCESS;
  g_undone = g_nvml_calls = g_sets = g_undo_attempts = 0;
  g_primary_refs = 0;
  g_primary_retain_calls = g_primary_release_calls = g_primary_reset_calls = 0;
  g_primary_created = 0;
  g_nvml_hold_primary = g_nvml_primary_entered = g_nvml_primary_release = 0;
  g_primary_state_entered = g_primary_state_release = 0;
  g_pool = 0;
  g_ctx_destroy_ret = CUDA_SUCCESS;
  g_green_destroy_ret = CUDA_SUCCESS;
  g_module_unload_ret = CUDA_SUCCESS;
  g_primary_release_ret = CUDA_SUCCESS;
  g_primary_reset_ret = CUDA_SUCCESS;
  g_limit_restore_ret = CUDA_SUCCESS;
  g_lock_free_in_call = -1;
  g_limit_test_hold = g_limit_test_entered = g_limit_test_release = 0;
  g_hold_graph = g_graph_entered = g_graph_release = g_probe_done = 0;
  g_lazy_takes = 0;
  g_lazy_loaded_mask = 0;
  g_lazy_contexts = 0;
  g_lazy_take_on_failure = 0;
  g_kernel_get_calls = 0;
  g_library_get_global_calls = g_kernel_get_param_calls = 0;
  g_library_get_module_calls = g_kernel_get_library_calls = 0;
  g_nvml_delay = 0;
  g_nvml_pending = 0;
  g_driver_take_pending = 0;
  g_lock_probe_may_fail = 0;
  g_nvml_compute_seq = g_nvml_graphics_seq = g_nvml_handle_seq = 0;
  g_nvml_compute_fail_mask = g_nvml_graphics_fail_mask = g_nvml_handle_fail_mask = 0;
  g_nvml_failures = 0;
  g_graphics_part = 0;
  g_graph_instantiated = g_graph_destroyed = 0;
  g_current_ctx = CTX;
}

typedef CUresult (*call_fn)(void **handle);
static CUresult create2(void **h) { return cuCtxCreate_v2((CUcontext *)h, 0, 0); }
static CUresult create3(void **h) { return cuCtxCreate_v3((CUcontext *)h, NULL, 0, 0, 0); }
static CUresult create4(void **h) { return cuCtxCreate_v4((CUcontext *)h, NULL, 0, 0); }
static CUresult retain(void **h) { return cuDevicePrimaryCtxRetain((CUcontext *)h, 0); }
static CUresult load(void **h) { return cuModuleLoad((CUmodule *)h, "f"); }
static CUresult load_data(void **h) { return cuModuleLoadData((CUmodule *)h, "i"); }
static CUresult load_ex(void **h) { return cuModuleLoadDataEx((CUmodule *)h, "i", 0, NULL, NULL); }
static CUresult load_fat(void **h) { return cuModuleLoadFatBinary((CUmodule *)h, "i"); }

static const struct { const char *name; call_fn call; void *handle; } g_calls[] = {
  {"cuCtxCreate_v2", create2, CTX},          {"cuCtxCreate_v3", create3, CTX},
  {"cuCtxCreate_v4", create4, CTX},          {"cuDevicePrimaryCtxRetain", retain, CTX},
  {"cuModuleLoad", load, MOD},               {"cuModuleLoadData", load_data, MOD},
  {"cuModuleLoadDataEx", load_ex, MOD},      {"cuModuleLoadFatBinary", load_fat, MOD},
};

static void creations(void) {
  for (size_t i = 0; i < sizeof(g_calls) / sizeof(g_calls[0]); i++) {
    const char *name = g_calls[i].name;
    void *h = NULL;

    /* Up to the limit exactly: kept. */
    state(LIMIT - 64 * MIB, 64 * MIB);
    CUresult r = g_calls[i].call(&h);
    CHECK(r == CUDA_SUCCESS && h == g_calls[i].handle && g_undone == 0 && g_used == LIMIT,
          "%s that fits: ret %d undone %d used %llu", name, r, g_undone, g_used / MIB);
    /* It may compile for longer than others wait for the lock. */
    CHECK(g_lock_free_in_call == 1, "%s ran with the device lock held", name);

    state(LIMIT - 64 * MIB, 65 * MIB);
    r = g_calls[i].call(&h);
    CHECK(r == CUDA_ERROR_OUT_OF_MEMORY, "%s past the limit returned %d", name, r);
    CHECK(g_undone == 1 && g_used == LIMIT - 64 * MIB, "%s not undone: %d, used %llu", name, g_undone, g_used / MIB);
    CHECK(h == NULL, "%s left a dead handle", name);
    CHECK(device_lock_free(), "%s left the device lock held", name);

    /* Already past the limit, taking nothing more: not its doing. */
    state(LIMIT + 8 * MIB, 0);
    r = g_calls[i].call(&h);
    CHECK(r == CUDA_SUCCESS && g_undone == 0, "%s taking nothing: ret %d undone %d", name, r, g_undone);

    state(LIMIT, 64 * MIB);
    g_driver_ret = CUDA_ERROR_INVALID_VALUE;
    r = g_calls[i].call(&h);
    CHECK(r == CUDA_ERROR_INVALID_VALUE && g_undone == 0, "%s failed by the driver: ret %d undone %d", name, r, g_undone);

    /* The idle graph pool is given back first, as for an allocation. */
    state(LIMIT - 32 * MIB, 64 * MIB);
    g_pool = 128 * MIB;
    r = g_calls[i].call(&h);
    CHECK(r == CUDA_SUCCESS && g_undone == 0 && g_pool == 0, "%s beside an idle pool: ret %d pool %llu", name, r, g_pool / MIB);

    g_config.devices[0].memory_limit = 0;
    state(LIMIT, 64 * MIB);
    r = g_calls[i].call(&h);
    CHECK(r == CUDA_SUCCESS && g_undone == 0 && g_nvml_calls == 0,
          "%s without a limit: ret %d undone %d nvml %d", name, r, g_undone, g_nvml_calls);
    g_config.devices[0].memory_limit = 1;
  }
}

static void green_context(void) {
  const size_t before = LIMIT - 16 * MIB;
  CUgreenCtx ctx = GREEN_CTX;
  state(before, 50 * MIB);
  g_current_ctx = CTX_B;
  g_driver_ret = CUDA_ERROR_INVALID_VALUE;
  CUresult ret = cuGreenCtxCreate(&ctx, GREEN_DESC, 0, 1);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && ctx == GREEN_CTX && g_current_ctx == CTX_B &&
        g_used == before && g_undo_attempts == 0, "green context driver error changed output or state");

  state(before, 50 * MIB);
  g_current_ctx = CTX_B;
  ret = cuGreenCtxCreate(&ctx, GREEN_DESC, 0, 1);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !ctx && g_current_ctx == CTX_B && g_used == before &&
        g_undo_attempts == 1 && g_lock_free_in_call == 1, "green context refusal did not restore state");

  state(before, 50 * MIB);
  g_current_ctx = CTX_B;
  g_green_destroy_ret = CUDA_ERROR_UNKNOWN;
  ret = cuGreenCtxCreate(&ctx, GREEN_DESC, 0, 1);
  CHECK(ret == CUDA_SUCCESS && ctx == GREEN_CTX && g_current_ctx == CTX_B &&
        g_used == before + 50 * MIB && g_undo_attempts == 1, "failed rollback hid a live green context");
  g_green_destroy_ret = CUDA_SUCCESS;
  CHECK(cuGreenCtxDestroy(ctx) == CUDA_SUCCESS && g_used == before && g_current_ctx == CTX_B &&
        g_undo_attempts == 2, "caller could not clean up the green context");
}

/* The runtime retains the primary context over and over: only the retain that
 * creates it takes memory. */
static void active_primary_context(void) {
  CUcontext ctx = NULL;
  state(LIMIT + 8 * MIB, 0);
  g_primary_refs = 1;
  CUresult r = cuDevicePrimaryCtxRetain(&ctx, 0);
  CHECK(r == CUDA_SUCCESS && ctx == CTX && g_primary_refs == 2, "ret %d refs %d", r, g_primary_refs);
  CHECK(g_nvml_calls == 0, "%d NVML queries for an active primary context", g_nvml_calls);
}

typedef struct {
  CUcontext ctx;
  CUresult ret;
} primary_call_t;

static void *primary_retain_worker(void *arg) {
  primary_call_t *call = arg;
  call->ret = cuDevicePrimaryCtxRetain(&call->ctx, 0);
  return NULL;
}

static void *primary_held_retain_worker(void *arg) {
  tls_primary_state_hold = 1;
  primary_call_t *call = arg;
  call->ret = cuDevicePrimaryCtxRetain(&call->ctx, 0);
  tls_primary_state_hold = 0;
  return NULL;
}

static void *primary_release_worker(void *arg) {
  primary_call_t *call = arg;
  call->ret = cuDevicePrimaryCtxRelease_v2(0);
  return NULL;
}

static void *primary_reset_worker(void *arg) {
  primary_call_t *call = arg;
  call->ret = cuDevicePrimaryCtxReset_v2(0);
  return NULL;
}

/* Primary context lifecycle hooks share a per-device mutex. Without it:
 * - a retain that arrives while another is between the driver's creation and
 *   its post-call growth check sees an active primary and skips the check,
 *   keeping an over-limit primary alive after the first retains are refused;
 * - release/reset can pass their active probe while a retain is deciding, or
 *   reset the primary between a retain's active check and driver call so the
 *   retain recreates it without a growth check. */
static void primary_serialization(void) {
  struct timespec pause = {0, 100 * 1000 * 1000};
  pthread_t t1, t2;
  const CUcontext unset = (CUcontext)0xdead;

  /* Retain A creates the context, then waits inside the post-call NVML
   * sample. Retain B must not enter the driver until A is resolved. */
  state(LIMIT - 64 * MIB, 65 * MIB);
  primary_call_t first = {.ctx = unset, .ret = CUDA_ERROR_UNKNOWN};
  primary_call_t second = {.ctx = unset, .ret = CUDA_ERROR_UNKNOWN};
  pthread_mutex_lock(&g_limit_test_mutex);
  g_nvml_hold_primary = 1;
  g_nvml_primary_entered = 0;
  g_nvml_primary_release = 0;
  pthread_mutex_unlock(&g_limit_test_mutex);
  CHECK(pthread_create(&t1, NULL, primary_retain_worker, &first) == 0, "create first retain thread");
  pthread_mutex_lock(&g_limit_test_mutex);
  while (!g_nvml_primary_entered) {
    pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
  }
  pthread_mutex_unlock(&g_limit_test_mutex);
  CHECK(g_primary_refs == 1 && g_used == LIMIT + MIB, "first retain did not create and grow: refs %d used %llu",
        g_primary_refs, g_used / MIB);
  CHECK(pthread_create(&t2, NULL, primary_retain_worker, &second) == 0, "create second retain thread");
  nanosleep(&pause, NULL);
  pthread_mutex_lock(&g_limit_test_mutex);
  CHECK(g_primary_retain_calls == 1, "second retain entered the driver while the first was unresolved: calls %d",
        g_primary_retain_calls);
  g_nvml_hold_primary = 0;
  g_nvml_primary_release = 1;
  pthread_cond_broadcast(&g_limit_test_cond);
  pthread_mutex_unlock(&g_limit_test_mutex);
  pthread_join(t1, NULL);
  pthread_join(t2, NULL);
  CHECK(first.ret == CUDA_ERROR_OUT_OF_MEMORY && first.ctx == NULL,
        "first concurrent retain was not refused: ret %d ctx %p", first.ret, (void *)first.ctx);
  CHECK(second.ret == CUDA_ERROR_OUT_OF_MEMORY && second.ctx == NULL,
        "second concurrent retain was not refused: ret %d ctx %p", second.ret, (void *)second.ctx);
  CHECK(g_primary_refs == 0 && g_primary_created == 2 && g_used == LIMIT - 64 * MIB &&
        g_primary_retain_calls == 2 && device_lock_free(),
        "concurrent retain left a primary behind: refs %d created %d used %llu calls %d",
        g_primary_refs, g_primary_created, g_used / MIB, g_primary_retain_calls);

  /* A retain paused in its active check; a release must wait for it rather
   * than drop the last reference and let the stale active result recreate it. */
  state(LIMIT - 64 * MIB, 40 * MIB);
  g_primary_refs = 1;
  first = (primary_call_t){.ctx = unset, .ret = CUDA_ERROR_UNKNOWN};
  primary_call_t release = {.ret = CUDA_ERROR_UNKNOWN};
  CHECK(pthread_create(&t1, NULL, primary_held_retain_worker, &first) == 0, "create held retain thread");
  pthread_mutex_lock(&g_limit_test_mutex);
  while (!g_primary_state_entered) {
    pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
  }
  pthread_mutex_unlock(&g_limit_test_mutex);
  CHECK(pthread_create(&t2, NULL, primary_release_worker, &release) == 0, "create release thread");
  nanosleep(&pause, NULL);
  pthread_mutex_lock(&g_limit_test_mutex);
  CHECK(g_primary_release_calls == 0 && g_primary_retain_calls == 0,
        "release ran while retain was deciding: release %d retain %d",
        g_primary_release_calls, g_primary_retain_calls);
  g_primary_state_release = 1;
  pthread_cond_broadcast(&g_limit_test_cond);
  pthread_mutex_unlock(&g_limit_test_mutex);
  pthread_join(t1, NULL);
  pthread_join(t2, NULL);
  CHECK(first.ret == CUDA_SUCCESS && first.ctx == CTX && release.ret == CUDA_SUCCESS,
        "retain/release serialization results: retain %d %p release %d",
        first.ret, (void *)first.ctx, release.ret);
  CHECK(g_primary_refs == 1 && g_primary_created == 0 && g_used == LIMIT - 64 * MIB && device_lock_free(),
        "retain/release recreated the primary: refs %d created %d used %llu",
        g_primary_refs, g_primary_created, g_used / MIB);

  /* The same race with reset: it must not reset the primary under a retain
   * whose active check already returned 1, leaving that retain to recreate it. */
  state(LIMIT - 64 * MIB, 40 * MIB);
  g_primary_refs = 1;
  first = (primary_call_t){.ctx = unset, .ret = CUDA_ERROR_UNKNOWN};
  primary_call_t reset = {.ret = CUDA_ERROR_UNKNOWN};
  CHECK(pthread_create(&t1, NULL, primary_held_retain_worker, &first) == 0, "create held retain thread for reset");
  pthread_mutex_lock(&g_limit_test_mutex);
  while (!g_primary_state_entered) {
    pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
  }
  pthread_mutex_unlock(&g_limit_test_mutex);
  CHECK(pthread_create(&t2, NULL, primary_reset_worker, &reset) == 0, "create reset thread");
  nanosleep(&pause, NULL);
  pthread_mutex_lock(&g_limit_test_mutex);
  CHECK(g_primary_reset_calls == 0 && g_primary_retain_calls == 0,
        "reset ran while retain was deciding: reset %d retain %d",
        g_primary_reset_calls, g_primary_retain_calls);
  g_primary_state_release = 1;
  pthread_cond_broadcast(&g_limit_test_cond);
  pthread_mutex_unlock(&g_limit_test_mutex);
  pthread_join(t1, NULL);
  pthread_join(t2, NULL);
  CHECK(first.ret == CUDA_SUCCESS && first.ctx == CTX && reset.ret == CUDA_SUCCESS,
        "retain/reset serialization results: retain %d %p reset %d",
        first.ret, (void *)first.ctx, reset.ret);
  CHECK(g_primary_refs == 0 && g_primary_created == 0 && g_used == LIMIT - 104 * MIB && device_lock_free(),
        "reset/retain recreated the primary: refs %d created %d used %llu",
        g_primary_refs, g_primary_created, g_used / MIB);
}

static void limits(void) {
  g_stack = 1024; /* 1 MiB */
  state(LIMIT - 64 * MIB, 0);
  CUresult r = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 64 * 1024);
  CHECK(r == CUDA_SUCCESS && g_stack == 64 * 1024, "a raise that fits: ret %d stack %zu", r, g_stack);
  CHECK(g_lock_free_in_call == 1, "the limit driver call held the device lock");
  CHECK(device_lock_free(), "the device lock is still held");

  unsigned long long before = g_used;
  g_sets = 0;
  r = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 128 * 1024);
  CHECK(r == CUDA_ERROR_OUT_OF_MEMORY, "a raise past the limit returned %d", r);
  CHECK(g_sets == 2 && g_stack == 64 * 1024 && g_used == before, "not restored: sets %d stack %zu used %llu",
        g_sets, g_stack, g_used / MIB);
  CHECK(device_lock_free(), "the device lock is still held after a refusal");

  int cancel = -1;
  pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, &cancel);
  CHECK(cancel == PTHREAD_CANCEL_ENABLE, "the thread can no longer be cancelled");

  /* Past the limit for another reason: lowering has to stay possible, and so
   * does a raise that takes nothing. */
  g_used = LIMIT + 100 * MIB;
  r = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 32 * 1024);
  CHECK(r == CUDA_SUCCESS && g_stack == 32 * 1024, "lowering past the limit: ret %d stack %zu", r, g_stack);
  g_takes = 64 * MIB;
  r = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 31 * 1024);
  CHECK(r == CUDA_SUCCESS && g_stack == 31 * 1024, "lowering while another process grows: ret %d stack %zu", r, g_stack);
  g_takes = 0;
  r = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 31 * 1024);
  CHECK(r == CUDA_SUCCESS, "setting the same value past the limit: ret %d", r);

  r = cuCtxSetLimit(CU_LIMIT_PRINTF_FIFO_SIZE, 1);
  CHECK(r == CUDA_ERROR_UNSUPPORTED_LIMIT, "a limit the driver refuses returned %d", r);

  g_config.devices[0].memory_limit = 0;
  g_nvml_calls = 0;
  r = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 256 * 1024);
  CHECK(r == CUDA_SUCCESS && g_nvml_calls == 0 && g_lock_free_in_call == 1,
        "without a limit: ret %d nvml %d lock_free %d", r, g_nvml_calls, g_lock_free_in_call);
  g_config.devices[0].memory_limit = 1;
}

static void heap_limits(void) {
  const size_t request = 64 * MIB;
  state(LIMIT - request + 1, 0);
  g_heap = 8 * MIB;
  g_heap_sets = 0;
  CUresult ret = cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, request);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && g_heap_sets == 0 && g_heap == 8 * MIB &&
        g_used == LIMIT - request + 1 && device_lock_free(),
        "heap preflight must reject one byte short before setting the limit: ret %d sets %d", ret, g_heap_sets);

  g_used = LIMIT - request;
  ret = cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, request);
  CHECK(ret == CUDA_SUCCESS && g_heap_sets == 1 && g_heap == request &&
        g_used == LIMIT - request && g_lock_free_in_call == 1,
        "heap raise must fit exactly after releasing one byte: ret %d sets %d", ret, g_heap_sets);

  g_used = LIMIT;
  ret = cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, request);
  CHECK(ret == CUDA_SUCCESS && g_heap == request, "same heap limit returned %d", ret);
  ret = cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, 8 * MIB);
  CHECK(ret == CUDA_SUCCESS && g_heap == 8 * MIB, "lowering the heap limit returned %d", ret);
  int sets = g_heap_sets;
  ret = cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, SIZE_MAX);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && g_heap_sets == sets && g_heap == 8 * MIB,
        "overflow-sized heap raise returned %d", ret);

  state(LIMIT - request + 1, 0);
  g_nvml_handle_fail_mask = 3;
  ret = cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, request);
  CHECK(ret == CUDA_SUCCESS && g_nvml_failures == 2 && g_heap == request,
        "an unavailable preflight sample must preserve the driver path: ret %d failures %d", ret, g_nvml_failures);

  state(LIMIT - 2 * request, 0);
  g_driver_ret = CUDA_ERROR_INVALID_VALUE;
  ret = cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, 2 * request);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && g_heap == request, "native heap setter failure returned %d", ret);

  g_driver_ret = CUDA_SUCCESS;
  g_config.devices[0].memory_limit = 0;
  g_nvml_calls = 0;
  ret = cuCtxSetLimit(CU_LIMIT_MALLOC_HEAP_SIZE, SIZE_MAX);
  CHECK(ret == CUDA_SUCCESS && g_heap == SIZE_MAX && g_nvml_calls == 0,
        "heap raise on an unlimited device: ret %d nvml %d", ret, g_nvml_calls);
  g_config.devices[0].memory_limit = 1;
}

typedef struct {
  size_t value;
  CUresult ret;
} limit_call_t;

static void *limit_thread(void *arg) {
  limit_call_t *call = arg;
  call->ret = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, call->value);
  return NULL;
}

/* Two setters are serialized by the per-device limit mutex, not the device lock:
 * the second does not enter the driver while the first is waiting there, and the
 * device lock stays free for allocations on other contexts. */
static void limit_serialization(void) {
  state(LIMIT - 64 * MIB, 0);
  g_stack = 1024;
  pthread_mutex_lock(&g_limit_test_mutex);
  g_limit_test_hold = 1;
  g_limit_test_entered = 0;
  g_limit_test_release = 0;
  pthread_mutex_unlock(&g_limit_test_mutex);

  limit_call_t first = {.value = 128 * 1024, .ret = CUDA_ERROR_UNKNOWN};
  limit_call_t second = {.value = 64 * 1024, .ret = CUDA_ERROR_UNKNOWN};
  pthread_t t1, t2;
  CHECK(pthread_create(&t1, NULL, limit_thread, &first) == 0, "create first limit thread");
  pthread_mutex_lock(&g_limit_test_mutex);
  while (!g_limit_test_entered) {
    pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
  }
  CHECK(g_lock_free_in_call == 1, "the waiting limit driver call held the device lock");
  pthread_mutex_unlock(&g_limit_test_mutex);
  CHECK(device_lock_free(), "the device lock is held while the limit driver call waits");

  CHECK(pthread_create(&t2, NULL, limit_thread, &second) == 0, "create second limit thread");
  struct timespec delay = {0, 100 * 1000 * 1000};
  nanosleep(&delay, NULL);
  pthread_mutex_lock(&g_limit_test_mutex);
  CHECK(g_sets == 1, "the second setter entered while the first was in the driver: sets %d", g_sets);
  g_limit_test_release = 1;
  pthread_cond_broadcast(&g_limit_test_cond);
  pthread_mutex_unlock(&g_limit_test_mutex);
  pthread_join(t1, NULL);
  pthread_join(t2, NULL);

  CHECK(first.ret == CUDA_ERROR_OUT_OF_MEMORY, "the first raise was not refused: ret %d", first.ret);
  CHECK(second.ret == CUDA_SUCCESS, "the second setter did not run after the restore: ret %d", second.ret);
  CHECK(g_sets == 3 && g_stack == 64 * 1024 && g_used == LIMIT - MIB && g_undo_attempts == 1,
        "limit serialization: sets %d stack %zu used %llu undo %d", g_sets, g_stack,
        g_used / MIB, g_undo_attempts);
  CHECK(device_lock_free(), "limit serialization left the device lock held");
}

static void signal_probe_done(void) {
  pthread_mutex_lock(&g_limit_test_mutex);
  g_probe_done = 1;
  pthread_cond_broadcast(&g_limit_test_cond);
  pthread_mutex_unlock(&g_limit_test_mutex);
}

/* Called with the test mutex held; a blocked call is released by the caller. */
static int probe_completed(void) {
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec++;
  while (!g_probe_done) {
    int rc = pthread_cond_timedwait(&g_limit_test_cond, &g_limit_test_mutex, &until);
    if (rc != 0) break;
  }
  return g_probe_done;
}

static void *other_context_alloc(void *arg) {
  CUresult *ret = arg;
  g_current_ctx = CTX_B;
  CUdeviceptr ptr = 0;
  size_t pitch = 0;
  *ret = cuMemAllocPitch_v2(&ptr, &pitch, 1, 32768, 4);
  signal_probe_done();
  return NULL;
}

static void limit_waits_do_not_block_allocation(void) {
  for (int call = 1; call <= 2; call++) {
    state(LIMIT - 64 * MIB, 0);
    g_stack = 1024;
    g_limit_test_hold = call;
    limit_call_t setter = {.value = 128 * 1024};
    CUresult allocation = CUDA_ERROR_UNKNOWN;
    pthread_t set_thread, alloc_thread;
    if (pthread_create(&set_thread, NULL, limit_thread, &setter)) abort();
    pthread_mutex_lock(&g_limit_test_mutex);
    while (!g_limit_test_entered) pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
    /* An unrelated process can free backing while the setter is in the driver. */
    if (call == 2) g_used -= 80 * MIB;
    CHECK(g_lock_free_in_call == 1, "setter driver call %d holds the device lock", call);
    if (pthread_create(&alloc_thread, NULL, other_context_alloc, &allocation)) abort();
    int completed = probe_completed();
    CHECK(completed && allocation == CUDA_SUCCESS, "another context could not allocate during setter call %d", call);
    g_limit_test_release = 1;
    pthread_cond_broadcast(&g_limit_test_cond);
    pthread_mutex_unlock(&g_limit_test_mutex);
    pthread_join(set_thread, NULL);
    pthread_join(alloc_thread, NULL);
    CHECK(setter.ret == CUDA_ERROR_OUT_OF_MEMORY && g_stack == 1024 && g_sets == 2 &&
          allocation == CUDA_SUCCESS && device_lock_free(), "setter call %d did not cleanly restore", call);
  }
}

static void *graph_instantiate_worker(void *arg) {
  CUresult *ret = arg;
  CUgraphExec exec = NULL;
  *ret = cuGraphInstantiateWithFlags(&exec, GRAPH, 0);
  CHECK(!exec, "over-limit graph left an executable handle");
  return NULL;
}

static void *graph_limit_setter(void *arg) {
  limit_thread(arg);
  signal_probe_done();
  return NULL;
}

static void graph_and_setter_do_not_overwrite_stack(void) {
  state(LIMIT - 16 * MIB, 0);
  g_stack = 32 * 1024;
  g_hold_graph = 1;
  CUresult graph_ret = CUDA_ERROR_UNKNOWN;
  limit_call_t setter = {.value = 16 * 1024};
  pthread_t graph_thread, set_thread;
  if (pthread_create(&graph_thread, NULL, graph_instantiate_worker, &graph_ret)) abort();
  pthread_mutex_lock(&g_limit_test_mutex);
  while (!g_graph_entered) pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
  if (pthread_create(&set_thread, NULL, graph_limit_setter, &setter)) abort();
  CHECK(!probe_completed(), "same-context setter finished during graph stack admission");
  g_graph_release = 1;
  pthread_cond_broadcast(&g_limit_test_cond);
  pthread_mutex_unlock(&g_limit_test_mutex);
  pthread_join(graph_thread, NULL);
  pthread_join(set_thread, NULL);
  CHECK(graph_ret == CUDA_ERROR_OUT_OF_MEMORY && setter.ret == CUDA_SUCCESS &&
        g_stack == setter.value && g_used == LIMIT - 32 * MIB && device_lock_free(),
        "graph rollback overwrote the same-context setter: graph=%d setter=%d stack=%zu used=%llu",
        graph_ret, setter.ret, g_stack, g_used / MIB);
}

static void rollback_failures(void) {
  CUresult r;
  void *h = NULL;

  for (size_t i = 0; i < 3; i++) {
    state(LIMIT - 64 * MIB, 65 * MIB);
    g_current_ctx = CTX_B;
    g_ctx_destroy_ret = CUDA_ERROR_UNKNOWN;
    h = NULL;
    r = g_calls[i].call(&h);
    CHECK(r == CUDA_SUCCESS && h == CTX && g_current_ctx == CTX &&
          g_used == LIMIT + MIB && g_undo_attempts == 1 && device_lock_free(),
          "%s: failed rollback hid a live context: ret %d handle %p used %llu attempts %d",
          g_calls[i].name, r, h, g_used / MIB, g_undo_attempts);
  }

  state(LIMIT - 64 * MIB, 65 * MIB);
  g_primary_release_ret = CUDA_ERROR_UNKNOWN;
  h = NULL;
  r = g_calls[3].call(&h);
  CHECK(r == CUDA_SUCCESS && h == CTX && g_primary_refs == 1 &&
        g_used == LIMIT + MIB && g_undo_attempts == 1 && device_lock_free(),
        "failed primary rollback hid a live reference: ret %d handle %p refs %d used %llu attempts %d",
        r, h, g_primary_refs, g_used / MIB, g_undo_attempts);

  for (size_t i = 4; i < 8; i++) {
    state(LIMIT - 64 * MIB, 65 * MIB);
    g_module_unload_ret = CUDA_ERROR_UNKNOWN;
    h = NULL;
    r = g_calls[i].call(&h);
    CHECK(r == CUDA_SUCCESS && h == MOD && g_used == LIMIT + MIB &&
          g_undo_attempts == 1 && device_lock_free(),
          "%s: failed rollback hid a live module: ret %d handle %p used %llu attempts %d",
          g_calls[i].name, r, h, g_used / MIB, g_undo_attempts);
  }

  state(LIMIT - 64 * MIB, 0);
  g_stack = 1024;
  g_limit_restore_ret = CUDA_ERROR_UNKNOWN;
  r = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 128 * 1024);
  CHECK(r == CUDA_SUCCESS && g_stack == 128 * 1024 && g_sets == 2 &&
        g_undo_attempts == 1 && g_used == LIMIT + 63 * MIB && device_lock_free(),
        "failed limit restore hid the raised limit: ret %d stack %zu sets %d used %llu attempts %d",
        r, g_stack, g_sets, g_used / MIB, g_undo_attempts);
}

static void pitched_allocation(void) {
  CUdeviceptr ptr = 0;
  size_t pitch = 0;
  g_pitch_alloc_calls = g_pitch_free_calls = 0;
  g_pitch_free_ret = CUDA_SUCCESS;

  state(LIMIT - 16 * MIB, 16 * MIB);
  CUresult ret = cuMemAllocPitch_v2(&ptr, &pitch, 1, 32768, 4);
  CHECK(ret == CUDA_SUCCESS && ptr != 0 && pitch == 512 && g_pitch_free_calls == 0,
        "pitch exactly at limit: ret %d pitch %zu", ret, pitch);

  state(LIMIT - 8 * MIB, 16 * MIB);
  ret = cuMemAllocPitch_v2(&ptr, &pitch, 1, 32768, 4);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ptr == 0 && pitch == 0 && g_pitch_free_calls == 1 &&
        g_used == LIMIT - 8 * MIB, "device pitch rollback: ret %d pitch %zu", ret, pitch);
  int cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
  CHECK(cancel_state == PTHREAD_CANCEL_ENABLE, "rollback did not restore cancellation");
  pthread_setcancelstate(cancel_state, NULL);

  g_pitch_free_ret = CUDA_ERROR_UNKNOWN;
  ret = cuMemAllocPitch_v2(&ptr, &pitch, 1, 32768, 4);
  CHECK(ret == CUDA_SUCCESS && ptr != 0 && pitch == 512 && g_pitch_free_calls == 2 &&
        g_used == LIMIT + 8 * MIB, "a failed rollback lost the caller's allocation");

  state(LIMIT - 8 * MIB, 0);
  ret = cuMemAllocPitch_v2(&ptr, &pitch, SIZE_MAX, 2, 4);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && g_nvml_calls == 0, "invalid pitch round-up reached budget admission");
  ret = cuMemAllocPitch_v2(&ptr, &pitch, 1024, SIZE_MAX, 4);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && g_nvml_calls == 0, "invalid pitch product reached budget admission");
  ret = cuMemAllocPitch_v2(NULL, &pitch, 1, 32768, 4);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && g_nvml_calls == 0 && g_pitch_alloc_calls == 6,
        "invalid pitch arguments should reach the driver");

  state(LIMIT - 8 * MIB, 0);
  ret = cuMemAlloc_v2(&ptr, SIZE_MAX);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY, "a wrapped budget comparison returned %d", ret);
}

static void pinned_host_memory(void) {
  void *ptr = NULL;
  state(LIMIT + 8 * MIB, 0);
  g_host_undo_ret = CUDA_SUCCESS;
  CHECK(cuMemHostRegister_v2(&g_host_buffer, 1, 0) == CUDA_SUCCESS && g_undone == 0,
        "preexisting device overage refused registration without growth");
  CHECK(cuMemHostAlloc(&ptr, 1, 0) == CUDA_SUCCESS && ptr == &g_host_buffer && g_undone == 0,
        "preexisting device overage refused a host allocation without growth");

  state(LIMIT - 8 * MIB, 16 * MIB);
  CHECK(cuMemHostRegister_v2(&g_host_buffer, 1, 0) == CUDA_ERROR_OUT_OF_MEMORY && g_undone == 1,
        "device growth from registration was not undone");
  CHECK(cuMemHostAlloc(&ptr, 1, 0) == CUDA_ERROR_OUT_OF_MEMORY && ptr == NULL && g_undone == 2,
        "device growth from host allocation was not undone");

  g_host_undo_ret = CUDA_ERROR_UNKNOWN;
  CHECK(cuMemHostAlloc(&ptr, 1, 0) == CUDA_SUCCESS && ptr == &g_host_buffer && g_undone == 2,
        "failed host free lost the caller's allocation");
  CHECK(cuMemHostRegister_v2(&g_host_buffer, 1, 0) == CUDA_SUCCESS && g_undone == 2,
        "failed unregister hid a live registration");
}

static void array_residency(void) {
  const CUDA_ARRAY_DESCRIPTOR desc = {
    .Width = 129, .Height = 16384, .Format = CU_AD_FORMAT_FLOAT, .NumChannels = 1,
  };
  CUarray array = NULL;
  state(LIMIT - 10 * MIB, 10 * MIB);
  g_array_undo_ret = CUDA_SUCCESS;
  CHECK(cuArrayCreate_v2(&array, &desc) == CUDA_SUCCESS && array != NULL && g_undone == 0,
        "an array that fits was refused");
  state(LIMIT - 9 * MIB, 10 * MIB);
  CHECK(cuArrayCreate_v2(&array, &desc) == CUDA_ERROR_OUT_OF_MEMORY && array == NULL &&
        g_used == LIMIT - 9 * MIB && g_undone == 1, "array quota rollback did not restore usage");
  g_array_undo_ret = CUDA_ERROR_UNKNOWN;
  CHECK(cuArrayCreate_v2(&array, &desc) == CUDA_SUCCESS && array != NULL && g_undone == 1,
        "failed rollback hid a live array");
  state(LIMIT - 9 * MIB, 10 * MIB);
  g_driver_ret = CUDA_ERROR_INVALID_VALUE;
  CHECK(cuArrayCreate_v2(&array, &desc) == CUDA_ERROR_INVALID_VALUE && g_undone == 0,
        "the hook replaced a driver error");

  CUDA_ARRAY3D_DESCRIPTOR desc3 = {
    .Width = 129, .Height = 8192, .Depth = 2,
    .Format = CU_AD_FORMAT_FLOAT, .NumChannels = 1,
  };
  state(LIMIT - 9 * MIB, 10 * MIB);
  g_array_undo_ret = CUDA_SUCCESS;
  CHECK(cuArray3DCreate_v2(&array, &desc3) == CUDA_ERROR_OUT_OF_MEMORY && array == NULL &&
        g_used == LIMIT - 9 * MIB && g_undone == 1, "dense 3D allocation escaped the quota");

  /* An unmapped object is not a reason to refuse unrelated concurrent growth. */
  const unsigned int flags[] = {CUDA_ARRAY3D_SPARSE, CUDA_ARRAY3D_DEFERRED_MAPPING};
  for (size_t i = 0; i < sizeof(flags) / sizeof(*flags); ++i) {
    state(LIMIT - 9 * MIB, 10 * MIB);
    desc3.Flags = flags[i];
    CHECK(cuArray3DCreate_v2(&array, &desc3) == CUDA_SUCCESS && array != NULL && g_undone == 0,
          "unmapped 3D array flag %#x changed admission", flags[i]);
  }

  desc3.Flags = 0;
  CUmipmappedArray chain = NULL;
  state(LIMIT - 12 * MIB, 12 * MIB);
  CHECK(cuMipmappedArrayCreate(&chain, &desc3, 8) == CUDA_SUCCESS && chain != NULL && g_undone == 0,
        "a mipmapped array that fits was refused");
  state(LIMIT - 10 * MIB, 12 * MIB);
  CHECK(cuMipmappedArrayCreate(&chain, &desc3, 8) == CUDA_ERROR_OUT_OF_MEMORY && chain == NULL &&
        g_used == LIMIT - 10 * MIB && g_undone == 1, "mip chain rollback did not restore usage");
  g_array_undo_ret = CUDA_ERROR_UNKNOWN;
  CHECK(cuMipmappedArrayCreate(&chain, &desc3, 8) == CUDA_SUCCESS && chain != NULL && g_undone == 1,
        "failed rollback hid a live mip chain");
}

static void mipmap_sample_failure(void) {
  const CUDA_ARRAY3D_DESCRIPTOR desc = {
    .Width = 4097, .Height = 4096, .Format = CU_AD_FORMAT_BC1_UNORM, .NumChannels = 4,
  };
  const struct {
    const char *name;
    unsigned int compute, graphics, handle;
    unsigned long long headroom;
    CUresult expected;
  } cases[] = {
    {"healthy over", 0, 0, 0, 10 * MIB, CUDA_ERROR_OUT_OF_MEMORY},
    {"compute recovered", 2, 0, 0, 10 * MIB, CUDA_ERROR_OUT_OF_MEMORY},
    {"handle recovered", 0, 0, 2, 10 * MIB, CUDA_ERROR_OUT_OF_MEMORY},
    {"graphics lower bound", 0, 6, 0, 10 * MIB, CUDA_ERROR_OUT_OF_MEMORY},
    {"compute unresolved", 6, 0, 0, 10 * MIB, CUDA_ERROR_UNKNOWN},
    {"handle unresolved", 0, 0, 6, 10 * MIB, CUDA_ERROR_UNKNOWN},
    {"compute recovered under", 2, 0, 0, 16 * MIB, CUDA_SUCCESS},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    CUmipmappedArray chain = NULL;
    const unsigned long long before = LIMIT - cases[i].headroom;
    state(before, 12 * MIB);
    g_array_undo_ret = CUDA_SUCCESS;
    g_nvml_compute_fail_mask = cases[i].compute;
    g_nvml_graphics_fail_mask = cases[i].graphics;
    g_nvml_handle_fail_mask = cases[i].handle;
    CUresult ret = cuMipmappedArrayCreate(&chain, &desc, 8);
    printf("mipmap %s: ret=%d live=%d used=%llu rollback=%d faults=%d\n",
           cases[i].name, ret, chain != NULL, g_used, g_undone, g_nvml_failures);
    CHECK(ret == cases[i].expected && device_lock_free(), "mipmap %s", cases[i].name);
    CHECK(g_nvml_failures == ((cases[i].compute | cases[i].graphics | cases[i].handle) == 6 ? 2 :
                             (cases[i].compute | cases[i].graphics | cases[i].handle) != 0),
          "mipmap %s did not reach the intended faults", cases[i].name);
    if (cases[i].expected != CUDA_SUCCESS) {
      CHECK(chain == NULL && g_used == before && g_undone == 1,
            "mipmap %s did not restore headroom", cases[i].name);
    }
    if (chain != NULL) CHECK(drv_mipmap_destroy(chain) == CUDA_SUCCESS, "mipmap cleanup");
  }

  CUmipmappedArray chain = (CUmipmappedArray)0x123;
  state(LIMIT - 10 * MIB, 12 * MIB);
  g_driver_ret = CUDA_ERROR_INVALID_VALUE;
  g_nvml_handle_fail_mask = 6;
  CHECK(cuMipmappedArrayCreate(&chain, &desc, 8) == CUDA_ERROR_INVALID_VALUE &&
        chain == (CUmipmappedArray)0x123 && g_nvml_handle_seq == 1 && g_undone == 0,
        "mipmap driver error was changed");

  state(LIMIT - 10 * MIB, 12 * MIB);
  g_config.devices[0].memory_limit = 0;
  g_nvml_handle_fail_mask = 7;
  CHECK(cuMipmappedArrayCreate(&chain, &desc, 8) == CUDA_SUCCESS &&
        g_nvml_handle_seq == 0 && g_undone == 0 && g_used == LIMIT + 2 * MIB,
        "unlimited mipmap queried NVML or changed the driver result");
  g_config.devices[0].memory_limit = 1;
  CHECK(drv_mipmap_destroy(chain) == CUDA_SUCCESS, "unlimited mipmap cleanup");

  state(LIMIT - 10 * MIB, 12 * MIB);
  g_nvml_handle_fail_mask = 6;
  g_array_undo_ret = CUDA_ERROR_UNKNOWN;
  CHECK(cuMipmappedArrayCreate(&chain, &desc, 8) == CUDA_SUCCESS &&
        chain == (CUmipmappedArray)0x600 && g_used == LIMIT + 2 * MIB,
        "mipmap failed rollback hid the live handle");
  g_array_undo_ret = CUDA_SUCCESS;
  CHECK(drv_mipmap_destroy(chain) == CUDA_SUCCESS && g_used == LIMIT - 10 * MIB,
        "mipmap caller cleanup after failed rollback");
  g_used -= 6 * MIB;
  CHECK(cuMipmappedArrayCreate(&chain, &desc, 8) == CUDA_SUCCESS &&
        g_used == LIMIT - 4 * MIB, "mipmap retry after releasing filler");
  CHECK(drv_mipmap_destroy(chain) == CUDA_SUCCESS && g_used == LIMIT - 16 * MIB,
        "mipmap retry cleanup");
}

static CUresult drv_launch_function_attr(int *value, CUfunction_attribute attr, CUfunction fn) {
  CHECK(fn == FUNCTION, "unexpected launch function");
  switch (attr) {
    case CU_FUNC_ATTRIBUTE_LOCAL_SIZE_BYTES: *value = 64 * 1024; break;
    case CU_FUNC_ATTRIBUTE_MAX_DYNAMIC_SHARED_SIZE_BYTES: *value = 48 * 1024; break;
    case CU_FUNC_ATTRIBUTE_MAX_THREADS_PER_BLOCK: *value = 1024; break;
    default: return CUDA_ERROR_INVALID_VALUE;
  }
  return CUDA_SUCCESS;
}

static CUresult drv_launch_device_attr(int *value, CUdevice_attribute attr, CUdevice dev) {
  (void)attr;
  CHECK(dev == 0, "unexpected launch device");
  *value = 1024;
  return CUDA_SUCCESS;
}

static CUresult drv_launch_failure(CUfunction fn, unsigned int gx, unsigned int gy, unsigned int gz,
                                   unsigned int bx, unsigned int by, unsigned int bz, unsigned int shared,
                                   CUstream stream, void **params, void **extra) {
  (void)fn; (void)gx; (void)gy; (void)gz; (void)bx; (void)by; (void)bz;
  (void)shared; (void)stream; (void)params; (void)extra;
  pthread_mutex_lock(&g_limit_test_mutex);
  g_limit_test_entered = 1;
  pthread_cond_broadcast(&g_limit_test_cond);
  while (!g_limit_test_release) pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
  pthread_mutex_unlock(&g_limit_test_mutex);
  return CUDA_ERROR_INVALID_VALUE;
}

static void *launch_failure_thread(void *arg) {
  CUresult *ret = arg;
  *ret = cuLaunchKernel(FUNCTION, 1, 1, 1, 32, 1, 1, 0, NULL, NULL, NULL);
  return NULL;
}

static void launch_preflight_restore_failure(void) {
  const unsigned long long used = LIMIT - 32 * MIB;
  CUDA_FAKE(cuFuncGetAttribute, drv_launch_function_attr);
  CUDA_FAKE(cuDeviceGetAttribute, drv_launch_device_attr);
  CUDA_FAKE(cuLaunchKernel, drv_launch_failure);

  for (int restore_fails = 0; restore_fails <= 1; ++restore_fails) {
    state(used, 0);
    g_stack = 1024;
    g_limit_restore_ret = restore_fails ? CUDA_ERROR_UNKNOWN : CUDA_SUCCESS;
    /* An unexpected submission must fail the assertion rather than hang. */
    g_limit_test_release = 1;
    CUresult ret = cuLaunchKernel(FUNCTION, 1, 1, 1, 32, 1, 1, 0, NULL, NULL, NULL);
    const size_t expected_stack = restore_fails ? 64 * 1024 : 1024;
    const unsigned long long expected_used = restore_fails ? LIMIT + 31 * MIB : used;
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !g_limit_test_entered &&
          g_sets == 2 && g_undo_attempts == 1 && g_stack == expected_stack &&
          g_used == expected_used && device_lock_free(),
          "launch preflight restore_fails=%d: ret %d submitted %d sets %d attempts %d stack %zu used %llu MiB",
          restore_fails, ret, g_limit_test_entered, g_sets, g_undo_attempts, g_stack, g_used / MIB);
    printf("launch preflight restore_fails=%d: ret=%d submitted=%d stack=%zu used=%llu MiB\n",
           restore_fails, ret, g_limit_test_entered, g_stack, g_used / MIB);
    if (restore_fails) {
      CHECK(cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 1024) == CUDA_SUCCESS && g_stack == 1024,
            "explicit decrease must recover stack after native rollback failure");
    }
  }

  CUDA_FAKE(cuFuncGetAttribute, NULL);
  CUDA_FAKE(cuDeviceGetAttribute, NULL);
  CUDA_FAKE(cuLaunchKernel, NULL);
}

static void launch_limit_serialization(int adequate_stack) {
  const unsigned long long used = LIMIT - 128 * MIB;
  state(used, 0);
  g_stack = adequate_stack ? 64 * 1024 : 1024;
  const size_t initial_stack = g_stack;
  const int pre_submit_sets = !adequate_stack;
  CUDA_FAKE(cuFuncGetAttribute, drv_launch_function_attr);
  CUDA_FAKE(cuDeviceGetAttribute, drv_launch_device_attr);
  CUDA_FAKE(cuLaunchKernel, drv_launch_failure);
  CUresult launch = CUDA_ERROR_UNKNOWN;
  limit_call_t setter = {.value = 32 * 1024, .ret = CUDA_ERROR_UNKNOWN};
  pthread_t launcher, setter_thread;
  REQUIRE(pthread_create(&launcher, NULL, launch_failure_thread, &launch) == 0, "start launcher");
  pthread_mutex_lock(&g_limit_test_mutex);
  while (!g_limit_test_entered) pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
  CHECK(g_sets == pre_submit_sets && g_stack == 64 * 1024, "launch did not enter with its stack reserved");
  pthread_mutex_unlock(&g_limit_test_mutex);
  REQUIRE(pthread_create(&setter_thread, NULL, limit_thread, &setter) == 0, "start setter");
  struct timespec delay = {0, 100 * 1000 * 1000};
  nanosleep(&delay, NULL);
  pthread_mutex_lock(&g_limit_test_mutex);
  CHECK(g_sets == pre_submit_sets, "setter entered before launch rollback");
  g_limit_test_release = 1;
  pthread_cond_broadcast(&g_limit_test_cond);
  pthread_mutex_unlock(&g_limit_test_mutex);
  pthread_join(launcher, NULL);
  pthread_join(setter_thread, NULL);
  CHECK(launch == CUDA_ERROR_INVALID_VALUE && setter.ret == CUDA_SUCCESS,
        "native launch return %d, setter return %d", launch, setter.ret);
  CHECK(g_sets == (adequate_stack ? 1 : 3) && g_stack == setter.value &&
        g_used == used - initial_stack * 1024 + setter.value * 1024,
        "failed launch rollback did not preserve the subsequent setter");
  CUDA_FAKE(cuFuncGetAttribute, NULL);
  CUDA_FAKE(cuDeviceGetAttribute, NULL);
  CUDA_FAKE(cuLaunchKernel, NULL);
}

CUresult cuStreamBeginCapture(CUstream stream);

static int g_launch_capture_announcements;

static CUresult drv_launch_capture_rejected(CUstream stream) {
  (void)stream;
  g_launch_capture_announcements++;
  return CUDA_ERROR_INVALID_VALUE;
}

static CUresult drv_launch_pool_attr(CUdevice dev, CUgraphMem_attribute attr, void *value) {
  /* Exercise a capture announcement while admission is reading the pool. */
  CHECK(cuStreamBeginCapture(NULL) == CUDA_ERROR_INVALID_VALUE,
        "capture announcement did not reach the driver");
  return drv_graph_attr(dev, attr, value);
}

static void launch_growth_with_capture_announcement(void) {
  state(LIMIT - 32 * MIB, 0);
  g_stack = 1024;
  g_pool = 31 * MIB;
  g_launch_capture_announcements = 0;
  g_limit_test_release = 1;
  CUDA_FAKE(cuFuncGetAttribute, drv_launch_function_attr);
  CUDA_FAKE(cuDeviceGetAttribute, drv_launch_device_attr);
  CUDA_FAKE(cuLaunchKernel, drv_launch_failure);
  CUDA_FAKE(cuDeviceGetGraphMemAttribute, drv_launch_pool_attr);
  CUDA_FAKE(cuStreamBeginCapture, drv_launch_capture_rejected);

  alarm(5);
  CUresult ret = cuLaunchKernel(FUNCTION, 1, 1, 1, 32, 1, 1, 0, NULL, NULL, NULL);
  alarm(0);
  CHECK(g_launch_capture_announcements == 2 && g_pool == 0 && g_limit_test_entered &&
        ret == CUDA_ERROR_INVALID_VALUE && device_lock_free(),
        "capture and Graph trim progress: ret %d announcements %d pool %llu submit %d",
        ret, g_launch_capture_announcements, g_pool, g_limit_test_entered);
  CUDA_FAKE(cuFuncGetAttribute, NULL);
  CUDA_FAKE(cuDeviceGetAttribute, NULL);
  CUDA_FAKE(cuLaunchKernel, NULL);
  CUDA_FAKE(cuDeviceGetGraphMemAttribute, drv_graph_attr);
  CUDA_FAKE(cuStreamBeginCapture, NULL);
}

CUresult cuStreamBeginCaptureToGraph(CUstream stream, CUgraph graph,
                                     const CUgraphNode *dependencies,
                                     const CUgraphEdgeData *edges,
                                     size_t count, CUstreamCaptureMode mode);
CUresult cuStreamEndCapture(CUstream stream, CUgraph *graph);

static int g_launch_capture_started;
static int g_hold_capture_begin, g_capture_begin_entered, g_release_capture_begin;
static int g_launch_capture_invalidated, g_launch_capture_context_queries;
static CUcontext g_launch_capture_owner;
static const CUstream launch_capture_stream = (CUstream)0x910;
static const CUstream launch_idle_stream = (CUstream)0x911;

static CUresult drv_launch_stream_context(CUstream stream, CUcontext *ctx) {
  if (stream == launch_idle_stream) {
    *ctx = CTX;
    return CUDA_SUCCESS;
  }
  CHECK(stream == launch_capture_stream, "unexpected stream context query");
  if (g_launch_capture_started) {
    g_launch_capture_context_queries++;
    g_launch_capture_invalidated = 1;
    return CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED;
  }
  *ctx = g_launch_capture_owner;
  return CUDA_SUCCESS;
}

static CUresult drv_launch_capture_status(CUstream stream, CUstreamCaptureStatus *status) {
  if (stream != launch_capture_stream || !g_launch_capture_started) {
    *status = CU_STREAM_CAPTURE_STATUS_NONE;
  } else {
    *status = g_launch_capture_invalidated ? CU_STREAM_CAPTURE_STATUS_INVALIDATED
                                           : CU_STREAM_CAPTURE_STATUS_ACTIVE;
  }
  return CUDA_SUCCESS;
}

static CUresult drv_launch_capture_begin(CUstream stream, CUgraph graph,
                                        const CUgraphNode *dependencies,
                                        const CUgraphEdgeData *edges,
                                        size_t count, CUstreamCaptureMode mode) {
  (void)dependencies; (void)edges; (void)count; (void)mode;
  CHECK(stream == launch_capture_stream && graph == GRAPH, "unexpected capture origin");
  pthread_mutex_lock(&g_limit_test_mutex);
  if (g_hold_capture_begin) {
    g_capture_begin_entered = 1;
    pthread_cond_broadcast(&g_limit_test_cond);
    while (!g_release_capture_begin) pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
  }
  g_launch_capture_started = 1;
  pthread_mutex_unlock(&g_limit_test_mutex);
  return CUDA_SUCCESS;
}

static CUresult drv_launch_capture_end(CUstream stream, CUgraph *graph) {
  CHECK(stream == launch_capture_stream, "unexpected capture end stream");
  g_launch_capture_started = 0;
  if (g_launch_capture_invalidated) {
    *graph = NULL;
    return CUDA_ERROR_STREAM_CAPTURE_INVALIDATED;
  }
  *graph = GRAPH;
  return CUDA_SUCCESS;
}

static void *start_launch_capture(void *arg) {
  CUresult *ret = arg;
  *ret = cuStreamBeginCaptureToGraph(launch_capture_stream, GRAPH, NULL, NULL, 0,
                                    CU_STREAM_CAPTURE_MODE_RELAXED);
  return NULL;
}

static CUresult drv_launch_pool_start_capture(CUdevice dev, CUgraphMem_attribute attr, void *value) {
  if (!g_launch_capture_started) {
    CUresult ret = CUDA_ERROR_UNKNOWN;
    pthread_t thread;
    REQUIRE(pthread_create(&thread, NULL, start_launch_capture, &ret) == 0, "start capture thread");
    REQUIRE(pthread_join(thread, NULL) == 0 && ret == CUDA_SUCCESS, "capture did not begin: %d", ret);
  }
  return drv_graph_attr(dev, attr, value);
}

static CUresult launch_with_stack(void) {
  return cuLaunchKernel(FUNCTION, 1, 1, 1, 32, 1, 1, 0, NULL, NULL, NULL);
}

static CUresult drv_launch_success(CUfunction fn, unsigned int gx, unsigned int gy, unsigned int gz,
                                   unsigned int bx, unsigned int by, unsigned int bz, unsigned int shared,
                                   CUstream stream, void **params, void **extra) {
  if (stream == launch_capture_stream && g_launch_capture_invalidated) {
    return CUDA_ERROR_STREAM_CAPTURE_INVALIDATED;
  }
  CUresult ret = drv_launch_failure(fn, gx, gy, gz, bx, by, bz, shared, stream, params, extra);
  return ret == CUDA_ERROR_INVALID_VALUE ? CUDA_SUCCESS : ret;
}

static void launch_growth_with_open_capture(CUcontext capture_owner) {
  const unsigned long long used = LIMIT - 32 * MIB;
  state(used, 0);
  g_stack = 1024;
  g_pool = MIB;
  g_launch_capture_started = 0;
  g_launch_capture_invalidated = 0;
  g_launch_capture_context_queries = 0;
  g_launch_capture_owner = capture_owner;
  g_limit_test_release = 1;
  CUDA_FAKE(cuFuncGetAttribute, drv_launch_function_attr);
  CUDA_FAKE(cuDeviceGetAttribute, drv_launch_device_attr);
  CUDA_FAKE(cuLaunchKernel, drv_launch_success);
  CUDA_FAKE(cuLaunchKernel_ptsz, drv_launch_success);
  CUDA_FAKE(cuStreamGetCtx, drv_launch_stream_context);
  CUDA_FAKE(cuStreamGetCtx_ptsz, drv_launch_stream_context);
  CUDA_FAKE(cuStreamIsCapturing, drv_launch_capture_status);
  CUDA_FAKE(cuStreamIsCapturing_ptsz, drv_launch_capture_status);
  CUDA_FAKE(cuDeviceGetGraphMemAttribute, drv_launch_pool_start_capture);
  CUDA_FAKE(cuStreamBeginCaptureToGraph, drv_launch_capture_begin);
  CUDA_FAKE(cuStreamEndCapture, drv_launch_capture_end);

  alarm(5);
  CUresult ret = launch_with_stack();
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && g_launch_capture_started && !g_limit_test_entered &&
        g_stack == 64 * 1024 && g_used == LIMIT + 31 * MIB && device_lock_free(),
        "open capture must defer rollback: ret %d submitted %d stack %zu used %llu MiB",
        ret, g_limit_test_entered, g_stack, g_used / MIB);
  ret = launch_with_stack();
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !g_limit_test_entered && g_sets == 1,
        "retry during capture used a refused stack: ret %d submitted %d sets %d",
        ret, g_limit_test_entered, g_sets);
  g_current_ctx = CTX_B;
  ret = launch_with_stack();
  CHECK(ret == CUDA_SUCCESS && g_limit_test_entered && g_sets == 1,
        "unrelated context blocked during capture: ret %d sets %d", ret, g_sets);
  for (int ptsz = 0; ptsz <= 1; ptsz++) {
    const CUcontext contexts[] = {CTX, CTX_B};
    for (size_t i = 0; i < sizeof(contexts) / sizeof(contexts[0]); i++) {
      /* Try both current contexts to check that the explicit stream is authoritative. */
      g_current_ctx = contexts[i];
      g_limit_test_entered = 0;
      ret = (ptsz ? cuLaunchKernel_ptsz : cuLaunchKernel)(
          FUNCTION, 1, 1, 1, 32, 1, 1, 0, launch_capture_stream, NULL, NULL);
      CUresult expected = capture_owner == CTX ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS;
      CHECK(ret == expected && g_limit_test_entered == (expected == CUDA_SUCCESS) &&
            g_launch_capture_context_queries == 0 && g_sets == 1 && g_current_ctx == contexts[i],
            "explicit capture launch ptsz=%d owner=%p current=%p: ret %d submitted %d unsafe queries %d sets %d",
            ptsz, (void *)capture_owner, (void *)contexts[i], ret, g_limit_test_entered,
            g_launch_capture_context_queries, g_sets);
    }
  }
  g_current_ctx = CTX;
  g_limit_test_entered = 0;
  CUgraph graph = NULL;
  CHECK(cuStreamEndCapture(launch_capture_stream, &graph) == CUDA_SUCCESS && graph == GRAPH,
        "capture must end normally");
  CUDA_FAKE(cuDeviceGetGraphMemAttribute, drv_graph_attr);
  g_hold_capture_begin = 1;
  g_capture_begin_entered = 0;
  g_release_capture_begin = 0;
  pthread_t capture_thread;
  CUresult begin = CUDA_ERROR_UNKNOWN;
  REQUIRE(pthread_create(&capture_thread, NULL, start_launch_capture, &begin) == 0,
          "start paused capture");
  pthread_mutex_lock(&g_limit_test_mutex);
  while (!g_capture_begin_entered) pthread_cond_wait(&g_limit_test_cond, &g_limit_test_mutex);
  pthread_mutex_unlock(&g_limit_test_mutex);

  g_current_ctx = CTX_B;
  for (int ptsz = 0; ptsz <= 1; ptsz++) {
    g_limit_test_entered = 0;
    ret = (ptsz ? cuLaunchKernel_ptsz : cuLaunchKernel)(
        FUNCTION, 1, 1, 1, 32, 1, 1, 0, launch_idle_stream, NULL, NULL);
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !g_limit_test_entered && g_sets == 1 &&
          g_current_ctx == CTX_B,
          "idle cross-context stream during capture begin ptsz=%d: ret %d submitted %d sets %d",
          ptsz, ret, g_limit_test_entered, g_sets);
  }
  pthread_mutex_lock(&g_limit_test_mutex);
  g_release_capture_begin = 1;
  pthread_cond_broadcast(&g_limit_test_cond);
  pthread_mutex_unlock(&g_limit_test_mutex);
  REQUIRE(pthread_join(capture_thread, NULL) == 0 && begin == CUDA_SUCCESS,
          "paused capture did not begin: %d", begin);
  g_hold_capture_begin = 0;
  graph = NULL;
  CHECK(cuStreamEndCapture(launch_capture_stream, &graph) == CUDA_SUCCESS && graph == GRAPH,
        "paused capture must end normally");
  g_current_ctx = CTX;
  g_limit_test_entered = 0;
  ret = cuLaunchKernel(FUNCTION, 1, 1, 1, 32, 1, 1, 0, launch_idle_stream, NULL, NULL);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !g_limit_test_entered && g_stack == 1024 &&
        g_used <= used && device_lock_free(),
        "tight retry after capture must recover and recheck: ret %d submitted %d stack %zu used %llu MiB",
        ret, g_limit_test_entered, g_stack, g_used / MIB);
  g_used -= 64 * MIB;
  ret = cuLaunchKernel_ptsz(FUNCTION, 1, 1, 1, 32, 1, 1, 0, launch_idle_stream, NULL, NULL);
  CHECK(ret == CUDA_SUCCESS && g_limit_test_entered && g_stack == 64 * 1024 &&
        g_used <= used - MIB && device_lock_free(),
        "retry after releasing filler must reach native launch: ret %d submitted %d stack %zu used %llu MiB",
        ret, g_limit_test_entered, g_stack, g_used / MIB);
  alarm(0);

  CUDA_FAKE(cuFuncGetAttribute, NULL);
  CUDA_FAKE(cuDeviceGetAttribute, NULL);
  CUDA_FAKE(cuLaunchKernel, NULL);
  CUDA_FAKE(cuLaunchKernel_ptsz, NULL);
  CUDA_FAKE(cuStreamGetCtx, NULL);
  CUDA_FAKE(cuStreamGetCtx_ptsz, NULL);
  CUDA_FAKE(cuStreamIsCapturing, NULL);
  CUDA_FAKE(cuStreamIsCapturing_ptsz, NULL);
  CUDA_FAKE(cuStreamBeginCaptureToGraph, NULL);
  CUDA_FAKE(cuStreamEndCapture, NULL);
}

static CUresult load_library_data(void **h) {
  return cuLibraryLoadData((CUlibrary *)h, "image", NULL, NULL, 0, NULL, NULL, 0);
}

static CUresult load_library_file(void **h) {
  return cuLibraryLoadFromFile((CUlibrary *)h, "image", NULL, NULL, 0, NULL, NULL, 0);
}

static void load_sample_failures(void) {
  const call_fn loads[] = {load, load_data, load_ex, load_fat, load_library_data, load_library_file};
  void *saved = cuda_library_entry[CUDA_ENTRY_ENUM(cuLibraryLoadFromFile)].fn_ptr;
  CUDA_FAKE(cuLibraryLoadFromFile, drv_library_load);
  for (size_t i = 0; i < sizeof(loads) / sizeof(loads[0]); ++i) {
    for (int fault = 0; fault < 10; ++fault) {
      int fits = fault == 0 || fault == 6 || fault == 7;
      state(fault == 0 ? LIMIT + MIB : LIMIT - 8 * MIB,
            fault == 0 ? 0 : fits ? 8 * MIB : 16 * MIB);
      g_library_undo_ret = CUDA_SUCCESS;
      switch (fault) {
        case 0: g_nvml_compute_fail_mask = 1; break; /* recovered, no growth */
        case 1: g_nvml_handle_fail_mask = 3; break;
        case 2: g_nvml_compute_fail_mask = 2; break;
        case 3: g_nvml_graphics_fail_mask = 6; break;
        case 4: g_nvml_compute_fail_mask = 4; break;
        case 5: g_nvml_handle_fail_mask = 12; break;
        case 6: g_nvml_compute_fail_mask = 3; break; /* missing baseline, fits */
        case 7: g_nvml_graphics_fail_mask = 2; break;
        case 8: g_nvml_compute_fail_mask = 6; g_driver_ret = CUDA_ERROR_INVALID_VALUE; break;
        case 9:
          g_nvml_compute_fail_mask = 6;
          g_library_undo_ret = g_module_unload_ret = CUDA_ERROR_UNKNOWN;
          break;
      }
      void *handle = NULL;
      CUresult ret = loads[i](&handle);
      CHECK(device_lock_free() && g_lock_free_in_call == 1, "load %zu fault %d lock", i, fault);
      if (fault == 8) {
        CHECK(ret == CUDA_ERROR_INVALID_VALUE && !g_undone, "load %zu driver error", i);
      } else if (fits || fault == 9) {
        CHECK(ret == CUDA_SUCCESS && handle == (i < 4 ? (void *)MOD : (void *)LIBRARY) && !g_undone,
              "load %zu fault %d lost live handle, ret %d", i, fault, ret);
      } else {
        CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !handle && g_undone == 1 && g_used == LIMIT - 8 * MIB,
              "load %zu fault %d ret %d rollback %d", i, fault, ret, g_undone);
      }
    }
  }
  CUDA_FAKE(cuLibraryLoadFromFile, saved);
  g_library_undo_ret = g_module_unload_ret = CUDA_SUCCESS;
}

static void library_residency(void) {
  const char code[] = "driver fixture";
  CUlibrary library = NULL;
  g_library_undo_ret = CUDA_SUCCESS;
  state(LIMIT + 8 * MIB, 0);
  CHECK(cuLibraryLoadData(&library, code, NULL, NULL, 0, NULL, NULL, 0) == CUDA_SUCCESS &&
        library != NULL && g_undone == 0, "no-growth library load was refused");

  state(LIMIT - 8 * MIB, 16 * MIB);
  CHECK(cuLibraryLoadData(&library, code, NULL, NULL, 0, NULL, NULL, 0) == CUDA_ERROR_OUT_OF_MEMORY &&
        library == NULL && g_used == LIMIT - 8 * MIB && g_undone == 1, "library quota rollback did not restore usage");

  g_library_undo_ret = CUDA_ERROR_UNKNOWN;
  CHECK(cuLibraryLoadData(&library, code, NULL, NULL, 0, NULL, NULL, 0) == CUDA_SUCCESS &&
        library != NULL && g_undone == 1, "failed rollback hid a live library");

  g_visible_devices = 2;
  g_library_undo_ret = CUDA_SUCCESS;
  state(LIMIT - 8 * MIB, 16 * MIB);
  CHECK(cuLibraryLoadData(&library, code, NULL, NULL, 0, NULL, NULL, 0) == CUDA_ERROR_OUT_OF_MEMORY &&
        library == NULL && g_used == LIMIT - 8 * MIB && g_undone == 1,
        "an unmapped visible device disabled the mapped device's library quota");
  g_visible_devices = 1;

  state(LIMIT - 8 * MIB, 16 * MIB);
  CHECK(cuLibraryLoadData(NULL, code, NULL, NULL, 0, NULL, NULL, 0) == CUDA_ERROR_INVALID_VALUE &&
        g_undone == 0 && g_nvml_calls == 0, "NULL output changed the driver error or sampled quota");
}

static void library_lazy_admission(void) {
  const char code[] = "driver fixture";
  CUlibrary library = NULL;
  CUkernel kernel = NULL;
  CUfunction fn = NULL;
  g_library_undo_ret = CUDA_SUCCESS;

  state(64 * MIB, 0);
  g_lazy_takes = 128 * MIB;
  CHECK(cuLibraryLoadData(&library, code, NULL, NULL, 0, NULL, NULL, 0) == CUDA_SUCCESS &&
        library == LIBRARY, "lazy library load failed");
  CHECK(cuLibraryGetKernel(&kernel, library, "touch") == CUDA_SUCCESS && kernel == KERNEL,
        "library kernel lookup failed");

  /* The first context is the unguarded teacher: its growth is recorded. */
  g_current_ctx = CTX;
  g_nvml_calls = g_kernel_get_calls = 0;
  CHECK(cuKernelGetFunction(&fn, kernel) == CUDA_SUCCESS && fn == FUNCTION &&
        g_used == 192 * MIB && g_kernel_get_calls == 1 && g_nvml_calls == 2 &&
        g_lock_free_in_call == 0 && device_lock_free(),
        "first lazy materialization was not learned under the device lock: used %llu nvml %d",
        g_used / MIB, g_nvml_calls);

  /* Once resident in a context, later calls there do no quota work. */
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = NULL;
  CHECK(cuKernelGetFunction(&fn, kernel) == CUDA_SUCCESS && fn == FUNCTION &&
        g_used == 192 * MIB && g_kernel_get_calls == 1 && g_nvml_calls == 0 &&
        g_lock_free_in_call == 1, "resident context was checked again: nvml %d", g_nvml_calls);

  /* A fresh context short of the learned cost is refused before the driver. */
  g_current_ctx = CTX_B;
  g_used = LIMIT - 64 * MIB;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = (CUfunction)0xdead;
  CUresult ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && fn == NULL && g_used == LIMIT - 64 * MIB &&
        g_kernel_get_calls == 0 && g_nvml_calls > 0 && g_current_ctx == CTX_B && device_lock_free(),
        "fresh context past the limit: ret %d fn %p used %llu calls %d nvml %d",
        ret, (void *)fn, g_used / MIB, g_kernel_get_calls, g_nvml_calls);

  /* Refusing the fresh context leaves the already loaded context usable. */
  g_current_ctx = CTX;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = NULL;
  CHECK(cuKernelGetFunction(&fn, kernel) == CUDA_SUCCESS && fn == FUNCTION &&
        g_used == LIMIT - 64 * MIB && g_kernel_get_calls == 1 && g_nvml_calls == 0,
        "existing context was disturbed by the refusal");

  /* Releasing headroom makes the retry succeed and materializes that context. */
  g_current_ctx = CTX_B;
  g_used = LIMIT - 200 * MIB;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = NULL;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT - 72 * MIB &&
        g_kernel_get_calls == 1 && g_lock_free_in_call == 0,
        "retry after releasing headroom: ret %d fn %p used %llu", ret, (void *)fn, g_used / MIB);
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = NULL;
  CHECK(cuKernelGetFunction(&fn, kernel) == CUDA_SUCCESS && fn == FUNCTION &&
        g_used == LIMIT - 72 * MIB && g_kernel_get_calls == 1 && g_nvml_calls == 0 &&
        g_lock_free_in_call == 1, "retry context did not become resident");

  /* Exactly fitting is admitted. */
  g_current_ctx = CTX_C;
  g_used = LIMIT - 128 * MIB;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = NULL;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT && g_kernel_get_calls == 1,
        "exact-fit fresh context: ret %d fn %p used %llu", ret, (void *)fn, g_used / MIB);

  /* A driver failure is passed through and leaves the context unmarked. */
  g_current_ctx = CTX_D;
  g_used = LIMIT / 2;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = (CUfunction)0xdead;
  g_driver_ret = CUDA_ERROR_INVALID_VALUE;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && fn == (CUfunction)0xdead && g_used == LIMIT / 2 &&
        g_kernel_get_calls == 1 && device_lock_free(),
        "driver failure changed: ret %d fn %p used %llu", ret, (void *)fn, g_used / MIB);
  g_driver_ret = CUDA_SUCCESS;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = NULL;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT / 2 + 128 * MIB &&
        g_kernel_get_calls == 1 && g_lock_free_in_call == 0,
        "retry after driver failure: ret %d fn %p used %llu", ret, (void *)fn, g_used / MIB);

  /* No memory limit and malformed calls stay passthroughs without NVML. */
  g_config.devices[0].memory_limit = 0;
  g_current_ctx = CTX_E;
  g_used = LIMIT - 8 * MIB;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = NULL;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT + 120 * MIB &&
        g_kernel_get_calls == 1 && g_nvml_calls == 0 && g_lock_free_in_call == 1,
        "without a limit: ret %d nvml %d lock_free %d", ret, g_nvml_calls, g_lock_free_in_call);
  g_config.devices[0].memory_limit = 1;
  g_current_ctx = CTX_E;

  g_nvml_calls = g_kernel_get_calls = 0;
  CHECK(cuKernelGetFunction(NULL, kernel) == CUDA_ERROR_INVALID_VALUE &&
        cuKernelGetFunction(&fn, NULL) == CUDA_ERROR_INVALID_VALUE &&
        g_nvml_calls == 0 && g_kernel_get_calls == 2, "NULL arguments reached quota admission");
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = (CUfunction)0xdead;
  CHECK(cuKernelGetFunction(&fn, (CUkernel)0x999) == CUDA_ERROR_INVALID_VALUE &&
        g_nvml_calls == 0 && g_kernel_get_calls == 1, "unknown kernel reached quota admission");
  g_current_ctx = NULL;
  g_nvml_calls = g_kernel_get_calls = 0;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_ERROR_INVALID_CONTEXT && g_nvml_calls == 0 && g_kernel_get_calls == 1 &&
        device_lock_free(), "no current context: ret %d nvml %d", ret, g_nvml_calls);
  g_current_ctx = CTX_E;

  /* Destroying a context forgets its residency; a reused handle is admitted
   * again. The check is active with two visible devices as well. */
  g_current_ctx = CTX;
  CHECK(cuCtxDestroy_v2(CTX) == CUDA_SUCCESS && g_current_ctx == NULL &&
        (g_lazy_loaded_mask & 1u) == 0 && g_lazy_contexts == 4, "context teardown fixture failed");
  g_visible_devices = 2;
  g_current_ctx = CTX;
  g_used = LIMIT - 200 * MIB;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = NULL;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT - 72 * MIB &&
        g_kernel_get_calls == 1 && g_nvml_calls > 0 && g_lock_free_in_call == 0,
        "destroyed context stayed resident or two-device check was skipped: ret %d nvml %d lock_free %d",
        ret, g_nvml_calls, g_lock_free_in_call);
  g_visible_devices = 1;
  g_current_ctx = CTX;

  /* A forked child has no valid handles: cost and kernel mapping are dropped,
   * so the first child context is unguarded rather than refusing stale cost. */
  pid_t child = fork();
  REQUIRE(child >= 0, "fork");
  if (child == 0) {
    child_after_fork();
    g_library_undo_ret = CUDA_SUCCESS;
    g_visible_devices = 1;
    g_config.devices[0].memory_limit = 1;
    g_lazy_takes = 128 * MIB;
    g_lazy_loaded_mask = 0;
    g_lazy_contexts = 0;
    g_kernel_get_calls = g_nvml_calls = 0;
    g_driver_ret = CUDA_SUCCESS;
    g_current_ctx = CTX_E;
    CUkernel rebound = NULL;
    g_used = LIMIT - 64 * MIB;
    fn = NULL;
    CUresult r = cuLibraryGetKernel(&rebound, LIBRARY, "touch");
    if (r == CUDA_SUCCESS && rebound == KERNEL) r = cuKernelGetFunction(&fn, rebound);
    _exit(r == CUDA_SUCCESS && fn == FUNCTION && g_kernel_get_calls == 1 &&
                  g_used == LIMIT + 64 * MIB ? 0 : 2);
  }
  int status = 0;
  REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "fork child failed to reset library admission state: %d", status);

  /* Unloading clears learned cost and residency. Reusing the same handle with
   * a larger old cost must learn the new, smaller cost from the first context. */
  g_current_ctx = CTX;
  g_used = g_lazy_takes * (unsigned long long)g_lazy_contexts;
  g_library_undo_ret = CUDA_SUCCESS;
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
        g_lazy_loaded_mask == 0 && g_used == 0, "library unload fixture failed");

  g_lazy_takes = 64 * MIB;
  g_used = LIMIT - 100 * MIB;
  library = NULL;
  CHECK(cuLibraryLoadData(&library, code, NULL, NULL, 0, NULL, NULL, 0) == CUDA_SUCCESS &&
        library == LIBRARY && g_used == LIMIT - 100 * MIB, "reload failed");
  kernel = NULL;
  CHECK(cuLibraryGetKernel(&kernel, library, "touch") == CUDA_SUCCESS && kernel == KERNEL,
        "reloaded kernel lookup failed");
  g_current_ctx = CTX;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = NULL;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT - 36 * MIB &&
        g_kernel_get_calls == 1, "unload left the old 128 MiB cost behind: ret %d used %llu",
        ret, g_used / MIB);
  g_current_ctx = CTX_B;
  g_used = LIMIT - 32 * MIB;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = (CUfunction)0xdead;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && fn == NULL && g_kernel_get_calls == 0,
        "new 64 MiB cost was not learned: ret %d calls %d", ret, g_kernel_get_calls);

  g_used = g_lazy_takes * (unsigned long long)g_lazy_contexts;
  g_library_undo_ret = CUDA_SUCCESS;
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
        g_lazy_loaded_mask == 0 && g_used == 0, "second unload fixture failed");

  /* A genuinely zero-cost library stays admitted in every fresh context, but
   * zero growth is never cached as a known cost: later fresh contexts still
   * take the lock and sample NVML, so delayed reporting cannot look free. */
  g_lazy_takes = 0;
  g_used = LIMIT + 8 * MIB;
  library = NULL;
  CHECK(cuLibraryLoadData(&library, code, NULL, NULL, 0, NULL, NULL, 0) == CUDA_SUCCESS &&
        library == LIBRARY && g_used == LIMIT + 8 * MIB, "zero-cost reload failed");
  kernel = NULL;
  CHECK(cuLibraryGetKernel(&kernel, library, "touch") == CUDA_SUCCESS && kernel == KERNEL,
        "zero-cost kernel lookup failed");
  g_current_ctx = CTX_B;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = NULL;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT + 8 * MIB &&
        g_kernel_get_calls == 1 && g_nvml_calls == 2 && g_lock_free_in_call == 0,
        "zero-cost first context: ret %d nvml %d lock_free %d", ret, g_nvml_calls, g_lock_free_in_call);
  g_current_ctx = CTX_C;
  g_nvml_calls = g_kernel_get_calls = 0;
  fn = NULL;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT + 8 * MIB &&
        g_kernel_get_calls == 1 && g_nvml_calls == 2 && g_lock_free_in_call == 0,
        "zero-cost fresh context skipped admission: ret %d nvml %d lock_free %d",
        ret, g_nvml_calls, g_lock_free_in_call);

  g_library_undo_ret = CUDA_SUCCESS;
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0,
        "final library unload failed");
}

typedef enum {
  ENTRY_GLOBAL,
  ENTRY_PARAM,
  ENTRY_MODULE,
  ENTRY_COUNT,
} lazy_entry_t;

typedef struct {
  CUdeviceptr dptr;
  size_t bytes;
  size_t offset;
  size_t size;
  CUmodule module;
} lazy_entry_out_t;

static const char *lazy_entry_name(lazy_entry_t kind) {
  switch (kind) {
    case ENTRY_GLOBAL: return "cuLibraryGetGlobal";
    case ENTRY_PARAM: return "cuKernelGetParamInfo";
    case ENTRY_MODULE: return "cuLibraryGetModule";
    default: return "?";
  }
}

static int lazy_entry_calls(lazy_entry_t kind) {
  switch (kind) {
    case ENTRY_GLOBAL: return g_library_get_global_calls;
    case ENTRY_PARAM: return g_kernel_get_param_calls;
    case ENTRY_MODULE: return g_library_get_module_calls;
    default: return 0;
  }
}

static void lazy_entry_arm(lazy_entry_out_t *o) {
  o->dptr = (CUdeviceptr)0xdead;
  o->bytes = 0xdead;
  o->offset = 0xdead;
  o->size = 0xdead;
  o->module = (CUmodule)0xdead;
}

static int lazy_entry_outputs_ok(lazy_entry_t kind, const lazy_entry_out_t *o) {
  switch (kind) {
    case ENTRY_GLOBAL: return o->dptr == 0x1234 && o->bytes == 128 * MIB;
    case ENTRY_PARAM: return o->offset == 8 && o->size == 8;
    case ENTRY_MODULE: return o->module == MOD;
    default: return 0;
  }
}

static int lazy_entry_outputs_cleared(lazy_entry_t kind, const lazy_entry_out_t *o) {
  switch (kind) {
    case ENTRY_GLOBAL: return o->dptr == 0 && o->bytes == 0;
    case ENTRY_PARAM: return o->offset == 0 && o->size == 0;
    case ENTRY_MODULE: return o->module == NULL;
    default: return 0;
  }
}

static int lazy_entry_outputs_armed(lazy_entry_t kind, const lazy_entry_out_t *o) {
  switch (kind) {
    case ENTRY_GLOBAL: return o->dptr == (CUdeviceptr)0xdead && o->bytes == 0xdead;
    case ENTRY_PARAM: return o->offset == 0xdead && o->size == 0xdead;
    case ENTRY_MODULE: return o->module == (CUmodule)0xdead;
    default: return 0;
  }
}

static CUresult call_lazy_entry(lazy_entry_t kind, CUlibrary library, CUkernel kernel,
                                lazy_entry_out_t *o) {
  switch (kind) {
    case ENTRY_GLOBAL:
      return cuLibraryGetGlobal(&o->dptr, &o->bytes, library, "big");
    case ENTRY_PARAM:
      return cuKernelGetParamInfo(kernel, 0, &o->offset, &o->size);
    case ENTRY_MODULE:
      return cuLibraryGetModule(&o->module, library);
    default:
      return CUDA_ERROR_INVALID_VALUE;
  }
}

static void lazy_fixture(CUlibrary *library, CUkernel *kernel, const char *code) {
  *library = NULL;
  *kernel = NULL;
  CHECK(cuLibraryLoadData(library, code, NULL, NULL, 0, NULL, NULL, 0) == CUDA_SUCCESS &&
        *library == LIBRARY, "lazy library load failed");
  CHECK(cuLibraryGetKernel(kernel, *library, "touch") == CUDA_SUCCESS && *kernel == KERNEL,
        "library kernel lookup failed");
}

static void library_mixed_entries(void) {
  const char code[] = "driver fixture";
  g_library_undo_ret = CUDA_SUCCESS;

  for (int k = 0; k < (int)ENTRY_COUNT; k++) {
    lazy_entry_t kind = (lazy_entry_t)k;
    const char *name = lazy_entry_name(kind);
    CUlibrary library = NULL;
    CUkernel kernel = NULL;
    CUfunction fn = NULL;
    lazy_entry_out_t o;
    CUresult ret;

    state(64 * MIB, 0);
    g_lazy_takes = 128 * MIB;
    lazy_fixture(&library, &kernel, code);

    /* A learns the positive cost through the tracked get-function path. */
    g_current_ctx = CTX;
    g_nvml_calls = g_kernel_get_calls = 0;
    fn = NULL;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == 192 * MIB &&
          g_kernel_get_calls == 1 && g_nvml_calls == 2 && g_lock_free_in_call == 0,
          "%s: teacher get-function: ret %d used %llu nvml %d",
          name, ret, g_used / MIB, g_nvml_calls);

    /* B pre-materializes through the other entry: tracked under the same lock
     * and marked resident, so the later get-function is only a cache hit. */
    g_current_ctx = CTX_B;
    g_used = LIMIT - 200 * MIB;
    lazy_entry_arm(&o);
    int before_calls = lazy_entry_calls(kind);
    g_nvml_calls = g_kernel_get_calls = 0;
    g_lock_free_in_call = -1;
    ret = call_lazy_entry(kind, library, kernel, &o);
    CHECK(ret == CUDA_SUCCESS && lazy_entry_outputs_ok(kind, &o) &&
          lazy_entry_calls(kind) == before_calls + 1 && g_kernel_get_calls == 0 &&
          g_used == LIMIT - 72 * MIB && g_nvml_calls == 3 &&
          g_lock_free_in_call == 0 && device_lock_free(),
          "%s: pre-materialize B: ret %d used %llu nvml %d calls %d",
          name, ret, g_used / MIB, g_nvml_calls, lazy_entry_calls(kind));

    g_used = LIMIT - 64 * MIB;
    g_nvml_calls = g_kernel_get_calls = 0;
    fn = (CUfunction)0xdead;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_kernel_get_calls == 1 &&
          g_nvml_calls == 0 && g_lock_free_in_call == 1 &&
          g_used == LIMIT - 64 * MIB && device_lock_free(),
          "%s: pre-materialized B falsely refused or rechecked: ret %d fn %p nvml %d calls %d",
          name, ret, (void *)fn, g_nvml_calls, g_kernel_get_calls);

    /* A cold context is refused before the driver, with outputs cleared. */
    g_current_ctx = CTX_C;
    g_used = LIMIT - 64 * MIB;
    lazy_entry_arm(&o);
    before_calls = lazy_entry_calls(kind);
    g_nvml_calls = g_kernel_get_calls = 0;
    ret = call_lazy_entry(kind, library, kernel, &o);
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && lazy_entry_outputs_cleared(kind, &o) &&
          lazy_entry_calls(kind) == before_calls && g_used == LIMIT - 64 * MIB &&
          g_current_ctx == CTX_C && g_nvml_calls > 0 && device_lock_free(),
          "%s: cold materializer refusal: ret %d calls %d used %llu",
          name, ret, lazy_entry_calls(kind), g_used / MIB);
    fn = (CUfunction)0xdead;
    g_kernel_get_calls = g_nvml_calls = 0;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && fn == NULL && g_kernel_get_calls == 0 &&
          g_used == LIMIT - 64 * MIB && g_current_ctx == CTX_C && device_lock_free(),
          "%s: cold get-function refusal: ret %d fn %p calls %d",
          name, ret, (void *)fn, g_kernel_get_calls);

    /* The teacher context stays usable. */
    g_current_ctx = CTX;
    g_kernel_get_calls = g_nvml_calls = 0;
    fn = NULL;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_kernel_get_calls == 1 &&
          g_nvml_calls == 0 && g_lock_free_in_call == 1,
          "%s: teacher disturbed by refusal", name);

    /* Unload drops the cache; now A materializes through the other entry
     * first. Its positive growth must still become the learned cost. */
    g_current_ctx = CTX;
    CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
          g_lazy_loaded_mask == 0, "%s: unload fixture failed", name);
    state(64 * MIB, 0);
    g_lazy_takes = 128 * MIB;
    lazy_fixture(&library, &kernel, code);
    CUkernel target = kind == ENTRY_PARAM ? KERNEL_B : KERNEL;
    int before_lib_calls = g_kernel_get_library_calls;
    before_calls = lazy_entry_calls(kind);
    lazy_entry_arm(&o);
    g_nvml_calls = g_kernel_get_calls = 0;
    g_lock_free_in_call = -1;
    ret = call_lazy_entry(kind, library, target, &o);
    CHECK(ret == CUDA_SUCCESS && lazy_entry_outputs_ok(kind, &o) &&
          lazy_entry_calls(kind) == before_calls + 1 && g_used == 192 * MIB &&
          g_nvml_calls == 2 && g_lock_free_in_call == 0 && device_lock_free(),
          "%s: materialize-first A did not learn under lock: ret %d used %llu nvml %d",
          name, ret, g_used / MIB, g_nvml_calls);
    if (kind == ENTRY_PARAM) {
      CHECK(g_kernel_get_library_calls == before_lib_calls + 1,
            "param on unmapped kernel did not resolve its library");
    }

    fn = NULL;
    g_kernel_get_calls = g_nvml_calls = 0;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == 192 * MIB &&
          g_kernel_get_calls == 1 && g_nvml_calls == 0 && g_lock_free_in_call == 1,
          "%s: A get-function after materialize-first: ret %d nvml %d",
          name, ret, g_nvml_calls);

    g_current_ctx = CTX_B;
    g_used = LIMIT - 64 * MIB;
    fn = (CUfunction)0xdead;
    g_kernel_get_calls = g_nvml_calls = 0;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && fn == NULL && g_kernel_get_calls == 0 &&
          g_used == LIMIT - 64 * MIB && device_lock_free(),
          "%s: materialize-first learned cost did not refuse cold B: ret %d calls %d",
          name, ret, g_kernel_get_calls);

    g_used = LIMIT - 200 * MIB;
    lazy_entry_arm(&o);
    before_calls = lazy_entry_calls(kind);
    g_nvml_calls = g_kernel_get_calls = 0;
    g_lock_free_in_call = -1;
    ret = call_lazy_entry(kind, library, target, &o);
    CHECK(ret == CUDA_SUCCESS && lazy_entry_outputs_ok(kind, &o) &&
          lazy_entry_calls(kind) == before_calls + 1 && g_used == LIMIT - 72 * MIB &&
          g_nvml_calls == 3 && g_lock_free_in_call == 0 && device_lock_free(),
          "%s: retry materializer B: ret %d used %llu nvml %d",
          name, ret, g_used / MIB, g_nvml_calls);
    fn = NULL;
    g_kernel_get_calls = g_nvml_calls = 0;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_kernel_get_calls == 1 &&
          g_nvml_calls == 0 && g_lock_free_in_call == 1,
          "%s: B get-function after retry was not resident", name);

    g_current_ctx = CTX;
    CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
          g_lazy_loaded_mask == 0, "%s: final unload failed", name);
  }
}

static void library_materializer_failure(void) {
  const char code[] = "driver fixture";
  g_library_undo_ret = CUDA_SUCCESS;

  for (int k = 0; k < (int)ENTRY_COUNT; k++) {
    lazy_entry_t kind = (lazy_entry_t)k;
    const char *name = lazy_entry_name(kind);
    CUlibrary library = NULL;
    CUkernel kernel = NULL;
    lazy_entry_out_t o;
    CUresult ret;

    state(64 * MIB, 0);
    g_lazy_takes = 128 * MIB;
    lazy_fixture(&library, &kernel, code);
    g_current_ctx = CTX;
    g_driver_ret = CUDA_ERROR_INVALID_VALUE;
    lazy_entry_arm(&o);
    int before_calls = lazy_entry_calls(kind);
    g_nvml_calls = g_kernel_get_calls = 0;
    g_lock_free_in_call = -1;
    ret = call_lazy_entry(kind, library, kernel, &o);
    CHECK(ret == CUDA_ERROR_INVALID_VALUE && lazy_entry_outputs_armed(kind, &o) &&
          lazy_entry_calls(kind) == before_calls + 1 && g_used == 64 * MIB &&
          g_nvml_calls == 2 && g_lock_free_in_call == 0 && device_lock_free(),
          "%s: driver failure pass-through: ret %d used %llu nvml %d",
          name, ret, g_used / MIB, g_nvml_calls);

    g_driver_ret = CUDA_SUCCESS;
    lazy_entry_arm(&o);
    g_nvml_calls = g_kernel_get_calls = 0;
    g_lock_free_in_call = -1;
    ret = call_lazy_entry(kind, library, kernel, &o);
    CHECK(ret == CUDA_SUCCESS && lazy_entry_outputs_ok(kind, &o) &&
          lazy_entry_calls(kind) == before_calls + 2 && g_used == 192 * MIB &&
          g_nvml_calls == 2 && g_lock_free_in_call == 0 && device_lock_free(),
          "%s: retry after driver failure was marked resident: ret %d used %llu nvml %d lock_free %d",
          name, ret, g_used / MIB, g_nvml_calls, g_lock_free_in_call);

    g_current_ctx = CTX;
    CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
          g_lazy_loaded_mask == 0, "%s: failure unload failed", name);
  }
}

/* The driver can materialize library residency before rejecting a bad name or
 * index. Positive growth from a failed call is still learned, while residency
 * remains success-only: a later tight call in the same fresh context may be
 * conservatively refused until room reaches the learned cost. */
static void library_materializer_failure_growth(void) {
  const char code[] = "driver fixture";
  g_library_undo_ret = CUDA_SUCCESS;

  /* A cold context whose first materializing call fails still teaches cost. */
  {
    CUlibrary library = NULL;
    CUkernel kernel = NULL;
    CUfunction fn = (CUfunction)0xdead;
    state(64 * MIB, 0);
    g_lazy_takes = 128 * MIB;
    lazy_fixture(&library, &kernel, code);
    g_current_ctx = CTX;
    g_driver_ret = CUDA_ERROR_NOT_FOUND;
    g_lazy_take_on_failure = 1;
    g_nvml_calls = g_kernel_get_calls = 0;
    g_lock_free_in_call = -1;
    CUresult ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_ERROR_NOT_FOUND && fn == (CUfunction)0xdead &&
          g_kernel_get_calls == 1 && g_used == 192 * MIB &&
          g_nvml_calls == 2 && g_lock_free_in_call == 0 && device_lock_free(),
          "get-function growth on failure did not learn cost: ret %d fn %p used %llu nvml %d",
          ret, (void *)fn, g_used / MIB, g_nvml_calls);

    g_driver_ret = CUDA_SUCCESS;
    g_lazy_take_on_failure = 0;
    /* A stayed unmarked after its failure and is admitted normally. */
    fn = NULL;
    g_kernel_get_calls = g_nvml_calls = 0;
    g_lock_free_in_call = -1;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == 192 * MIB &&
          g_kernel_get_calls == 1 && g_nvml_calls == 3 &&
          g_lock_free_in_call == 0 && device_lock_free(),
          "failed call marked A resident: ret %d used %llu nvml %d lock_free %d",
          ret, g_used / MIB, g_nvml_calls, g_lock_free_in_call);

    g_current_ctx = CTX_B;
    g_used = LIMIT - 64 * MIB;
    fn = (CUfunction)0xdead;
    g_kernel_get_calls = g_nvml_calls = 0;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && fn == NULL &&
          g_kernel_get_calls == 0 && g_used == LIMIT - 64 * MIB &&
          g_nvml_calls > 0 && device_lock_free(),
          "failed call growth did not guard cold B: ret %d fn %p calls %d",
          ret, (void *)fn, g_kernel_get_calls);

    g_used = LIMIT - 200 * MIB;
    fn = NULL;
    g_kernel_get_calls = g_nvml_calls = 0;
    g_lock_free_in_call = -1;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT - 72 * MIB &&
          g_kernel_get_calls == 1 && g_nvml_calls == 3 &&
          g_lock_free_in_call == 0 && device_lock_free(),
          "B retry after failed-call cost: ret %d used %llu nvml %d",
          ret, g_used / MIB, g_nvml_calls);

    /* A is resident after its successful call: no lock or NVML sample. */
    g_current_ctx = CTX;
    fn = NULL;
    g_kernel_get_calls = g_nvml_calls = 0;
    g_lock_free_in_call = -1;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT - 72 * MIB &&
          g_kernel_get_calls == 1 && g_nvml_calls == 0 &&
          g_lock_free_in_call == 1 && device_lock_free(),
          "A resident fast path missed: ret %d nvml %d lock_free %d",
          ret, g_nvml_calls, g_lock_free_in_call);
    CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
          g_lazy_loaded_mask == 0, "get-function failure-growth unload failed");
  }

  for (int k = 0; k < (int)ENTRY_COUNT; k++) {
    lazy_entry_t kind = (lazy_entry_t)k;
    const char *name = lazy_entry_name(kind);
    CUlibrary library = NULL;
    CUkernel kernel = NULL;
    lazy_entry_out_t o;
    CUresult ret;

    /* First call in a cold context fails after full growth: cost is learned,
     * cold B is refused tightly, then A and B both succeed after room returns. */
    state(64 * MIB, 0);
    g_lazy_takes = 128 * MIB;
    lazy_fixture(&library, &kernel, code);
    g_current_ctx = CTX;
    g_driver_ret = CUDA_ERROR_NOT_FOUND;
    g_lazy_take_on_failure = 1;
    lazy_entry_arm(&o);
    int before_calls = lazy_entry_calls(kind);
    g_nvml_calls = g_kernel_get_calls = 0;
    g_lock_free_in_call = -1;
    ret = call_lazy_entry(kind, library, kernel, &o);
    CHECK(ret == CUDA_ERROR_NOT_FOUND && lazy_entry_outputs_armed(kind, &o) &&
          lazy_entry_calls(kind) == before_calls + 1 && g_used == 192 * MIB &&
          g_nvml_calls == 2 && g_lock_free_in_call == 0 && device_lock_free(),
          "%s: growth on failure did not learn cost: ret %d used %llu nvml %d",
          name, ret, g_used / MIB, g_nvml_calls);

    g_driver_ret = CUDA_SUCCESS;
    g_lazy_take_on_failure = 0;
    /* A stayed unmarked after its failure and is admitted normally. */
    CUfunction fn = NULL;
    g_kernel_get_calls = g_nvml_calls = 0;
    g_lock_free_in_call = -1;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == 192 * MIB &&
          g_kernel_get_calls == 1 && g_nvml_calls == 3 &&
          g_lock_free_in_call == 0 && device_lock_free(),
          "%s: failed call marked A resident: ret %d nvml %d lock_free %d",
          name, ret, g_nvml_calls, g_lock_free_in_call);

    g_current_ctx = CTX_B;
    g_used = LIMIT - 64 * MIB;
    lazy_entry_arm(&o);
    before_calls = lazy_entry_calls(kind);
    g_nvml_calls = g_kernel_get_calls = 0;
    ret = call_lazy_entry(kind, library, kernel, &o);
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && lazy_entry_outputs_cleared(kind, &o) &&
          lazy_entry_calls(kind) == before_calls && g_used == LIMIT - 64 * MIB &&
          g_nvml_calls > 0 && device_lock_free(),
          "%s: failed call growth did not guard cold B: ret %d calls %d used %llu",
          name, ret, lazy_entry_calls(kind) - before_calls, g_used / MIB);

    g_used = LIMIT - 200 * MIB;
    lazy_entry_arm(&o);
    g_nvml_calls = g_kernel_get_calls = 0;
    g_lock_free_in_call = -1;
    ret = call_lazy_entry(kind, library, kernel, &o);
    CHECK(ret == CUDA_SUCCESS && lazy_entry_outputs_ok(kind, &o) &&
          lazy_entry_calls(kind) == before_calls + 1 && g_used == LIMIT - 72 * MIB &&
          g_nvml_calls == 3 && g_lock_free_in_call == 0 && device_lock_free(),
          "%s: B retry after failed-call cost: ret %d used %llu nvml %d",
          name, ret, g_used / MIB, g_nvml_calls);

    /* A is resident after its successful call: no lock or NVML sample. */
    g_current_ctx = CTX;
    fn = NULL;
    g_kernel_get_calls = g_nvml_calls = 0;
    g_lock_free_in_call = -1;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT - 72 * MIB &&
          g_kernel_get_calls == 1 && g_nvml_calls == 0 &&
          g_lock_free_in_call == 1 && device_lock_free(),
          "%s: A resident fast path missed: ret %d nvml %d lock_free %d",
          name, ret, g_nvml_calls, g_lock_free_in_call);
    g_current_ctx = CTX;
    CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
          g_lazy_loaded_mask == 0, "%s: failure-growth unload failed", name);

    /* Known-cost failure growth also leaves B unmarked: a later tight call is
     * refused conservatively until room reaches the learned cost again. */
    state(64 * MIB, 0);
    g_lazy_takes = 128 * MIB;
    lazy_fixture(&library, &kernel, code);
    g_current_ctx = CTX;
    lazy_entry_arm(&o);
    ret = call_lazy_entry(kind, library, kernel, &o);
    CHECK(ret == CUDA_SUCCESS && lazy_entry_outputs_ok(kind, &o) &&
          g_used == 192 * MIB, "%s: known-cost fixture failed: ret %d used %llu",
          name, ret, g_used / MIB);

    g_current_ctx = CTX_B;
    g_used = LIMIT - 200 * MIB;
    g_driver_ret = CUDA_ERROR_INVALID_VALUE;
    g_lazy_take_on_failure = 1;
    lazy_entry_arm(&o);
    before_calls = lazy_entry_calls(kind);
    g_nvml_calls = g_kernel_get_calls = 0;
    g_lock_free_in_call = -1;
    ret = call_lazy_entry(kind, library, kernel, &o);
    CHECK(ret == CUDA_ERROR_INVALID_VALUE && lazy_entry_outputs_armed(kind, &o) &&
          lazy_entry_calls(kind) == before_calls + 1 && g_used == LIMIT - 72 * MIB &&
          g_nvml_calls == 3 && g_lock_free_in_call == 0 && device_lock_free(),
          "%s: known-cost failure growth: ret %d outputs armed %d used %llu nvml %d",
          name, ret, lazy_entry_outputs_armed(kind, &o), g_used / MIB, g_nvml_calls);

    g_driver_ret = CUDA_SUCCESS;
    g_lazy_take_on_failure = 0;
    g_used = LIMIT - 64 * MIB;
    lazy_entry_arm(&o);
    before_calls = lazy_entry_calls(kind);
    g_nvml_calls = 0;
    ret = call_lazy_entry(kind, library, kernel, &o);
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && lazy_entry_outputs_cleared(kind, &o) &&
          lazy_entry_calls(kind) == before_calls && g_used == LIMIT - 64 * MIB &&
          g_nvml_calls > 0 && device_lock_free(),
          "%s: failed call marked B resident: ret %d calls %d used %llu",
          name, ret, lazy_entry_calls(kind) - before_calls, g_used / MIB);

    g_used = LIMIT - 200 * MIB;
    lazy_entry_arm(&o);
    g_nvml_calls = g_kernel_get_calls = 0;
    g_lock_free_in_call = -1;
    ret = call_lazy_entry(kind, library, kernel, &o);
    CHECK(ret == CUDA_SUCCESS && lazy_entry_outputs_ok(kind, &o) &&
          lazy_entry_calls(kind) == before_calls + 1 && g_used == LIMIT - 200 * MIB &&
          g_nvml_calls == 3 && g_lock_free_in_call == 0 && device_lock_free(),
          "%s: B retry after known-cost failure: ret %d used %llu nvml %d",
          name, ret, g_used / MIB, g_nvml_calls);

    fn = NULL;
    g_kernel_get_calls = g_nvml_calls = 0;
    g_lock_free_in_call = -1;
    ret = cuKernelGetFunction(&fn, kernel);
    CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_used == LIMIT - 200 * MIB &&
          g_kernel_get_calls == 1 && g_nvml_calls == 0 &&
          g_lock_free_in_call == 1 && device_lock_free(),
          "%s: B retry was not marked resident: ret %d nvml %d lock_free %d",
          name, ret, g_nvml_calls, g_lock_free_in_call);

    g_current_ctx = CTX;
    CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
          g_lazy_loaded_mask == 0, "%s: known-cost failure unload failed", name);
  }
}

static void driver_delayed_nvml(void) {
  CUcontext ctx = NULL;
  CUresult ret;
  size_t visible = 0xdead;

  /* Growth the driver hides from NVML at the post-call check is not refused:
   * the container is still under the limit as far as the sample shows. */
  state(LIMIT - 64 * MIB, 65 * MIB);
  g_nvml_delay = 1;
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  CHECK(ret == CUDA_SUCCESS && ctx == CTX && g_undone == 0,
        "delayed context growth: ret %d ctx %p undone %d", ret, (void *)ctx, g_undone);
  CHECK(g_used == LIMIT + MIB && g_nvml_pending == 65 * MIB,
        "delayed context growth accounting: used %llu pending %llu",
        g_used / MIB, g_nvml_pending / MIB);
  CHECK(get_used_gpu_memory_by_host_index(0, &visible) == 0 &&
        visible == LIMIT - 64 * MIB && device_lock_free(),
        "delayed context growth visible: %zu nvml calls %d", visible, g_nvml_calls);

  /* Once NVML catches up, a zero-growth call over the limit is left alone,
   * while a later call that grows over the limit is refused and undone. */
  g_nvml_delay = 0;
  g_nvml_pending = 0;
  g_takes = 0;
  ctx = NULL;
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  CHECK(ret == CUDA_SUCCESS && ctx == CTX && g_undone == 0,
        "zero-growth call after delayed report: ret %d ctx %p undone %d",
        ret, (void *)ctx, g_undone);
  visible = 0xdead;
  CHECK(get_used_gpu_memory_by_host_index(0, &visible) == 0 &&
        visible == LIMIT + MIB, "caught-up usage: %zu", visible);
  g_takes = 8 * MIB;
  ctx = NULL;
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ctx == NULL && g_undone == 1 &&
        g_used == LIMIT + MIB && g_nvml_pending == 0 && device_lock_free(),
        "growth after delayed report: ret %d ctx %p undone %d used %llu pending %llu",
        ret, (void *)ctx, g_undone, g_used / MIB, g_nvml_pending / MIB);

  /* The same lag on a context limit raise. NVML still reports the old stack
   * figure at the check; lowering the limit later gives the memory back. */
  state(LIMIT - 2 * MIB, 0);
  g_stack = 1024;
  g_nvml_delay = 1;
  ret = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 64 * 1024);
  CHECK(ret == CUDA_SUCCESS && g_stack == 64 * 1024 && g_sets == 1,
        "delayed stack raise: ret %d stack %zu sets %d", ret, g_stack, g_sets);
  CHECK(g_used == LIMIT + 61 * MIB && g_nvml_pending == 63 * MIB,
        "delayed stack accounting: used %llu pending %llu",
        g_used / MIB, g_nvml_pending / MIB);
  visible = 0xdead;
  CHECK(get_used_gpu_memory_by_host_index(0, &visible) == 0 &&
        visible == LIMIT - 2 * MIB, "delayed stack visible: %zu", visible);
  g_nvml_delay = 0;
  g_nvml_pending = 0;
  ret = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 1024);
  CHECK(ret == CUDA_SUCCESS && g_stack == 1024 && g_sets == 2 &&
        g_used == LIMIT - 2 * MIB && g_nvml_pending == 0 && device_lock_free(),
        "stack lower after delayed report: ret %d stack %zu sets %d used %llu pending %llu",
        ret, g_stack, g_sets, g_used / MIB, g_nvml_pending / MIB);
}

static void lock_open_failure(void) {
  char path[PATH_MAX];
  CUcontext ctx = NULL;
  CUdeviceptr ptr = 0;
  CUresult ret;

  snprintf(path, sizeof(path), LOCK_FILE_FORMAT, session_path(SESSION_LOCK_DIR), 0);
  CHECK(session_mkdir_p(session_path(SESSION_LOCK_DIR)) == 0, "create lock directory: %s", strerror(errno));
  CHECK(unlink(path) == 0 || errno == ENOENT, "clear %s: %s", path, strerror(errno));
  CHECK(mkdir(path, 0755) == 0, "block %s: %s", path, strerror(errno));

  /* The lock file cannot be opened. The growth decision still runs, just
   * without serialization, and refuses the over-limit context. */
  state(LIMIT - 64 * MIB, 65 * MIB);
  g_lock_probe_may_fail = 1;
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ctx == NULL && g_undone == 1 &&
        g_used == LIMIT - 64 * MIB,
        "growth with unusable lock file: ret %d ctx %p undone %d used %llu",
        ret, (void *)ctx, g_undone, g_used / MIB);
  CHECK(g_lock_free_in_call == -1, "driver call saw a free lock path: %d", g_lock_free_in_call);

  state(LIMIT - 64 * MIB, 8 * MIB);
  g_lock_probe_may_fail = 1;
  CUmodule module = NULL;
  ret = cuModuleLoadData(&module, "image");
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !module && g_undone == 1 && g_used == LIMIT - 64 * MIB,
        "unverified module load retained after lock failure: %d", ret);

  /* A budget refusal on the allocation path also proceeds without the lock. */
  state(LIMIT - 64 * MIB, 0);
  g_lock_probe_may_fail = 1;
  ptr = 0;
  ret = cuMemAlloc_v2(&ptr, LIMIT);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ptr == 0 && g_used == LIMIT - 64 * MIB,
        "allocation with unusable lock file: ret %d ptr %p used %llu",
        ret, (void *)ptr, g_used / MIB);

  CHECK(rmdir(path) == 0, "unblock %s: %s", path, strerror(errno));
  g_lock_probe_may_fail = 0;
  CHECK(device_lock_free(), "device lock left held after unusable lock file");
}

static void driver_nvml_failures(void) {
  CUcontext ctx = NULL;
  size_t visible;
  CUresult ret;

  /* A failed pre-sample leaves g->used at 0. An already over-limit call that
   * takes no measured memory is then attributed growth and refused. */
  state(LIMIT + 2 * MIB, 0);
  g_nvml_compute_fail_mask = 1u << 0;   /* pre-sample only */
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ctx == NULL && g_undone == 1 &&
        g_used == LIMIT + 2 * MIB && g_nvml_failures == 1 &&
        g_nvml_compute_seq == 3 && device_lock_free(),
        "pre-sample failure false growth: ret %d ctx %p undone %d used %llu seq %u fails %d",
        ret, (void *)ctx, g_undone, g_used / MIB, g_nvml_compute_seq, g_nvml_failures);

  /* A failed comparison sample reports zero, which is not growth: the
   * over-limit call is left in place. */
  state(LIMIT - 64 * MIB, 65 * MIB);
  g_nvml_compute_fail_mask = 1u << 2;   /* comparison sample only */
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  CHECK(ret == CUDA_SUCCESS && ctx == CTX && g_undone == 0 &&
        g_used == LIMIT + MIB && g_nvml_failures == 1 &&
        g_nvml_compute_seq == 3 && device_lock_free(),
        "post-sample failure fail-open: ret %d ctx %p undone %d used %llu seq %u fails %d",
        ret, (void *)ctx, g_undone, g_used / MIB, g_nvml_compute_seq, g_nvml_failures);

  /* A failed prepare sample also stops the growth check as under-limit. */
  state(LIMIT - 64 * MIB, 65 * MIB);
  g_nvml_compute_fail_mask = 1u << 1;   /* prepare sample only */
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  CHECK(ret == CUDA_SUCCESS && ctx == CTX && g_undone == 0 &&
        g_used == LIMIT + MIB && g_nvml_failures == 1 &&
        g_nvml_compute_seq == 2 && device_lock_free(),
        "prepare-sample failure fail-open: ret %d ctx %p undone %d used %llu seq %u fails %d",
        ret, (void *)ctx, g_undone, g_used / MIB, g_nvml_compute_seq, g_nvml_failures);

  /* Losing the compute list under-counts by that list even when the
   * graphics list still succeeds: prepare sees 32 MiB instead of over limit. */
  state(LIMIT - 64 * MIB, 65 * MIB);
  g_graphics_part = 32 * MIB;
  g_nvml_compute_fail_mask = (1u << 1) | (1u << 2);   /* prepare + direct probe */
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  CHECK(ret == CUDA_SUCCESS && ctx == CTX && g_undone == 0 &&
        g_used == LIMIT + MIB && g_nvml_failures == 1 &&
        g_nvml_compute_seq == 2 && device_lock_free(),
        "compute partial-list failure: ret %d ctx %p undone %d used %llu seq %u fails %d",
        ret, (void *)ctx, g_undone, g_used / MIB, g_nvml_compute_seq, g_nvml_failures);
  visible = 0xdead;
  CHECK(get_used_gpu_memory_by_host_index(0, &visible) == 0 &&
        visible == 32 * MIB && g_nvml_compute_seq == 3 &&
        g_nvml_graphics_seq == 3 && g_nvml_failures == 2,
        "compute-list loss undercount: visible %zu compute seq %u graphics seq %u fails %d",
        visible, g_nvml_compute_seq, g_nvml_graphics_seq, g_nvml_failures);
  g_nvml_compute_fail_mask = 0;
  visible = 0xdead;
  CHECK(get_used_gpu_memory_by_host_index(0, &visible) == 0 && visible == LIMIT + MIB,
        "compute list restored: visible %zu", visible);

  /* Losing the graphics list keeps the compute list but drops that 32 MiB,
   * leaving the over-limit call under the threshold. */
  state(LIMIT - 64 * MIB, 65 * MIB);
  g_graphics_part = 32 * MIB;
  g_nvml_graphics_fail_mask = 1u << 1;   /* prepare sample */
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  CHECK(ret == CUDA_SUCCESS && ctx == CTX && g_undone == 0 &&
        g_used == LIMIT + MIB && g_nvml_failures == 1 &&
        g_nvml_graphics_seq == 2 && g_nvml_compute_seq == 2 && device_lock_free(),
        "graphics partial-list failure: ret %d ctx %p undone %d used %llu gseq %u cseq %u fails %d",
        ret, (void *)ctx, g_undone, g_used / MIB, g_nvml_graphics_seq,
        g_nvml_compute_seq, g_nvml_failures);
  visible = 0xdead;
  CHECK(get_used_gpu_memory_by_host_index(0, &visible) == 0 &&
        visible == LIMIT + MIB && g_nvml_graphics_seq == 3 && g_nvml_failures == 1,
        "graphics-list restored sample: visible %zu gseq %u fails %d",
        visible, g_nvml_graphics_seq, g_nvml_failures);

  /* Handle lookup failure reports -1 with a zero usage, and later sample
   * failures behave the same as list failures. */
  state(LIMIT, 0);
  g_nvml_handle_fail_mask = 1u << 0;
  visible = 0xdead;
  CHECK(get_used_gpu_memory_by_host_index(0, &visible) == -1 && visible == 0 &&
        g_nvml_handle_seq == 1 && g_nvml_compute_seq == 0 && g_nvml_failures == 1,
        "handle lookup failure contract: visible %zu hseq %u cseq %u fails %d",
        visible, g_nvml_handle_seq, g_nvml_compute_seq, g_nvml_failures);

  state(LIMIT + 2 * MIB, 0);
  g_nvml_handle_fail_mask = 1u << 0;
  ctx = NULL;
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ctx == NULL && g_undone == 1 &&
        g_used == LIMIT + 2 * MIB && g_nvml_handle_seq == 3 &&
        g_nvml_compute_seq == 2 && g_nvml_failures == 1 && device_lock_free(),
        "pre-sample handle failure false growth: ret %d ctx %p undone %d used %llu hseq %u cseq %u fails %d",
        ret, (void *)ctx, g_undone, g_used / MIB, g_nvml_handle_seq,
        g_nvml_compute_seq, g_nvml_failures);

  state(LIMIT - 64 * MIB, 65 * MIB);
  g_nvml_handle_fail_mask = 1u << 2;   /* comparison sample */
  ctx = NULL;
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  CHECK(ret == CUDA_SUCCESS && ctx == CTX && g_undone == 0 &&
        g_used == LIMIT + MIB && g_nvml_handle_seq == 3 &&
        g_nvml_compute_seq == 2 && g_nvml_failures == 1 && device_lock_free(),
        "post-sample handle failure fail-open: ret %d ctx %p undone %d used %llu hseq %u cseq %u fails %d",
        ret, (void *)ctx, g_undone, g_used / MIB, g_nvml_handle_seq,
        g_nvml_compute_seq, g_nvml_failures);
}

static void lock_timeout(void) {
  char path[PATH_MAX];
  int fd;
  struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
  struct timespec start, now;
  CUcontext ctx = NULL;
  CUresult ret;
  long elapsed_ms;

  snprintf(path, sizeof(path), LOCK_FILE_FORMAT, session_path(SESSION_LOCK_DIR), 0);
  CHECK(session_mkdir_p(session_path(SESSION_LOCK_DIR)) == 0, "create lock directory: %s", strerror(errno));
  fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  REQUIRE(fd >= 0, "open %s: %s", path, strerror(errno));
  CHECK(fcntl(fd, 37 /* F_OFD_SETLK */, &fl) == 0, "hold %s: %s", path, strerror(errno));

  /* Another open file description holds the device lock. The growth judgment
   * waits for the bounded timeout and then runs unsynchronised. */
  state(LIMIT - 64 * MIB, 65 * MIB);
  clock_gettime(CLOCK_MONOTONIC, &start);
  ret = cuCtxCreate_v2(&ctx, 0, 0);
  clock_gettime(CLOCK_MONOTONIC, &now);
  elapsed_ms = (long)(now.tv_sec - start.tv_sec) * 1000L +
               (long)(now.tv_nsec - start.tv_nsec) / 1000000L;
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ctx == NULL && g_undone == 1 &&
        g_used == LIMIT - 64 * MIB && g_lock_free_in_call == 0,
        "lock timeout growth refusal: ret %d ctx %p undone %d used %llu lock_free %d",
        ret, (void *)ctx, g_undone, g_used / MIB, g_lock_free_in_call);
  CHECK(elapsed_ms >= 9900 && elapsed_ms < 15000, "lock timeout waited %ld ms", elapsed_ms);

  close(fd);
  CHECK(device_lock_free(), "device lock left held after lock timeout");
}

static void graph_stack_lock_failure(void) {
  char path[PATH_MAX];
  CUgraphExec exec = NULL;
  CUresult ret;

  /* Control: with a usable lock, instantiation that grows the stack past the
   * limit is destroyed, the old stack is restored and OOM is returned. */
  state(LIMIT - 10 * MIB, 0);
  g_stack = 1024;
  ret = cuGraphInstantiateWithFlags(&exec, GRAPH, 0);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && exec == NULL &&
        g_graph_instantiated == 1 && g_graph_destroyed == 1 &&
        g_stack == 1024 && g_sets == 1 && g_used == LIMIT - 10 * MIB &&
        g_nvml_calls == 1 && device_lock_free(),
        "graph stack refusal control: ret %d exec %p inst %u destroyed %u stack %zu sets %d used %llu nvml %d",
        ret, (void *)exec, g_graph_instantiated, g_graph_destroyed, g_stack, g_sets,
        g_used / MIB, g_nvml_calls);

  /* With the lock path unusable, graph stack admission is skipped: the
   * driver instantiation succeeds over the limit with no stack restore. */
  snprintf(path, sizeof(path), LOCK_FILE_FORMAT, session_path(SESSION_LOCK_DIR), 0);
  CHECK(session_mkdir_p(session_path(SESSION_LOCK_DIR)) == 0, "create lock directory: %s", strerror(errno));
  CHECK(unlink(path) == 0 || errno == ENOENT, "clear %s: %s", path, strerror(errno));
  CHECK(mkdir(path, 0755) == 0, "block %s: %s", path, strerror(errno));
  state(LIMIT - 10 * MIB, 0);
  g_stack = 1024;
  g_lock_probe_may_fail = 1;
  exec = NULL;
  ret = cuGraphInstantiateWithFlags(&exec, GRAPH, 0);
  CHECK(ret == CUDA_SUCCESS && exec == GRAPH_EXEC &&
        g_graph_instantiated == 1 && g_graph_destroyed == 0 &&
        g_stack == 64 * 1024 && g_used == LIMIT + 53 * MIB &&
        g_nvml_calls == 0 && device_lock_free() == -1,
        "graph stack lock failure: ret %d exec %p inst %u destroyed %u stack %zu used %llu nvml %d",
        ret, (void *)exec, g_graph_instantiated, g_graph_destroyed, g_stack,
        g_used / MIB, g_nvml_calls);

  CHECK(cuGraphExecDestroy(exec) == CUDA_SUCCESS && g_graph_destroyed == 1,
        "graph exec destroy after lock failure");
  CHECK(rmdir(path) == 0, "unblock %s: %s", path, strerror(errno));
  g_lock_probe_may_fail = 0;
  CHECK(device_lock_free(), "device lock left held after graph stack lock failure");
  ret = cuCtxSetLimit(CU_LIMIT_STACK_SIZE, 1024);
  CHECK(ret == CUDA_SUCCESS && g_stack == 1024 && g_used == LIMIT - 10 * MIB,
        "restore after graph stack lock failure: ret %d stack %zu used %llu",
        ret, g_stack, g_used / MIB);
}

static nvmlReturn_t device_usage_stub(nvmlDevice_t dev, nvmlMemory_v2_t *info) {
  CHECK(dev == (nvmlDevice_t)(uintptr_t)1 && info->version == (sizeof(*info) | (2U << 24)),
        "invalid device witness");
  info->total = 4096 * MIB;
  info->used = g_used;
  return NVML_SUCCESS;
}

static void library_ptx_headers(void) {
  const char mixed[] = " \t// .version 1.0\r\n/* **/ /**/.version\t7.0";
  CHECK(library_ptx_prefix(mixed, sizeof(mixed)), "mixed PTX preamble");
  CHECK(library_ptx_prefix(".version 7.0", 9), "plain PTX");
  CHECK(!library_ptx_prefix(".version 7.0", 8), "missing directive delimiter");
  CHECK(!library_ptx_prefix("// .version 7.0", 16384), "line comment only");
  CHECK(!library_ptx_prefix("/* .version 7.0", 16384), "unterminated block");
  CHECK(!library_ptx_prefix("/* */.versionX 7.0", 16384), "wrong directive");
  CHECK(!library_ptx_prefix("x\n.version 7.0", 16384), "unexpected leading token");
  CHECK(!library_ptx_prefix("\177ELF", 16384), "binary input");
  CHECK(!library_ptx_prefix(NULL, 16384), "null input");
  const char short_input[] = {'/', '*', '*'};
  CHECK(!library_ptx_prefix(short_input, sizeof(short_input)), "bounded block");
  CHECK(!library_image_budget((const unsigned char *)mixed, sizeof(mixed), 2 * MIB),
        "PTX must not be interpreted as ELF");
}

static int driver_free_reads, driver_free_fault;

static CUresult driver_free_stub(size_t *available, size_t *total) {
  ++driver_free_reads;
  if (driver_free_fault == -2) return CUDA_ERROR_LAUNCH_FAILED;
  if (driver_free_reads == driver_free_fault) return CUDA_ERROR_UNKNOWN;
  *total = 4096 * MIB;
  *available = *total - g_used;
  return CUDA_SUCCESS;
}

static nvmlReturn_t stale_device_stub(nvmlDevice_t dev, nvmlMemory_v2_t *info) {
  nvmlReturn_t ret = device_usage_stub(dev, info);
  if (driver_free_fault == -1 && g_nvml_pending) g_nvml_pending = 96 * MIB;
  info->used -= g_nvml_pending;
  return ret;
}

static void library_shared_lag(void) {
  void *saved = cuda_library_entry[CUDA_ENTRY_ENUM(cuMemGetInfo_v2)].fn_ptr;
  for (int i = 0; i < 6; ++i) {
    state(64 * MIB, 0);
    g_lazy_takes = 128 * MIB;
    CUlibrary lib;
    CUkernel kernel;
    lazy_fixture(&lib, &kernel, "driver fixture");
    driver_free_reads = 0;
    driver_free_fault = i == 1 ? -1 : i == 2 ? 2 : i == 3 ? 1 : 0;
    CUDA_FAKE(cuMemGetInfo_v2, driver_free_stub);
    NVML_FAKE(nvmlDeviceGetMemoryInfo_v2, stale_device_stub);
    g_nvml_delay = i < 3;
    CUmodule mod = NULL;
    if (i == 5) {
      driver_free_fault = -2;
      g_driver_ret = CUDA_ERROR_ILLEGAL_ADDRESS;
      mod = (CUmodule)0xdead;
      CHECK(cuLibraryGetModule(&mod, lib) == CUDA_ERROR_ILLEGAL_ADDRESS &&
            mod == (CUmodule)0xdead && driver_free_reads == 1 && g_library_get_module_calls == 1 &&
            device_lock_free(), "auxiliary error replaced native error or changed output");
      g_driver_ret = CUDA_SUCCESS;
      driver_free_fault = driver_free_reads = 0;
    }
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && mod == MOD &&
          driver_free_reads == (i == 3 ? 1 : 2) && device_lock_free(), "driver witness %d", i);
    g_nvml_pending = 0;
    g_nvml_delay = 0;
    int reads = driver_free_reads;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && driver_free_reads == reads,
          "resident resampled %d", i);
    g_current_ctx = CTX_B;
    g_used = LIMIT - 64 * MIB;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_ERROR_OUT_OF_MEMORY && !mod &&
          g_used == LIMIT - 64 * MIB && device_lock_free(), "shared lag admission %d", i);
    g_used = i < 3 ? 192 * MIB : LIMIT - 128 * MIB;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && mod == MOD, "shared lag retry %d", i);
    g_current_ctx = CTX_C;
    g_used = LIMIT - 128 * MIB;
    reads = driver_free_reads;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && g_used == LIMIT &&
          driver_free_reads == reads, "measured cost reuse %d", i);
    CHECK(cuLibraryUnload(lib) == CUDA_SUCCESS, "shared lag unload %d", i);
    NVML_FAKE(nvmlDeviceGetMemoryInfo_v2, NULL);
    CUDA_FAKE(cuMemGetInfo_v2, saved);
  }
}

static void library_delayed_nvml(void) {
  const char code[] = "driver fixture";
  CUlibrary library = NULL;
  CUkernel kernel = NULL;
  CUfunction fn = NULL;
  g_library_undo_ret = CUDA_SUCCESS;

  state(64 * MIB, 0);
  g_lazy_takes = 128 * MIB;
  lazy_fixture(&library, &kernel, code);
  NVML_FAKE(nvmlDeviceGetMemoryInfo_v2, device_usage_stub);
  g_nvml_delay = 1;

  /* A materializes through cuLibraryGetGlobal, but NVML has not reported the
   * growth yet. A is still marked resident; the zero sample is not cached. */
  g_current_ctx = CTX;
  CUdeviceptr dptr = (CUdeviceptr)0xdead;
  size_t bytes = 0xdead;
  g_nvml_calls = 0;
  g_lock_free_in_call = -1;
  CUresult ret = cuLibraryGetGlobal(&dptr, &bytes, library, "big");
  CHECK(ret == CUDA_SUCCESS && dptr == 0x1234 && bytes == 128 * MIB &&
        g_used == 192 * MIB && g_nvml_pending == 128 * MIB &&
        g_nvml_calls == 3 && g_lock_free_in_call == 0 && device_lock_free(),
        "delayed NVML materializer: ret %d used %llu pending %llu nvml %d",
        ret, g_used / MIB, g_nvml_pending / MIB, g_nvml_calls);

  g_kernel_get_calls = g_nvml_calls = 0;
  fn = NULL;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_kernel_get_calls == 1 &&
        g_nvml_calls == 0 && g_lock_free_in_call == 1 && g_used == 192 * MIB,
        "tracked materializer did not mark A resident: ret %d nvml %d", ret, g_nvml_calls);

  /* The device grew while the process list stood still. Once the list
   * catches up, B still needs a provisional budget before entering CUDA. */
  g_nvml_pending = 0;
  g_nvml_delay = 0;
  g_current_ctx = CTX_B;
  g_used = LIMIT - 64 * MIB;
  g_kernel_get_calls = g_nvml_calls = 0;
  fn = NULL;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !fn && !g_kernel_get_calls &&
        g_used == LIMIT - 64 * MIB && device_lock_free(), "stale list admitted B");
  g_used = 192 * MIB;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_SUCCESS && fn == FUNCTION && g_kernel_get_calls == 1 &&
        g_used == 320 * MIB && device_lock_free(), "provisional B retry");
  NVML_FAKE(nvmlDeviceGetMemoryInfo_v2, NULL);

  g_current_ctx = CTX_C;
  g_used = LIMIT - 64 * MIB;
  fn = (CUfunction)0xdead;
  g_kernel_get_calls = g_nvml_calls = 0;
  ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && fn == NULL && g_kernel_get_calls == 0 &&
        g_used == LIMIT - 64 * MIB && g_nvml_calls > 0 && device_lock_free(),
        "delayed report cached zero cost: ret %d fn %p calls %d",
        ret, (void *)fn, g_kernel_get_calls);

  g_current_ctx = CTX;
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
        g_lazy_loaded_mask == 0, "delayed unload failed");
}

static void library_materializer_nullable(void) {
  const char code[] = "driver fixture";
  CUlibrary library = NULL;
  CUkernel kernel = NULL;
  int before;
  CUresult ret;
  g_library_undo_ret = CUDA_SUCCESS;
  g_driver_ret = CUDA_SUCCESS;

  /* cuLibraryGetGlobal allows exactly one of dptr and bytes to be NULL.
   * bytes-only still learns growth and a refusal clears only bytes. */
  state(64 * MIB, 0);
  g_lazy_takes = 128 * MIB;
  lazy_fixture(&library, &kernel, code);
  g_current_ctx = CTX;
  size_t bytes = 0xdead;
  before = g_library_get_global_calls;
  g_nvml_calls = 0;
  g_lock_free_in_call = -1;
  ret = cuLibraryGetGlobal(NULL, &bytes, library, "big");
  CHECK(ret == CUDA_SUCCESS && bytes == 128 * MIB && g_used == 192 * MIB &&
        g_library_get_global_calls == before + 1 && g_nvml_calls == 2 &&
        g_lock_free_in_call == 0 && device_lock_free(),
        "global bytes-only success: ret %d bytes %zu used %llu nvml %d",
        ret, bytes, g_used / MIB, g_nvml_calls);
  g_current_ctx = CTX_B;
  g_used = LIMIT - 64 * MIB;
  bytes = 0xdead;
  before = g_library_get_global_calls;
  g_nvml_calls = 0;
  ret = cuLibraryGetGlobal(NULL, &bytes, library, "big");
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && bytes == 0 &&
        g_library_get_global_calls == before && g_used == LIMIT - 64 * MIB &&
        g_nvml_calls > 0 && device_lock_free(),
        "global bytes-only refusal: ret %d bytes %zu calls %d",
        ret, bytes, g_library_get_global_calls - before);
  g_used = LIMIT - 200 * MIB;
  g_driver_ret = CUDA_ERROR_INVALID_VALUE;
  bytes = 0xdead;
  before = g_library_get_global_calls;
  g_nvml_calls = 0;
  g_lock_free_in_call = -1;
  ret = cuLibraryGetGlobal(NULL, &bytes, library, "big");
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && bytes == 0xdead &&
        g_library_get_global_calls == before + 1 && g_used == LIMIT - 200 * MIB &&
        g_nvml_calls == 3 && g_lock_free_in_call == 0 && device_lock_free(),
        "global bytes-only driver failure: ret %d bytes %zu nvml %d",
        ret, bytes, g_nvml_calls);
  g_driver_ret = CUDA_SUCCESS;
  g_current_ctx = CTX;
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
        g_lazy_loaded_mask == 0, "global bytes-only unload failed");

  /* dptr-only succeeds and a refusal clears only dptr. */
  state(64 * MIB, 0);
  g_lazy_takes = 128 * MIB;
  lazy_fixture(&library, &kernel, code);
  g_current_ctx = CTX;
  CUdeviceptr dptr = (CUdeviceptr)0xdead;
  g_nvml_calls = 0;
  g_lock_free_in_call = -1;
  ret = cuLibraryGetGlobal(&dptr, NULL, library, "big");
  CHECK(ret == CUDA_SUCCESS && dptr == 0x1234 && g_used == 192 * MIB &&
        g_nvml_calls == 2 && g_lock_free_in_call == 0 && device_lock_free(),
        "global dptr-only success: ret %d dptr %p nvml %d",
        ret, (void *)dptr, g_nvml_calls);
  g_current_ctx = CTX_B;
  g_used = LIMIT - 64 * MIB;
  dptr = (CUdeviceptr)0xdead;
  before = g_library_get_global_calls;
  g_nvml_calls = 0;
  ret = cuLibraryGetGlobal(&dptr, NULL, library, "big");
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && dptr == 0 &&
        g_library_get_global_calls == before && g_used == LIMIT - 64 * MIB &&
        g_nvml_calls > 0 && device_lock_free(),
        "global dptr-only refusal: ret %d dptr %p calls %d",
        ret, (void *)dptr, g_library_get_global_calls - before);
  g_current_ctx = CTX;
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
        g_lazy_loaded_mask == 0, "global dptr-only unload failed");

  /* Both outputs NULL is invalid: straight to the driver, no admission. */
  state(64 * MIB, 0);
  g_lazy_takes = 128 * MIB;
  lazy_fixture(&library, &kernel, code);
  g_current_ctx = CTX_C;
  g_used = LIMIT - 64 * MIB;
  before = g_library_get_global_calls;
  g_nvml_calls = 0;
  g_lock_free_in_call = -1;
  ret = cuLibraryGetGlobal(NULL, NULL, library, "big");
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && g_library_get_global_calls == before + 1 &&
        g_used == LIMIT - 64 * MIB && g_nvml_calls == 0 &&
        g_lock_free_in_call == -1 && device_lock_free(),
        "global both outputs NULL: ret %d calls %d nvml %d",
        ret, g_library_get_global_calls - before, g_nvml_calls);
  g_current_ctx = CTX;
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
        g_lazy_loaded_mask == 0, "global both NULL unload failed");

  /* cuKernelGetParamInfo requires paramOffset while paramSize may be NULL. */
  state(64 * MIB, 0);
  g_lazy_takes = 128 * MIB;
  lazy_fixture(&library, &kernel, code);
  g_current_ctx = CTX;
  size_t offset = 0xdead;
  before = g_kernel_get_param_calls;
  g_nvml_calls = 0;
  g_lock_free_in_call = -1;
  ret = cuKernelGetParamInfo(kernel, 0, &offset, NULL);
  CHECK(ret == CUDA_SUCCESS && offset == 8 && g_used == 192 * MIB &&
        g_kernel_get_param_calls == before + 1 && g_nvml_calls == 2 &&
        g_lock_free_in_call == 0 && device_lock_free(),
        "param offset-only success: ret %d offset %zu nvml %d",
        ret, offset, g_nvml_calls);
  g_current_ctx = CTX_B;
  g_used = LIMIT - 64 * MIB;
  offset = 0xdead;
  before = g_kernel_get_param_calls;
  g_nvml_calls = 0;
  ret = cuKernelGetParamInfo(kernel, 0, &offset, NULL);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && offset == 0 &&
        g_kernel_get_param_calls == before && g_used == LIMIT - 64 * MIB &&
        g_nvml_calls > 0 && device_lock_free(),
        "param offset-only refusal: ret %d offset %zu calls %d",
        ret, offset, g_kernel_get_param_calls - before);
  g_current_ctx = CTX;
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
        g_lazy_loaded_mask == 0, "param offset-only unload failed");

  /* paramOffset NULL and unknown kernels pass through without admission. */
  state(64 * MIB, 0);
  g_lazy_takes = 128 * MIB;
  lazy_fixture(&library, &kernel, code);
  g_current_ctx = CTX_C;
  g_used = LIMIT - 64 * MIB;
  size_t size = 0xdead;
  before = g_kernel_get_param_calls;
  g_nvml_calls = 0;
  g_lock_free_in_call = -1;
  ret = cuKernelGetParamInfo(kernel, 0, NULL, &size);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && g_kernel_get_param_calls == before + 1 &&
        size == 0xdead && g_used == LIMIT - 64 * MIB && g_nvml_calls == 0 &&
        g_lock_free_in_call == -1 && device_lock_free(),
        "param offset NULL: ret %d calls %d nvml %d",
        ret, g_kernel_get_param_calls - before, g_nvml_calls);
  offset = 0xdead;
  before = g_kernel_get_param_calls;
  int lib_before = g_kernel_get_library_calls;
  ret = cuKernelGetParamInfo((CUkernel)0x999, 0, &offset, NULL);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && g_kernel_get_param_calls == before + 1 &&
        g_kernel_get_library_calls == lib_before + 1 && offset == 0xdead &&
        g_used == LIMIT - 64 * MIB && g_nvml_calls == 0 &&
        g_lock_free_in_call == -1 && device_lock_free(),
        "param unknown kernel: ret %d calls %d owner_queries %d nvml %d",
        ret, g_kernel_get_param_calls - before,
        g_kernel_get_library_calls - lib_before, g_nvml_calls);
  g_current_ctx = CTX;
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
        g_lazy_loaded_mask == 0, "param null unload failed");

  /* cuLibraryGetModule requires both pMod and library: NULLs pass through. */
  state(64 * MIB, 0);
  g_lazy_takes = 128 * MIB;
  lazy_fixture(&library, &kernel, code);
  g_current_ctx = CTX_C;
  g_used = LIMIT - 64 * MIB;
  CUmodule mod = (CUmodule)0xdead;
  before = g_library_get_module_calls;
  g_nvml_calls = 0;
  g_lock_free_in_call = -1;
  ret = cuLibraryGetModule(NULL, library);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && g_library_get_module_calls == before + 1 &&
        g_used == LIMIT - 64 * MIB && g_nvml_calls == 0 &&
        g_lock_free_in_call == -1 && device_lock_free(),
        "module pMod NULL: ret %d calls %d nvml %d",
        ret, g_library_get_module_calls - before, g_nvml_calls);
  ret = cuLibraryGetModule(&mod, NULL);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && g_library_get_module_calls == before + 2 &&
        mod == (CUmodule)0xdead && g_used == LIMIT - 64 * MIB && g_nvml_calls == 0 &&
        g_lock_free_in_call == -1 && device_lock_free(),
        "module library NULL: ret %d calls %d mod %p nvml %d",
        ret, g_library_get_module_calls - before, (void *)mod, g_nvml_calls);
  g_current_ctx = CTX;
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_contexts == 0 &&
        g_lazy_loaded_mask == 0, "module null unload failed");
}

static CUresult drv_ctx_device_explicit(CUdevice *device, CUcontext ctx) {
  if (ctx != CTX_B || g_current_ctx != NULL) return CUDA_ERROR_INVALID_CONTEXT;
  *device = 1;
  return CUDA_SUCCESS;
}

static CUresult drv_ctx_sync_explicit(CUcontext ctx) {
  return ctx == CTX_B && g_current_ctx == NULL ? CUDA_SUCCESS : CUDA_ERROR_INVALID_CONTEXT;
}

static CUresult drv_legacy_destroy(CUcontext ctx) {
  return ctx == CTX_B ? CUDA_ERROR_INVALID_CONTEXT : CUDA_ERROR_INVALID_VALUE;
}

static CUresult drv_legacy_reset(CUdevice dev) {
  return dev == 0 ? CUDA_ERROR_INVALID_CONTEXT : CUDA_ERROR_INVALID_DEVICE;
}

static CUresult drv_legacy_mem_info(unsigned int *free, unsigned int *total) {
  if (!free || !total) return CUDA_ERROR_INVALID_VALUE;
  *free = 80 * MIB;
  *total = 128 * MIB;
  return CUDA_SUCCESS;
}

static CUresult drv_legacy_copy(CUdeviceptr_v1 dst, const void *src, unsigned int bytes) {
  return dst == 73 && src && bytes == 16 ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE;
}

static CUresult drv_modern_copy(CUdeviceptr dst, const void *src, size_t bytes) {
  return dst == (CUdeviceptr)UINT64_C(0x100000049) && src && bytes == 16
      ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE;
}

static nvmlReturn_t legacy_other_device(unsigned int index, nvmlDevice_t *device) {
  if (index != 0) return NVML_ERROR_INVALID_ARGUMENT;
  *device = (nvmlDevice_t)(uintptr_t)2;
  return NVML_SUCCESS;
}

static nvmlReturn_t session_device_uuid(nvmlDevice_t device, char *uuid, unsigned int size) {
  if (device == (nvmlDevice_t)(uintptr_t)1) return fake_uuid(device, uuid, size);
  snprintf(uuid, size, "%s", FAKE_GPU_UUID);
  return NVML_SUCCESS;
}

static nvmlReturn_t unavailable_session_uuid(nvmlDevice_t device, char *uuid, unsigned int size) {
  (void)device; (void)uuid; (void)size;
  return NVML_ERROR_NO_PERMISSION;
}

static int session_native_calls;
static nvmlReturn_t session_native_memory(nvmlDevice_t device, nvmlMemory_t *memory) {
  (void)device;
  session_native_calls++;
  memory->total = 4096 * MIB;
  return NVML_SUCCESS;
}

static nvmlReturn_t session_native_memory_v2(nvmlDevice_t device, nvmlMemory_v2_t *memory) {
  (void)device;
  session_native_calls++;
  memory->total = 4096 * MIB;
  return NVML_SUCCESS;
}

static nvmlReturn_t session_native_mode(nvmlDevice_t device, nvmlComputeMode_t mode) {
  (void)device; (void)mode;
  session_native_calls++;
  return NVML_SUCCESS;
}

static void legacy_nvml_session_index(void) {
  REQUIRE(session_enabled(), "test requires a session");
  /* Both handles report physical index 0, whose cache already names the
   * configured device. Only one of the handles has the configured UUID. */
  NVML_FAKE(nvmlDeviceGetUUID, session_device_uuid);
  NVML_FAKE(nvmlDeviceGetHandleByIndex, legacy_other_device);
  nvmlDevice_t handle = NULL;
  CHECK(nvmlDeviceGetHandleByIndex(0, &handle) == NVML_ERROR_NOT_FOUND && handle == NULL,
        "legacy lookup matched a different GPU through the v2 index cache");
  unsigned int index = 17;
  CHECK(nvmlDeviceGetIndex((nvmlDevice_t)(uintptr_t)2, &index) == NVML_ERROR_NOT_FOUND && index == 17,
        "an unmapped UUID received an index through the v2 cache");
  NVML_FAKE(nvmlDeviceGetHandleByIndex, fake_handle);
  CHECK(nvmlDeviceGetHandleByIndex(0, &handle) == NVML_SUCCESS && handle == (nvmlDevice_t)(uintptr_t)1,
        "matching legacy handle did not resolve");
  CHECK(nvmlDeviceGetIndex(handle, &index) == NVML_SUCCESS && index == 0,
        "matching legacy handle did not round-trip to the session index");
  NVML_FAKE(nvmlDeviceGetMemoryInfo, session_native_memory);
  NVML_FAKE(nvmlDeviceGetMemoryInfo_v2, session_native_memory_v2);
  NVML_FAKE(nvmlDeviceSetComputeMode, session_native_mode);
  nvmlMemory_t memory = {.total = 17};
  nvmlMemory_v2_t memory_v2 = {.total = 23};
  nvmlDevice_t other = (nvmlDevice_t)(uintptr_t)2;
  CHECK(nvmlDeviceGetMemoryInfo(other, &memory) == NVML_ERROR_NOT_FOUND && memory.total == 17,
        "unassigned UUID published physical memory");
  CHECK(nvmlDeviceSetComputeMode(other, NVML_COMPUTEMODE_DEFAULT) == NVML_ERROR_NOT_FOUND,
        "unassigned UUID reached the native setter");
  NVML_FAKE(nvmlDeviceGetUUID, unavailable_session_uuid);
  CHECK(nvmlDeviceGetMemoryInfo(handle, &memory) == NVML_ERROR_NO_PERMISSION && memory.total == 17,
        "failed UUID query published physical memory");
  CHECK(nvmlDeviceGetMemoryInfo_v2(handle, &memory_v2) == NVML_ERROR_NO_PERMISSION && memory_v2.total == 23,
        "failed UUID query published physical memory v2");
  CHECK(nvmlDeviceSetComputeMode(handle, NVML_COMPUTEMODE_DEFAULT) == NVML_ERROR_NO_PERMISSION && session_native_calls == 0,
        "failed UUID query invoked a native operation");
  handle = NULL;
  CHECK(nvmlDeviceGetHandleByIndex(0, &handle) == NVML_ERROR_NO_PERMISSION && handle == NULL,
        "legacy enumeration masked the native UUID error");
  NVML_FAKE(nvmlDeviceGetUUID, fake_uuid);
  handle = (nvmlDevice_t)(uintptr_t)1;
  CHECK(nvmlDeviceGetMemoryInfo(handle, &memory) == NVML_SUCCESS && memory.total == LIMIT,
        "authorized device lost its quota view");
}

static CUresult legacy_alloc(CUdeviceptr_v1 *ptr, unsigned int bytes) {
  if (!ptr || bytes != 4096) return CUDA_ERROR_INVALID_VALUE;
  *ptr = 0x8000;
  return CUDA_SUCCESS;
}

static CUresult legacy_pitch(CUdeviceptr_v1 *ptr, unsigned int *pitch, unsigned int width,
                           unsigned int height, unsigned int element) {
  CUdeviceptr full_ptr;
  size_t full_pitch;
  CUresult ret = drv_alloc_pitch(&full_ptr, &full_pitch, width, height, element);
  if (ret == CUDA_SUCCESS) {
    *ptr = (CUdeviceptr_v1)full_ptr;
    *pitch = (unsigned int)full_pitch;
  }
  return ret;
}

static CUresult legacy_pitch_free(CUdeviceptr_v1 ptr) { return drv_free_pitch(ptr); }
static CUresult legacy_free(CUdeviceptr_v1 ptr) { return ptr == 0x8000 ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE; }
static CUresult modern_free(CUdeviceptr ptr) { return ptr == UINT64_C(0x100008000) ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE; }
static CUresult legacy_total(unsigned int *total, CUdevice dev) {
  if (!total || dev != 0) return CUDA_ERROR_INVALID_VALUE;
  *total = UINT_MAX;
  return CUDA_SUCCESS;
}

static CUresult legacy_array(CUarray *out, const CUDA_ARRAY_DESCRIPTOR_v1 *desc) {
  if (!desc || desc->Width != 1024 || desc->Height != 1024 ||
      desc->Format != CU_AD_FORMAT_UNSIGNED_INT8 || desc->NumChannels != 4) return CUDA_ERROR_INVALID_VALUE;
  *out = (CUarray)0x500;
  return CUDA_SUCCESS;
}

static CUresult legacy_array3d(CUarray *out, const CUDA_ARRAY3D_DESCRIPTOR_v1 *desc) {
  if (!desc || desc->Width != 1024 || desc->Height != 1024 || desc->Depth != 2 ||
      desc->Format != CU_AD_FORMAT_UNSIGNED_INT8 || desc->NumChannels != 4 ||
      desc->Flags != CUDA_ARRAY3D_LAYERED) return CUDA_ERROR_INVALID_VALUE;
  *out = (CUarray)0x500;
  return CUDA_SUCCESS;
}

static void legacy_width_allocations(void) {
  struct { unsigned int value, guard; } ptr = {0, 0xfeedface}, pitch = {0, 0xdecafbad};
  state(16 * MIB, 0);
  CUDA_FAKE(cuMemAlloc, legacy_alloc);
  CHECK(cuMemAlloc(&ptr.value, 4096) == CUDA_SUCCESS && ptr.value == 0x8000 && ptr.guard == 0xfeedface,
        "legacy allocation modified the guard or returned the wrong pointer");
  CUDA_FAKE(cuMemFree, legacy_free);
  CUDA_FAKE(cuMemFree_v2, modern_free);
  CHECK(cuMemFree(ptr.value) == CUDA_SUCCESS && cuMemFree_v2(UINT64_C(0x100008000)) == CUDA_SUCCESS,
        "free called a sibling entry or lost the high address bits");

  CUDA_FAKE(cuMemAllocPitch, legacy_pitch);
  CHECK(cuMemAllocPitch(&ptr.value, &pitch.value, 1, 32768, 4) == CUDA_SUCCESS &&
        ptr.value == 0x8000 && pitch.value == 512 && ptr.guard == 0xfeedface && pitch.guard == 0xdecafbad,
        "legacy pitched allocation did not preserve both output widths");
  CUDA_FAKE(cuMemFree, legacy_pitch_free);
  g_pitch_free_calls = 0;
  g_pitch_free_ret = CUDA_SUCCESS;
  state(LIMIT - 8 * MIB, 16 * MIB);
  unsigned long long before = g_used;
  CHECK(cuMemAllocPitch(&ptr.value, &pitch.value, 1, 32768, 4) == CUDA_ERROR_OUT_OF_MEMORY &&
        ptr.value == 0 && pitch.value == 0 && ptr.guard == 0xfeedface && pitch.guard == 0xdecafbad &&
        g_used == before && g_pitch_free_calls == 1,
        "legacy pitch rollback missed the native free or damaged the outputs");

  CUDA_FAKE(cuDeviceTotalMem, legacy_total);
  g_config.devices[0].memory_oversold = 1;
  g_config.devices[0].total_memory = 8192 * MIB;
  CHECK(cuDeviceTotalMem(&ptr.value, 0) == CUDA_SUCCESS && ptr.value == UINT_MAX && ptr.guard == 0xfeedface,
        "legacy total memory did not saturate at UINT_MAX");
  g_config.devices[0].memory_oversold = 0;
  g_config.devices[0].total_memory = LIMIT;

  CUDA_FAKE(cuArrayCreate, legacy_array);
  CUDA_FAKE(cuArray3DCreate, legacy_array3d);
  CUDA_ARRAY_DESCRIPTOR_v1 desc = {1024, 1024, CU_AD_FORMAT_UNSIGNED_INT8, 4};
  CUDA_ARRAY3D_DESCRIPTOR_v1 desc3 = {1024, 1024, 2, CU_AD_FORMAT_UNSIGNED_INT8, 4, CUDA_ARRAY3D_LAYERED};
  CUarray array = NULL;
  state(LIMIT - 6 * MIB, 0);
  CHECK(cuArrayCreate(&array, &desc) == CUDA_SUCCESS && array == (CUarray)0x500,
        "legacy 2D descriptor did not fit or reach the matching entry");
  array = NULL;
  CHECK(cuArray3DCreate(&array, &desc3) == CUDA_ERROR_OUT_OF_MEMORY && array == NULL,
        "legacy 3D admission did not include depth");
  state(16 * MIB, 0);
  CHECK(cuArray3DCreate(&array, &desc3) == CUDA_SUCCESS && array == (CUarray)0x500,
        "legacy 3D descriptor did not forward depth and flags");
}

static void exact_version_dispatch(void) {
  CHECK(cuCtxDestroy(CTX_B) == CUDA_ERROR_NOT_FOUND, "missing legacy destroy selected v2");
  CHECK(cuDevicePrimaryCtxReset(0) == CUDA_ERROR_NOT_FOUND, "missing legacy reset selected v2");
  CUDA_FAKE(cuCtxDestroy, drv_legacy_destroy);
  CUDA_FAKE(cuDevicePrimaryCtxReset, drv_legacy_reset);
  CHECK(cuCtxDestroy(CTX_B) == CUDA_ERROR_INVALID_CONTEXT, "legacy destroy lost its native error");
  CHECK(cuDevicePrimaryCtxReset(0) == CUDA_ERROR_INVALID_CONTEXT, "legacy reset lost its native error");
  CUDA_FAKE(cuCtxDestroy, NULL);
  CUDA_FAKE(cuDevicePrimaryCtxReset, NULL);

  struct {
    unsigned int free, free_guard, total, total_guard;
  } view = {0, 0xfeedface, 0, 0xdecafbad};
  state(16 * MIB, 0);
  CUDA_FAKE(cuMemGetInfo, drv_legacy_mem_info);
  CHECK(cuMemGetInfo(&view.free, &view.total) == CUDA_SUCCESS &&
        view.free == 112 * MIB && view.total == 128 * MIB &&
        view.free_guard == 0xfeedface && view.total_guard == 0xdecafbad,
        "legacy memory view did not observe the quota with 32-bit writes");
  void *saved_mem_info = cuda_library_entry[CUDA_ENTRY_ENUM(cuMemGetInfo_v2)].fn_ptr;
  CUDA_FAKE(cuMemGetInfo_v2, NULL);
  size_t free = 17, total = 23;
  CHECK(cuMemGetInfo_v2(&free, &total) == CUDA_ERROR_NOT_FOUND && free == 17 && total == 23,
        "missing v2 memory view fell back to a 32-bit driver output");
  CUDA_FAKE(cuMemGetInfo_v2, saved_mem_info);
  CUDA_FAKE(cuMemGetInfo, NULL);

  char source[16] = {0};
  CUDA_FAKE(cuMemcpyHtoD, drv_legacy_copy);
  CUDA_FAKE(cuMemcpyHtoD_v2, drv_modern_copy);
  CHECK(cuMemcpyHtoD(73, source, sizeof(source)) == CUDA_SUCCESS, "legacy copy used the modern entry");
  CHECK(cuMemcpyHtoD_v2(UINT64_C(0x100000049), source, sizeof(source)) == CUDA_SUCCESS,
        "modern copy lost high pointer bits");
  CUDA_FAKE(cuMemcpyHtoD, NULL);
  CHECK(cuMemcpyHtoD(73, source, sizeof(source)) == CUDA_ERROR_NOT_FOUND, "missing legacy copy selected v2");
  CUDA_FAKE(cuMemcpyHtoD_v2, NULL);
}

static void resolver_native_routes(void) {
  void *saved = cuda_library_entry[CUDA_ENTRY_ENUM(cuMemAlloc_v2)].fn_ptr;
  const char *resolved = NULL;
  /* The shared native address still has two separately named exports. */
  CUDA_FAKE(cuMemAlloc, legacy_alloc);
  CUDA_FAKE(cuMemAlloc_v2, legacy_alloc);
  test_build_driver_routes();
  CHECK(lookup_cuda_hook_ptr((void *)legacy_alloc, "cuMemAlloc", &resolved) == (void *)cuMemAlloc &&
        resolved && strcmp(resolved, "cuMemAlloc") == 0,
        "same-address alias did not honor the base export");
  CHECK(lookup_cuda_hook_ptr((void *)legacy_alloc, "cuMemAlloc_v2", &resolved) == (void *)cuMemAlloc_v2 &&
        resolved && strcmp(resolved, "cuMemAlloc_v2") == 0,
        "same-address alias did not honor the explicit version");
  CHECK(lookup_cuda_hook_ptr((void *)legacy_total, "cuMemAlloc", &resolved) == NULL && resolved == NULL &&
        cuda_symbol_needs_exact_route("cuMemAlloc"), "unidentified pointer could use a base-name substitution");
  CUDA_FAKE(cuMemAlloc_v2, NULL);
  test_build_driver_routes();
  CHECK(lookup_cuda_hook_ptr((void *)legacy_alloc, "cuMemAlloc_v2", &resolved) == NULL && resolved == NULL &&
        cuda_symbol_needs_exact_route("cuMemAlloc_v2"), "missing explicit version resolved to its sibling");
  CUDA_FAKE(cuMemAlloc, NULL);
  CUDA_FAKE(cuMemAlloc_v2, saved);
  test_build_driver_routes();
}

static void explicit_context_abi(void) {
  g_current_ctx = NULL;
  CUdevice device = -1;
  CHECK(cuCtxGetDevice_v2(&device, CTX_B) == CUDA_ERROR_NOT_SUPPORTED && device == -1,
        "missing explicit device lookup changed output or fell back to old ABI");
  CHECK(cuCtxSynchronize_v2(CTX_B) == CUDA_ERROR_NOT_SUPPORTED,
        "missing explicit synchronize fell back to old ABI");
  CUDA_FAKE(cuCtxGetDevice_v2, drv_ctx_device_explicit);
  CUDA_FAKE(cuCtxSynchronize_v2, drv_ctx_sync_explicit);
  CHECK(cuCtxGetDevice_v2(&device, CTX_B) == CUDA_SUCCESS && device == 1,
        "explicit device lookup lost the context argument");
  CHECK(cuCtxSynchronize_v2(CTX_B) == CUDA_SUCCESS && g_current_ctx == NULL,
        "explicit synchronize lost the context argument or changed current context");
  CHECK(cuCtxSynchronize_v2(CTX_C) == CUDA_ERROR_INVALID_CONTEXT,
        "explicit synchronize lost the driver error");
  CUDA_FAKE(cuCtxGetDevice_v2, NULL);
  CUDA_FAKE(cuCtxSynchronize_v2, NULL);
  g_current_ctx = CTX;
}

extern int get_core_limit(uint32_t index, int *limit);
extern int get_core_soft_limit(uint32_t index, int *limit);

static void core_limit_env(void) {
  setenv("CUDA_CORE_LIMIT", "30", 1);
  setenv("CUDA_CORE_SOFT_LIMIT", "70", 1);
  setenv("CUDA_CORE_LIMIT_0", "bogus", 1);
  setenv("CUDA_CORE_SOFT_LIMIT_0", "60oops", 1);
  int limit = -1;
  CHECK(get_core_limit(0, &limit) == 0 && limit == 30, "invalid hard override: %d", limit);
  CHECK(get_core_soft_limit(0, &limit) == 0 && limit == 70, "invalid soft override: %d", limit);
  setenv("CUDA_CORE_LIMIT_0", "-1", 1);
  CHECK(get_core_limit(0, &limit) == 0 && limit == 30, "negative hard override: %d", limit);
  setenv("CUDA_CORE_LIMIT_0", "9999999999999999999999", 1);
  CHECK(get_core_limit(0, &limit) == 0 && limit == 30, "overflowing hard override: %d", limit);
  setenv("CUDA_CORE_LIMIT_0", "", 1);
  CHECK(get_core_limit(0, &limit) != 0, "empty hard override should still disable the limit");
  setenv("CUDA_CORE_LIMIT_0", "0", 1);
  CHECK(get_core_limit(0, &limit) == 0 && limit == 0, "explicit zero hard override: %d", limit);
  setenv("CUDA_CORE_SOFT_LIMIT_0", " 45 ", 1);
  CHECK(get_core_soft_limit(0, &limit) == 0 && limit == 45, "valid soft override: %d", limit);
  unsetenv("CUDA_CORE_LIMIT_0");
  unsetenv("CUDA_CORE_SOFT_LIMIT_0");
  unsetenv("CUDA_CORE_LIMIT");
  unsetenv("CUDA_CORE_SOFT_LIMIT");
}

static int g_locality_calls;
static CUmemoryPool const locality_pool = (CUmemoryPool)0x401;
static CUmemoryPool const locality_default_pool = (CUmemoryPool)0x402;
static CUmemoryPool const locality_current_pool = (CUmemoryPool)0x403;
static CUDA_MEM_ALLOC_NODE_PARAMS g_locality_graph_params;

static CUresult drv_locality_count(int *count, CUdevice_attribute attr, CUdevice device) {
  if (device != 0) return CUDA_ERROR_INVALID_DEVICE;
  if (attr != CU_DEVICE_ATTRIBUTE_LOCALITY_DOMAIN_COUNT) return CUDA_ERROR_INVALID_VALUE;
  *count = 2;
  return CUDA_SUCCESS;
}

static CUresult drv_locality_create(CUmemGenericAllocationHandle *handle, size_t bytes,
                                    const CUmemAllocationProp *prop, unsigned long long flags) {
  g_locality_calls++;
  if (prop->location.type != CU_MEM_LOCATION_TYPE_DEVICE_LOCALITY_DOMAIN || flags != 0 ||
      !handle || prop->location.localized.localityDomainId >= 2) return CUDA_ERROR_INVALID_VALUE;
  if (prop->location.localized.deviceId != 0) return CUDA_ERROR_INVALID_DEVICE;
  if (g_driver_ret != CUDA_SUCCESS) return g_driver_ret;
  *handle = 73;
  g_used += bytes;
  return CUDA_SUCCESS;
}

static CUresult drv_locality_release(CUmemGenericAllocationHandle handle) {
  if (handle != 73) return CUDA_ERROR_INVALID_HANDLE;
  g_used -= 64 * MIB;
  return CUDA_SUCCESS;
}

static CUresult drv_locality_pool(CUmemoryPool *pool, const CUmemPoolProps *props) {
  if (props->location.localized.localityDomainId >= 2) return CUDA_ERROR_INVALID_VALUE;
  *pool = locality_pool;
  return CUDA_SUCCESS;
}

static const CUmemPoolProps *replacement_props;

static CUresult drv_locality_destroy(CUmemoryPool pool) {
  if (pool != locality_pool) return CUDA_ERROR_INVALID_HANDLE;
  if (replacement_props) {
    /* Model a create completing after native retirement but before the
     * destroy wrapper resumes. The driver recycles the same handle. */
    CUmemoryPool replacement = NULL;
    CUresult ret = cuMemPoolCreate(&replacement, replacement_props);
    if (ret != CUDA_SUCCESS || replacement != pool) return CUDA_ERROR_UNKNOWN;
  }
  return g_driver_ret;
}

static CUresult drv_locality_pool_alloc(CUdeviceptr *ptr, size_t bytes, CUmemoryPool pool, CUstream stream) {
  (void)bytes;
  (void)stream;
  g_locality_calls++;
  if (pool != locality_pool && pool != locality_default_pool && pool != locality_current_pool)
    return CUDA_ERROR_INVALID_HANDLE;
  if (g_driver_ret != CUDA_SUCCESS) return g_driver_ret;
  *ptr = 73;
  return CUDA_SUCCESS;
}

static CUresult drv_locality_default_pool(CUmemoryPool *pool, CUmemLocation *location, CUmemAllocationType type) {
  if (location->localized.localityDomainId != 1 || type != CU_MEM_ALLOCATION_TYPE_PINNED)
    return CUDA_ERROR_INVALID_VALUE;
  *pool = locality_default_pool;
  return CUDA_SUCCESS;
}

static CUresult drv_locality_current_pool(CUmemoryPool *pool, CUmemLocation *location, CUmemAllocationType type) {
  CUresult ret = drv_locality_default_pool(pool, location, type);
  if (ret == CUDA_SUCCESS) *pool = locality_current_pool;
  return ret;
}

static CUresult drv_locality_graph_add(CUgraphNode *node, CUgraph graph, const CUgraphNode *deps,
                                       size_t dep_count, CUDA_MEM_ALLOC_NODE_PARAMS *params) {
  (void)deps;
  (void)dep_count;
  g_locality_calls++;
  if (graph != GRAPH) return CUDA_ERROR_INVALID_HANDLE;
  if (params->poolProps.location.localized.localityDomainId >= 2) return CUDA_ERROR_INVALID_VALUE;
  *node = GRAPH_NODE;
  params->dptr = 73;
  g_locality_graph_params = *params;
  return CUDA_SUCCESS;
}

static CUresult drv_locality_graph_type(CUgraphNode node, CUgraphNodeType *type) {
  if (node != GRAPH_NODE) return CUDA_ERROR_INVALID_HANDLE;
  *type = CU_GRAPH_NODE_TYPE_MEM_ALLOC;
  return CUDA_SUCCESS;
}

static CUresult drv_locality_graph_params(CUgraphNode node, CUDA_MEM_ALLOC_NODE_PARAMS *params) {
  if (node != GRAPH_NODE) return CUDA_ERROR_INVALID_HANDLE;
  *params = g_locality_graph_params;
  return CUDA_SUCCESS;
}

static CUresult drv_locality_graph_upload(CUgraphExec exec, CUstream stream) {
  (void)stream;
  if (exec != GRAPH_EXEC) return CUDA_ERROR_INVALID_HANDLE;
  g_locality_calls++;
  return CUDA_SUCCESS;
}

static CUresult drv_other_ctx_device(CUdevice *dev) {
  *dev = 1;  /* deliberately not the configured target */
  return CUDA_SUCCESS;
}

static void locality_admission(void) {
  const size_t request = 64 * MIB;
  const size_t tight = LIMIT - request / 2;
  CUmemLocation location = {.type = CU_MEM_LOCATION_TYPE_DEVICE_LOCALITY_DOMAIN,
                            .localized = {.deviceId = 0, .localityDomainId = 1}};
  CUmemAllocationProp prop = {.type = CU_MEM_ALLOCATION_TYPE_PINNED, .location = location};
  state(tight, 0);
  CUDA_FAKE(cuCtxGetDevice, drv_other_ctx_device);
  CUDA_FAKE(cuDeviceGetAttribute, drv_locality_count);
  CUDA_FAKE(cuMemCreate, drv_locality_create);
  CUDA_FAKE(cuMemRelease, drv_locality_release);
  CUmemGenericAllocationHandle handle = 99;
  g_locality_calls = 0;
  CUresult ret = cuMemCreate(&handle, request, &prop, 0);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && handle == 99 && !g_locality_calls && g_used == tight,
        "localized VMM: ret %d, driver calls %d, used %llu", ret, g_locality_calls, g_used);

  state(tight, 0);
  handle = 99;
  prop.location.localized.localityDomainId = 2;
  ret = cuMemCreate(&handle, request, &prop, 0);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && handle == 99 && g_used == tight,
        "invalid locality domain: ret %d", ret);
  prop.location = location;
  prop.location.localized.deviceId = 1;
  ret = cuMemCreate(&handle, request, &prop, 0);
  CHECK(ret == CUDA_ERROR_INVALID_DEVICE && handle == 99 && g_used == tight,
        "invalid locality device: ret %d", ret);
  prop.location = location;
  g_driver_ret = CUDA_ERROR_NOT_SUPPORTED;
  CUDA_FAKE(cuDeviceGetAttribute, NULL);
  ret = cuMemCreate(&handle, request, &prop, 0);
  CHECK(ret == CUDA_ERROR_NOT_SUPPORTED && handle == 99 && g_used == tight,
        "old driver locality rejection: ret %d", ret);
  CUDA_FAKE(cuDeviceGetAttribute, drv_locality_count);
  state(LIMIT - request, 0);
  g_driver_ret = CUDA_ERROR_INVALID_CONTEXT;
  ret = cuMemCreate(&handle, request, &prop, 0);
  CHECK(ret == CUDA_ERROR_INVALID_CONTEXT && handle == 99 && g_used == LIMIT - request,
        "native VMM error on admitted request: ret %d", ret);
  g_driver_ret = CUDA_SUCCESS;
  ret = cuMemCreate(&handle, request, &prop, 0);
  CHECK(ret == CUDA_SUCCESS && handle == 73 && g_used == LIMIT &&
        cuMemRelease(handle) == CUDA_SUCCESS && g_used == LIMIT - request && device_lock_free(),
        "localized VMM retry/release: ret %d", ret);

  state(tight, 0);
  CUDA_FAKE(cuMemPoolCreate, drv_locality_pool);
  CUDA_FAKE(cuMemAllocFromPoolAsync, drv_locality_pool_alloc);
  CUDA_FAKE(cuMemAllocFromPoolAsync_ptsz, drv_locality_pool_alloc);
  CUmemPoolProps pool_props = {.allocType = CU_MEM_ALLOCATION_TYPE_PINNED, .location = location};
  CUmemoryPool pool = NULL;
  REQUIRE(cuMemPoolCreate(&pool, &pool_props) == CUDA_SUCCESS && pool == locality_pool,
          "localized pool creation failed");
  CUdeviceptr ptr = 99;
  g_locality_calls = 0;
  ret = cuMemAllocFromPoolAsync(&ptr, request, pool, NULL);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ptr == 99 && !g_locality_calls,
        "localized explicit pool standard: ret %d, driver calls %d", ret, g_locality_calls);
  ptr = 99;
  g_locality_calls = 0;
  ret = cuMemAllocFromPoolAsync_ptsz(&ptr, request, pool, NULL);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ptr == 99 && !g_locality_calls,
        "localized explicit pool PTSZ: ret %d, driver calls %d", ret, g_locality_calls);
  g_used = LIMIT - request;
  g_driver_ret = CUDA_ERROR_INVALID_CONTEXT;
  ret = cuMemAllocFromPoolAsync(&ptr, request, pool, NULL);
  CHECK(ret == CUDA_ERROR_INVALID_CONTEXT && ptr == 99 && device_lock_free(), "localized pool native error: %d", ret);
  g_driver_ret = CUDA_SUCCESS;
  g_locality_calls = 0;
  CHECK(cuMemAllocFromPoolAsync(&ptr, request, pool, NULL) == CUDA_SUCCESS && ptr == 73 &&
        g_locality_calls == 1 && device_lock_free(), "localized explicit pool retry failed");
  g_used = tight;

  CUDA_FAKE(cuMemPoolDestroy, drv_locality_destroy);
  g_driver_ret = CUDA_ERROR_INVALID_HANDLE;
  CHECK(cuMemPoolDestroy(pool) == CUDA_ERROR_INVALID_HANDLE, "pool destroy error lost");
  g_driver_ret = CUDA_SUCCESS;
  g_locality_calls = 0;
  ptr = 99;
  ret = cuMemAllocFromPoolAsync(&ptr, request, pool, NULL);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ptr == 99 && !g_locality_calls,
        "failed destroy lost the original device mapping: %d", ret);
  replacement_props = &pool_props;
  REQUIRE(cuMemPoolDestroy(pool) == CUDA_SUCCESS, "overlapping pool replacement failed");
  replacement_props = NULL;
  ret = cuMemAllocFromPoolAsync_ptsz(&ptr, request, pool, NULL);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ptr == 99 && !g_locality_calls,
        "late destroy removed the replacement pool mapping: %d", ret);
  REQUIRE(cuMemPoolDestroy(pool) == CUDA_SUCCESS, "replacement destroy failed");
  /* An untracked handle falls back to the current (unlimited) device.
   * The fake driver rejects this retired handle; stale admission must not. */
  g_driver_ret = CUDA_ERROR_INVALID_HANDLE;
  g_locality_calls = 0;
  ret = cuMemAllocFromPoolAsync(&ptr, request, pool, NULL);
  CHECK(ret == CUDA_ERROR_INVALID_HANDLE && g_locality_calls == 1,
        "successful destroy retained a stale device mapping: %d", ret);
  g_driver_ret = CUDA_SUCCESS;
  g_locality_calls = 0;

  CUDA_FAKE(cuMemGetDefaultMemPool, drv_locality_default_pool);
  CUDA_FAKE(cuMemGetMemPool, drv_locality_current_pool);
  REQUIRE(cuMemGetDefaultMemPool(&pool, &location, pool_props.allocType) == CUDA_SUCCESS &&
          pool == locality_default_pool, "localized default pool lookup failed");
  ptr = 99;
  g_locality_calls = 0;
  ret = cuMemAllocFromPoolAsync(&ptr, request, pool, NULL);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ptr == 99 && !g_locality_calls, "localized default pool admission: %d", ret);
  REQUIRE(cuMemGetMemPool(&pool, &location, pool_props.allocType) == CUDA_SUCCESS &&
          pool == locality_current_pool, "localized current pool lookup failed");
  ret = cuMemAllocFromPoolAsync_ptsz(&ptr, request, pool, NULL);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && ptr == 99 && !g_locality_calls, "localized current pool admission: %d", ret);

  CUDA_FAKE(cuGraphAddMemAllocNode, drv_locality_graph_add);
  CUDA_MEM_ALLOC_NODE_PARAMS params = {.poolProps = pool_props, .bytesize = request, .dptr = 99};
  CUgraphNode node = NULL;
  g_locality_calls = 0;
  ret = cuGraphAddMemAllocNode(&node, GRAPH, NULL, 0, &params);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !node && params.dptr == 99 && !g_locality_calls,
        "localized Graph node admission: ret %d, driver calls %d", ret, g_locality_calls);
  params.poolProps.location.localized.localityDomainId = 2;
  ret = cuGraphAddMemAllocNode(&node, GRAPH, NULL, 0, &params);
  CHECK(ret == CUDA_ERROR_INVALID_VALUE && g_used == tight, "invalid Graph locality: ret %d", ret);

  state(LIMIT - request, 0);
  params.poolProps.location = location;
  REQUIRE(cuGraphAddMemAllocNode(&node, GRAPH, NULL, 0, &params) == CUDA_SUCCESS &&
          node == GRAPH_NODE && params.dptr == 73, "localized Graph node retry failed");
  CUDA_FAKE(cuGraphNodeGetType, drv_locality_graph_type);
  CUDA_FAKE(cuGraphMemAllocNodeGetParams, drv_locality_graph_params);
  CUDA_FAKE(cuGraphUpload, drv_locality_graph_upload);
  CUgraphExec exec = NULL;
  REQUIRE(cuGraphInstantiateWithFlags(&exec, GRAPH, 0) == CUDA_SUCCESS && exec == GRAPH_EXEC,
          "localized Graph instantiation failed");
  state(tight, 0);
  g_locality_calls = 0;
  ret = cuGraphUpload(exec, NULL);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !g_locality_calls && g_used == tight && device_lock_free(),
        "localized Graph upload admission: ret %d, driver calls %d", ret, g_locality_calls);
  state(LIMIT - request, 0);
  g_locality_calls = 0;
  CHECK(cuGraphUpload(exec, NULL) == CUDA_SUCCESS && g_locality_calls == 1 &&
        cuGraphExecDestroy(exec) == CUDA_SUCCESS, "localized Graph upload retry failed");
  CUDA_FAKE(cuCtxGetDevice, drv_ctx_device);
}

CUresult cuCtxDetach(CUcontext ctx);
CUresult cuStreamDestroy_v2(CUstream stream);
CUresult cuMemAllocAsync(CUdeviceptr *ptr, size_t size, CUstream stream);
static cuuint64_t reuse_id;
static int reuse_fail, reuse_replace, reuse_finish;

static CUresult reuse_info(CUstream stream, CUstreamCaptureStatus *status, cuuint64_t *id,
                           CUgraph *graph, const CUgraphNode **deps, size_t *count) {
  (void)deps; (void)count;
  drv_launch_capture_status(stream, status);
  *id = reuse_id;
  *graph = GRAPH;
  return CUDA_SUCCESS;
}

static CUresult reuse_end(CUstream stream, CUgraph *graph) {
  if (reuse_fail) return CUDA_ERROR_INVALID_VALUE;
  CUresult ret = drv_launch_capture_end(stream, graph);
  if (reuse_replace) {
    /* The driver has finished but the old wrapper has not yet retired its charges. */
    reuse_id++;
    CUresult begin;
    start_launch_capture(&begin);
    CHECK(begin == CUDA_SUCCESS, "replacement capture failed");
    malloc_gpu_virt_memory_captured(reuse_finish ? 0x17003 : 0x17002, 2 * MIB, GRAPH, reuse_id, 0, UINT64_MAX);
  }
  return ret;
}

static CUresult reuse_destroy(CUstream stream) {
  CUgraph graph;
  return reuse_end(stream, &graph);
}

static CUresult reuse_alloc(CUdeviceptr *ptr, size_t size, CUstream stream) {
  (void)size;
  *ptr = 0x17003;
  CUgraph graph;
  CUresult ret = reuse_finish ? cuStreamDestroy_v2(stream) : cuStreamEndCapture(stream, &graph);
  CHECK(ret == (reuse_fail ? CUDA_ERROR_INVALID_VALUE : CUDA_SUCCESS), "unexpected teardown %d", ret);
  return CUDA_SUCCESS;
}

static CUresult reuse_graph_destroy(CUgraph graph) {
  malloc_gpu_virt_memory_captured(0x17004, 2 * MIB, graph, ++reuse_id, 0, UINT64_MAX);
  return CUDA_SUCCESS;
}

CUresult cuGraphDestroy(CUgraph graph);
static void capture_interleaving(void) {
  state(0, 0);
  g_launch_capture_started = g_launch_capture_invalidated = 0;
  CUDA_FAKE(cuStreamIsCapturing, drv_launch_capture_status);
  CUDA_FAKE(cuStreamGetCaptureInfo_v2, reuse_info);
  CUDA_FAKE(cuStreamBeginCaptureToGraph, drv_launch_capture_begin);
  CUDA_FAKE(cuStreamEndCapture, reuse_end);
  CUDA_FAKE(cuStreamDestroy_v2, reuse_destroy);
  CUDA_FAKE(cuMemAllocAsync, reuse_alloc);
  size_t base = get_captured_gpu_virt_memory(0);
  CUDA_FAKE(cuGraphDestroy, reuse_graph_destroy);
  malloc_gpu_virt_memory_captured(0x17001, MIB, GRAPH, ++reuse_id, 0, UINT64_MAX);
  CHECK(cuGraphDestroy(GRAPH) == CUDA_SUCCESS && get_captured_gpu_virt_memory(0) == base + 2 * MIB,
        "graph destruction removed the replacement generation");
  free_gpu_virt_memory_by_graph(GRAPH, UINT64_MAX);
  for (reuse_finish = 0; reuse_finish <= 1; ++reuse_finish) {
    for (int fail = 0; fail <= 1; ++fail) {
      CUresult begin;
      reuse_id++;
      start_launch_capture(&begin);
      CHECK(begin == CUDA_SUCCESS, "initial capture failed");
      malloc_gpu_virt_memory_captured(0x17001, MIB, GRAPH, reuse_id, 0, UINT64_MAX);
      reuse_fail = fail;
      reuse_replace = !fail;
      CUdeviceptr ptr = 0;
      CHECK(cuMemAllocAsync(&ptr, 3 * MIB, launch_capture_stream) == CUDA_SUCCESS && ptr == 0x17003,
            "interleaved allocation failed");
      CHECK(get_captured_gpu_virt_memory(0) == base + (fail ? 4 : 2) * MIB,
            "destroy=%d fail=%d incorrect capture charge %zu", reuse_finish, fail,
            get_captured_gpu_virt_memory(0) - base);
      reuse_fail = reuse_replace = 0;
      CHECK(cuStreamDestroy_v2(launch_capture_stream) == CUDA_SUCCESS &&
            get_captured_gpu_virt_memory(0) == base, "replacement registry or charges lost");
      free_gpu_virt_memory_by_graph(GRAPH, UINT64_MAX);
    }
  }
}

static int trim_fault, trim_calls, trim_allocs;
static CUstreamCaptureMode trim_mode;

static CUresult trim_exchange(CUstreamCaptureMode *mode) {
  if (trim_fault == 1) return CUDA_ERROR_NOT_SUPPORTED;
  CUstreamCaptureMode saved = trim_mode;
  trim_mode = *mode;
  *mode = saved;
  return CUDA_SUCCESS;
}

static CUresult trim_driver(CUdevice dev) {
  trim_calls++;
  if (trim_fault == 2) return CUDA_ERROR_UNKNOWN;
  if (trim_fault == 3) { g_pool = 0; return CUDA_SUCCESS; }
  return drv_graph_trim(dev);
}

static CUresult trim_attr(CUdevice dev, CUgraphMem_attribute attr, void *value) {
  if (trim_fault == 4 && trim_calls) return CUDA_ERROR_UNKNOWN;
  return drv_graph_attr(dev, attr, value);
}

static CUresult trim_alloc(CUdeviceptr *ptr, size_t bytes, CUstream stream) {
  (void)bytes; (void)stream;
  trim_allocs++;
  *ptr = 0x17009;
  return CUDA_SUCCESS;
}

static void *trim_attempt(void *arg) {
  CUdeviceptr ptr;
  *(CUresult *)arg = cuMemAllocAsync(&ptr, 64 * MIB, NULL);
  return NULL;
}

static void capture_trim_faults(void) {
  state(0, 0);
  CUDA_FAKE(cuStreamIsCapturing, drv_launch_capture_status);
  CUDA_FAKE(cuStreamGetCaptureInfo_v2, reuse_info);
  CUDA_FAKE(cuStreamBeginCaptureToGraph, drv_launch_capture_begin);
  CUDA_FAKE(cuStreamEndCapture, drv_launch_capture_end);
  CUDA_FAKE(cuThreadExchangeStreamCaptureMode, trim_exchange);
  CUDA_FAKE(cuDeviceGetGraphMemAttribute, trim_attr);
  CUDA_FAKE(cuDeviceGraphMemTrim, trim_driver);
  CUDA_FAKE(cuMemAllocAsync, trim_alloc);
  CUresult begin;
  start_launch_capture(&begin);
  REQUIRE(begin == CUDA_SUCCESS, "trim capture failed");
  for (trim_fault = 6; trim_fault >= 0; trim_fault--) {
    state(LIMIT - 16 * MIB, 0);
    g_pool = 96 * MIB;
    if (trim_fault == 5) g_nvml_compute_fail_mask = 2;
    trim_calls = trim_allocs = 0;
    trim_mode = trim_fault == 6 ? CU_STREAM_CAPTURE_MODE_THREAD_LOCAL : CU_STREAM_CAPTURE_MODE_RELAXED;
    CUstreamCaptureMode saved = trim_mode;
    CUresult result = CUDA_ERROR_UNKNOWN;
    pthread_t worker;
    REQUIRE(pthread_create(&worker, NULL, trim_attempt, &result) == 0, "trim worker");
    REQUIRE(pthread_join(worker, NULL) == 0, "join trim worker");
    CHECK(result == (trim_fault ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS) &&
          trim_calls == (trim_fault != 1 && trim_fault != 6) && trim_allocs == !trim_fault &&
          trim_mode == saved && device_lock_free() && (trim_fault != 5 || g_nvml_failures == 1),
          "trim fault=%d result=%d calls=%d allocs=%d failures=%d", trim_fault, result,
          trim_calls, trim_allocs, g_nvml_failures);
  }
  CUgraph graph;
  CHECK(cuStreamEndCapture(launch_capture_stream, &graph) == CUDA_SUCCESS, "trim capture end");
}

/* Exercise the public async allocation path with independent pool and NVML
 * readings. A successful trim is irreversible even when the resample fails. */
static int reclaim_pool_token, reclaim_calls, reclaim_allocs, reclaim_reads, reclaim_fail_read;
static uint64_t reclaim_reserved, reclaim_drop, reclaim_visible;
static int reclaim_trim_error;

static CUresult reclaim_current(CUmemoryPool *pool, CUdevice device) {
  (void)device;
  *pool = (CUmemoryPool)&reclaim_pool_token;
  return CUDA_SUCCESS;
}

static CUresult reclaim_attr(CUmemoryPool pool, CUmemPool_attribute attr, void *value) {
  if (pool != (CUmemoryPool)&reclaim_pool_token || ++reclaim_reads == reclaim_fail_read)
    return CUDA_ERROR_INVALID_VALUE;
  if (attr == CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT) *(uint64_t *)value = reclaim_reserved;
  else if (attr == CU_MEMPOOL_ATTR_USED_MEM_CURRENT) *(uint64_t *)value = 0;
  else return CUDA_ERROR_INVALID_VALUE;
  return CUDA_SUCCESS;
}

static CUresult reclaim_trim(CUmemoryPool pool, size_t keep) {
  ++reclaim_calls;
  if (pool != (CUmemoryPool)&reclaim_pool_token || keep || reclaim_trim_error)
    return CUDA_ERROR_INVALID_VALUE;
  reclaim_reserved -= reclaim_drop;
  g_used -= reclaim_visible;
  return CUDA_SUCCESS;
}

static CUresult reclaim_alloc(CUdeviceptr *ptr, size_t bytes, CUstream stream) {
  (void)stream;
  ++reclaim_allocs;
  *ptr = 0x18001;
  g_used += bytes;
  return CUDA_SUCCESS;
}

static void async_reclaim_faults(void) {
  static const struct {
    const char *name;
    unsigned drop, visible;
    int fail_read, trim_error, missing, admitted;
  } cases[] = {
    {"missing resample", 96, 96, 0, 0, 1, 0},
    {"delayed resample", 96, 0, 0, 0, 0, 0},
    {"partial visibility", 96, 32, 0, 0, 0, 0},
    {"unrelated release", 32, 96, 0, 0, 0, 0},
    {"no pool change", 0, 96, 0, 0, 0, 0},
    {"reserved unavailable", 96, 96, 1, 0, 0, 0},
    {"used unavailable", 96, 96, 2, 0, 0, 0},
    {"post-trim unavailable", 96, 96, 3, 0, 0, 0},
    {"trim failed", 96, 96, 0, 1, 0, 0},
    {"exact shortfall", 48, 48, 0, 0, 0, 1},
    {"full release", 96, 96, 0, 0, 0, 1},
  };
  CUDA_FAKE(cuDeviceGetMemPool, reclaim_current);
  CUDA_FAKE(cuMemPoolGetAttribute, reclaim_attr);
  CUDA_FAKE(cuMemPoolTrimTo, reclaim_trim);
  CUDA_FAKE(cuMemAllocAsync, reclaim_alloc);
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    state(LIMIT - 16 * MIB, 0);
    g_pool = 0;
    reclaim_reserved = 96 * MIB;
    reclaim_drop = cases[i].drop * MIB;
    reclaim_visible = cases[i].visible * MIB;
    reclaim_fail_read = cases[i].fail_read;
    reclaim_trim_error = cases[i].trim_error;
    reclaim_calls = reclaim_allocs = reclaim_reads = 0;
    if (cases[i].missing) g_nvml_compute_fail_mask = 2;
    CUdeviceptr ptr = 0;
    CUresult result = cuMemAllocAsync(&ptr, 64 * MIB, NULL);
    int trims = reclaim_fail_read == 1 || reclaim_fail_read == 2 ? 0 : 1;
    CHECK(result == (cases[i].admitted ? CUDA_SUCCESS : CUDA_ERROR_OUT_OF_MEMORY) &&
          reclaim_calls == trims && reclaim_allocs == cases[i].admitted && device_lock_free() &&
          (!cases[i].missing || g_nvml_failures == 1),
          "async reclaim %s result=%d trims=%d allocs=%d failures=%d", cases[i].name,
          result, reclaim_calls, reclaim_allocs, g_nvml_failures);
    if (cases[i].missing) {
      g_nvml_compute_fail_mask = 0;
      result = cuMemAllocAsync(&ptr, 64 * MIB, NULL);
      CHECK(result == CUDA_SUCCESS && reclaim_calls == 1 && reclaim_allocs == 1 &&
            device_lock_free(), "async reclaim retry must not trim again: %d", result);
      result = cuMemAllocAsync(&ptr, 64 * MIB, NULL);
      CHECK(result == CUDA_ERROR_OUT_OF_MEMORY && reclaim_allocs == 1 && reclaim_calls == 1 &&
            device_lock_free(), "async reclaim credit must not be reused: %d", result);
    }
  }
}

enum pool_overlap { TRIM_FULL, TRIM_PART, DESTROY_POOL, TRIM_UNKNOWN, TRIM_ACTIVE, TRIM_FAILED, TRIM_PEER };
static enum pool_overlap overlap;
static CUresult overlapping_release(CUmodule *mod, CUlibrary lib) {
  CUresult ret = drv_library_get_module(mod, lib);
  g_used -= 64 * MIB;
  return ret;
}

static CUresult overlap_trim(CUmemoryPool pool, size_t keep) {
  CHECK(keep == 17 && pool == locality_pool, "trim dispatch");
  if (overlap == TRIM_ACTIVE) {
    /* Both sample boundaries fall inside this native trim. The completion
     * counter alone is unchanged for the entire learning interval. */
    CUmodule mod = NULL;
    CUDA_FAKE(cuLibraryGetModule, overlapping_release);
    CHECK(cuLibraryGetModule(&mod, LIBRARY) == CUDA_SUCCESS && mod && device_lock_free(),
          "materialization inside active trim");
    return CUDA_SUCCESS;
  }
  if (overlap == TRIM_FAILED) return CUDA_ERROR_INVALID_VALUE;
  if (overlap != TRIM_PEER) g_used -= (overlap == TRIM_PART ? 32 : 64) * MIB;
  return CUDA_SUCCESS;
}

static CUresult overlap_module(CUmodule *mod, CUlibrary lib) {
  CUresult ret = drv_library_get_module(mod, lib);
  if (overlap == DESTROY_POOL) {
    CHECK(cuMemPoolDestroy(locality_pool) == CUDA_SUCCESS, "destroy during first use");
    g_used -= 64 * MIB;
  } else {
    CHECK(cuMemPoolTrimTo(locality_pool, 17) ==
          (overlap == TRIM_FAILED ? CUDA_ERROR_INVALID_VALUE : CUDA_SUCCESS), "trim status");
  }
  return ret;
}

enum free_case { FREE_LEGACY, FREE_WIDE, FREE_ACTIVE, FREE_FAILED };
static enum free_case free_overlap;

static CUresult overlap_free_v1(CUdeviceptr_v1 ptr) {
  CHECK(ptr == 0x1234 && free_overlap == FREE_LEGACY, "legacy free dispatch");
  g_used -= 64 * MIB;
  return CUDA_SUCCESS;
}

static CUresult overlap_free_v2(CUdeviceptr ptr) {
  CHECK(ptr == UINT64_C(0x100001234) && free_overlap != FREE_LEGACY, "wide free dispatch");
  if (free_overlap == FREE_FAILED) return CUDA_ERROR_INVALID_VALUE;
  if (free_overlap == FREE_ACTIVE) {
    CUmodule mod = NULL;
    CUDA_FAKE(cuLibraryGetModule, overlapping_release);
    CHECK(cuLibraryGetModule(&mod, LIBRARY) == CUDA_SUCCESS && mod && device_lock_free(),
          "materialization inside active free");
  } else {
    g_used -= 32 * MIB;
  }
  return CUDA_SUCCESS;
}

static CUresult module_with_free(CUmodule *mod, CUlibrary lib) {
  CUresult ret = drv_library_get_module(mod, lib);
  CUresult released = free_overlap == FREE_LEGACY ? cuMemFree(0x1234) :
                      cuMemFree_v2(UINT64_C(0x100001234));
  CHECK(released == (free_overlap == FREE_FAILED ? CUDA_ERROR_INVALID_VALUE : CUDA_SUCCESS),
        "free status %d", released);
  return ret;
}

static void library_free_overlap(void) {
  void *legacy = (void *)cuda_library_entry[CUDA_ENTRY_ENUM(cuMemFree)].fn_ptr;
  void *wide = (void *)cuda_library_entry[CUDA_ENTRY_ENUM(cuMemFree_v2)].fn_ptr;
  CUDA_FAKE(cuMemFree, overlap_free_v1);
  CUDA_FAKE(cuMemFree_v2, overlap_free_v2);
  for (free_overlap = FREE_LEGACY; free_overlap <= FREE_FAILED; ++free_overlap) {
    state(96 * MIB, 0);
    g_lazy_takes = 64 * MIB;
    CUlibrary lib;
    CUkernel kernel;
    lazy_fixture(&lib, &kernel, "driver fixture");
    CUmodule mod = NULL;
    if (free_overlap == FREE_ACTIVE) {
      CHECK(cuMemFree_v2(UINT64_C(0x100001234)) == CUDA_SUCCESS, "active free status");
    } else {
      CUDA_FAKE(cuLibraryGetModule, module_with_free);
      CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && mod && device_lock_free(),
            "first use with free %d", free_overlap);
    }
    CUDA_FAKE(cuLibraryGetModule, drv_library_get_module);
    g_current_ctx = CTX_B;
    g_used = LIMIT - 48 * MIB;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_ERROR_OUT_OF_MEMORY && !mod &&
          g_library_get_module_calls == 1 && g_lazy_contexts == 1 && device_lock_free(),
          "free %d hid first growth", free_overlap);
    g_used = free_overlap == FREE_FAILED ? LIMIT - 64 * MIB : 128 * MIB;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && mod && g_lazy_contexts == 2,
          "free %d retry", free_overlap);
    g_current_ctx = CTX_C;
    g_used = LIMIT - 64 * MIB;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && g_used == LIMIT && device_lock_free(),
          "free %d relearn", free_overlap);
    CHECK(cuLibraryUnload(lib) == CUDA_SUCCESS, "free overlap cleanup");
  }
  CUDA_FAKE(cuMemFree, legacy);
  CUDA_FAKE(cuMemFree_v2, wide);
}

static int async_sync_submit, async_sync_error;
static int async_destroy_case;
static CUresult async_detach_stub(CUcontext ctx) {
  return ctx == CTX ? CUDA_SUCCESS : CUDA_ERROR_INVALID_CONTEXT;
}

static CUresult async_get_id_stub(CUcontext ctx, unsigned long long *id) {
  CHECK(ctx == CTX, "detached context");
  *id = 1;
  return async_destroy_case == 34 ? CUDA_ERROR_CONTEXT_IS_DESTROYED : CUDA_SUCCESS;
}

static CUresult async_free_stub(CUdeviceptr ptr, CUstream stream) {
  if (async_destroy_case == 34 || async_destroy_case == 35)
    CHECK(cuCtxDetach(CTX) == CUDA_SUCCESS, "detach during free");
  if (async_destroy_case == 28)
    CHECK(cuStreamDestroy_v2(stream) == CUDA_SUCCESS, "destroy during free");
  if (async_destroy_case >= 29 && async_destroy_case <= 31) {
    g_ctx_destroy_ret = async_destroy_case == 30 ? CUDA_ERROR_UNKNOWN : CUDA_SUCCESS;
    CHECK(cuCtxDestroy_v2(async_destroy_case == 31 ? CTX_B : CTX) == g_ctx_destroy_ret,
          "destroy context during free");
    g_ctx_destroy_ret = CUDA_SUCCESS;
    g_current_ctx = CTX;
  }
  return ptr ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE;
}

static CUresult async_stream_sync(CUstream stream) {
  if (async_sync_submit) {
    async_sync_submit = 0;
    CHECK(cuMemFreeAsync(1234, stream) == CUDA_SUCCESS, "submit during sync");
  }
  return async_sync_error ? CUDA_ERROR_INVALID_HANDLE : CUDA_SUCCESS;
}

static CUresult async_ctx_sync(void) { return CUDA_SUCCESS; }
static CUresult async_ctx_sync_v2(CUcontext ctx) { return ctx ? CUDA_SUCCESS : CUDA_ERROR_INVALID_CONTEXT; }
static CUresult async_stream_ctx(CUstream stream, CUcontext *ctx) {
  (void)stream;
  *ctx = CTX;
  return CUDA_SUCCESS;
}

static CUresult async_stream_destroy(CUstream stream) {
  if (async_destroy_case == 32)
    CHECK(cuMemFreeAsync(1234, stream) == CUDA_SUCCESS, "free during stream destruction");
  return stream ? CUDA_SUCCESS : CUDA_ERROR_INVALID_HANDLE;
}

static CUresult async_ctx_recycle(CUcontext ctx) {
  CHECK(ctx == CTX, "recycle context");
  CHECK(cuMemFreeAsync(1234, (CUstream)0x345) == CUDA_SUCCESS, "new generation free");
  return CUDA_SUCCESS;
}

static CUresult query_result;
static CUresult async_query(CUstream stream) {
  if (query_result != CUDA_SUCCESS) return query_result;
  return async_stream_sync(stream);
}

static CUresult async_query_ptsz(CUstream stream) {
  CHECK(!stream, "unexpected per-thread query stream");
  return CUDA_SUCCESS;
}

static int event_race;
static CUresult event_create_stub(CUevent *out, unsigned flags) {
  (void)flags;
  *out = (CUevent)0x456;
  return CUDA_SUCCESS;
}

static CUresult event_import_stub(CUevent *out, CUipcEventHandle handle) {
  (void)handle;
  return event_create_stub(out, 0);
}

static CUresult event_record_stub(CUevent event, CUstream stream) {
  (void)stream;
  if (event_race == 1) {
    event_race = 0;
    CHECK(cuEventRecord(event, (CUstream)0x678) == CUDA_SUCCESS, "overlapping record");
  }
  return query_result;
}

static CUresult event_flags_stub(CUevent event, CUstream stream, unsigned flags) {
  CHECK(!flags, "event record flags");
  return event_record_stub(event, stream);
}

static CUresult event_wait_stub(CUevent event) {
  if (event_race == 2) {
    event_race = 0;
    CHECK(cuEventRecord(event, (CUstream)0x678) == CUDA_SUCCESS, "record during query");
  }
  return query_result;
}

static int late_sync_case;
static CUresult late_pool_release(CUmodule *mod, CUlibrary lib) {
  CUresult ret = drv_library_get_module(mod, lib);
  CUresult sync;
  switch (late_sync_case) {
    case 36: sync = cuCtxSynchronize(); break;
    case 37: sync = cuCtxSynchronize_v2(CTX); break;
    case 38: sync = cuStreamSynchronize(NULL); break;
    case 39: sync = cuStreamSynchronize_ptsz(NULL); break;
    default: sync = cuEventSynchronize((CUevent)0x456); break;
  }
  CHECK(sync == CUDA_SUCCESS, "late pool sync %d", late_sync_case);
  g_used -= 32 * MIB;
  return ret;
}

static void library_async_overlap(void) {
  CUDA_FAKE(cuIpcOpenEventHandle, event_import_stub);
  CUDA_FAKE(cuEventCreate, event_create_stub);
  CUDA_FAKE(cuEventRecord, event_record_stub);
  CUDA_FAKE(cuEventRecord_ptsz, event_record_stub);
  CUDA_FAKE(cuEventRecordWithFlags, event_flags_stub);
  CUDA_FAKE(cuEventRecordWithFlags_ptsz, event_flags_stub);
  CUDA_FAKE(cuEventDestroy_v2, event_wait_stub);
  CUDA_FAKE(cuEventDestroy, event_wait_stub);
  CUDA_FAKE(cuEventQuery, event_wait_stub);
  CUDA_FAKE(cuEventSynchronize, event_wait_stub);
  CUDA_FAKE(cuStreamQuery, async_query);
  CUDA_FAKE(cuStreamQuery_ptsz, async_query_ptsz);
  CUDA_FAKE(cuStreamDestroy_v2, async_stream_destroy);
  CUDA_FAKE(cuMemFreeAsync, async_free_stub);
  CUDA_FAKE(cuMemFreeAsync_ptsz, async_free_stub);
  CUDA_FAKE(cuStreamSynchronize, async_stream_sync);
  CUDA_FAKE(cuStreamSynchronize_ptsz, async_stream_sync);
  CUDA_FAKE(cuCtxSynchronize, async_ctx_sync);
  CUDA_FAKE(cuCtxSynchronize_v2, async_ctx_sync_v2);
  CUDA_FAKE(cuStreamGetCtx, async_stream_ctx);
  for (int i = 0; i < 41; ++i) {
    state(96 * MIB, 0);
    g_lazy_takes = 64 * MIB;
    CUlibrary lib;
    CUkernel kernel;
    lazy_fixture(&lib, &kernel, "driver fixture");
    CUstream stream = (i == 0 || i == 10 || i == 11 || i == 17 || i == 18) ? NULL : (CUstream)0x345;
    async_destroy_case = i;
    CUresult ret;
    if (i == 34 || i == 35) {
      CUDA_FAKE(cuCtxDetach, async_detach_stub);
      CUDA_FAKE(cuCtxGetId, async_get_id_stub);
      ret = cuMemFreeAsync_ptsz(1234, NULL);
      CUDA_FAKE(cuCtxDetach, NULL);
      CUDA_FAKE(cuCtxGetId, NULL);
    } else if (i == 32) ret = cuStreamDestroy_v2(stream);
    else if (i == 33) {
      CUDA_FAKE(cuCtxDestroy_v2, async_ctx_recycle);
      ret = cuCtxDestroy_v2(CTX);
      CUDA_FAKE(cuCtxDestroy_v2, drv_ctx_destroy);
    } else ret = !stream ? cuMemFreeAsync_ptsz(1234, NULL) : cuMemFreeAsync(i == 7 ? 0 : 1234, stream);
    async_destroy_case = 0;
    if (i == 28 || i == 32)
      CHECK(cuStreamQuery(stream) == CUDA_SUCCESS, "query recycled stream %d", i);
    CHECK(ret == (i == 7 ? CUDA_ERROR_INVALID_VALUE : CUDA_SUCCESS), "async submit %d", i);
    if (i == 0) CHECK(cuStreamSynchronize(NULL) == CUDA_SUCCESS, "legacy sync");
    if (i == 1) CHECK(cuCtxSynchronize_v2(CTX_B) == CUDA_SUCCESS, "wrong context");
    if (i == 2) {
      async_sync_error = 1;
      CHECK(cuStreamSynchronize(stream) == CUDA_ERROR_INVALID_HANDLE, "failed sync");
      async_sync_error = 0;
    }
    if (i == 3) {
      async_sync_submit = 1;
      CHECK(cuStreamSynchronize(stream) == CUDA_SUCCESS, "sync snapshot");
    }
    if (i == 4) CHECK(cuCtxSynchronize() == CUDA_SUCCESS, "owner context sync");
    if (i == 5) CHECK(cuCtxSynchronize_v2(CTX) == CUDA_SUCCESS, "explicit owner sync");
    if (i == 6) CHECK(cuStreamSynchronize_ptsz(stream) == CUDA_SUCCESS, "named stream sync");
    if (i == 8) {
      CHECK(cuStreamDestroy_v2(stream) == CUDA_SUCCESS, "pending stream destruction");
      CHECK(cuStreamSynchronize(stream) == CUDA_SUCCESS, "recycled stream sync");
    }
    if (i == 9) CHECK(cuStreamQuery(stream) == CUDA_SUCCESS, "named stream query");
    if (i == 10) CHECK(cuStreamQuery_ptsz(NULL) == CUDA_SUCCESS, "per-thread query");
    if (i == 11) CHECK(cuStreamQuery(NULL) == CUDA_SUCCESS, "legacy query");
    if (i == 12 || i == 13) {
      query_result = i == 12 ? CUDA_ERROR_NOT_READY : CUDA_ERROR_INVALID_HANDLE;
      CHECK(cuStreamQuery(stream) == query_result, "query status %d", i);
      query_result = CUDA_SUCCESS;
    }
    if (i == 14) {
      async_sync_submit = 1;
      CHECK(cuStreamQuery(stream) == CUDA_SUCCESS && !async_sync_submit, "query snapshot");
    }
    if (i >= 15 && i < 28) {
      CUevent event = NULL;
      CHECK(cuEventCreate(&event, i == 26 ? CU_EVENT_INTERPROCESS | CU_EVENT_DISABLE_TIMING : 0)
            == CUDA_SUCCESS, "event create %d", i);
      if (i == 27) {
        CUipcEventHandle handle = {0};
        CHECK(cuIpcOpenEventHandle(&event, handle) == CUDA_SUCCESS, "import reused event");
      }
      if (i == 19) event_race = 1;
      if (i == 24) query_result = CUDA_ERROR_INVALID_HANDLE;
      CUresult recorded = i == 16 ? cuEventRecordWithFlags(event, stream, 0) :
                          i == 17 ? cuEventRecord_ptsz(event, stream) :
                          i == 18 ? cuEventRecordWithFlags_ptsz(event, stream, 0) :
                                    cuEventRecord(event, stream);
      CHECK(recorded == query_result, "event record %d", i);
      query_result = CUDA_SUCCESS;
      if (i == 20) event_race = 2;
      if (i == 21) CHECK(cuMemFreeAsync(1234, stream) == CUDA_SUCCESS, "later free");
      if (i == 22) query_result = CUDA_ERROR_NOT_READY;
      if (i == 23) {
        CHECK(cuEventDestroy(event) == CUDA_SUCCESS, "destroy old event");
        CHECK(cuEventCreate(&event, 0) == CUDA_SUCCESS, "reuse event");
      }
      if (i == 25) CHECK(cuEventRecord(event, (CUstream)0x678) == CUDA_SUCCESS, "re-record");
      CUresult waited = i == 16 ? cuEventSynchronize(event) : cuEventQuery(event);
      CHECK(waited == query_result && !event_race, "event completion %d", i);
      query_result = CUDA_SUCCESS;
      CHECK(cuEventDestroy_v2(event) == CUDA_SUCCESS, "event destroy %d", i);
    }
    CUmodule mod = NULL;
    int pending = i < 4 || i == 8 || (i >= 11 && i <= 14) || (i >= 19 && i != 29 && i != 34);
    if (pending) CUDA_FAKE(cuLibraryGetModule, overlapping_release);
    if (i >= 36) {
      CHECK(cuCtxSynchronize() == CUDA_SUCCESS, "pool release completed %d", i);
      late_sync_case = i;
      CUDA_FAKE(cuLibraryGetModule, late_pool_release);
    }
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && mod && device_lock_free(), "async first %d", i);
    CUDA_FAKE(cuLibraryGetModule, drv_library_get_module);
    if (i < 4) CHECK(cuStreamSynchronize_ptsz(stream) == CUDA_SUCCESS, "finish async %d", i);
    if (i == 8) CHECK(cuCtxSynchronize() == CUDA_SUCCESS, "retired stream completion");
    if (i >= 9) CHECK(cuCtxSynchronize() == CUDA_SUCCESS, "query cleanup %d", i);
    g_current_ctx = CTX_B;
    g_used = LIMIT - 48 * MIB;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_ERROR_OUT_OF_MEMORY && !mod &&
          g_library_get_module_calls == 1 && device_lock_free(), "delayed release %d hid cost", i);
    g_used = pending ? 128 * MIB : LIMIT - 64 * MIB;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && mod && device_lock_free(), "async retry %d", i);
    g_current_ctx = CTX_C;
    g_used = LIMIT - 64 * MIB;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && g_used == LIMIT, "async relearn %d", i);
    CHECK(cuLibraryUnload(lib) == CUDA_SUCCESS, "async cleanup");
  }
  CUDA_FAKE(cuStreamGetCtx, NULL);
  CUDA_FAKE(cuCtxSynchronize_v2, NULL);
}

static void library_pool_overlap(void) {
  CUDA_FAKE(cuMemPoolTrimTo, overlap_trim);
  CUDA_FAKE(cuMemPoolCreate, drv_locality_pool);
  CUDA_FAKE(cuMemPoolDestroy, drv_locality_destroy);
  for (overlap = TRIM_FULL; overlap <= TRIM_PEER; ++overlap) {
    state(96 * MIB, 0);
    g_lazy_takes = 64 * MIB;
    CUlibrary lib;
    CUkernel kernel;
    lazy_fixture(&lib, &kernel, "driver fixture");
    CUmemPoolProps props = {.allocType = CU_MEM_ALLOCATION_TYPE_PINNED};
    props.location.type = CU_MEM_LOCATION_TYPE_DEVICE;
    props.location.id = overlap == TRIM_PEER;
    CUmemoryPool pool = NULL;
    if (overlap != TRIM_UNKNOWN)
      CHECK(cuMemPoolCreate(&pool, &props) == CUDA_SUCCESS && pool == locality_pool, "pool setup");
    CUDA_FAKE(cuLibraryGetModule, overlap_module);
    CUmodule mod = NULL;
    if (overlap == TRIM_ACTIVE) {
      CHECK(cuMemPoolTrimTo(pool, 17) == CUDA_SUCCESS, "active trim status");
    } else {
      CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && mod && device_lock_free(),
            "overlap first use %d", overlap);
    }
    CUDA_FAKE(cuLibraryGetModule, drv_library_get_module);
    g_current_ctx = CTX_B;
    g_used = LIMIT - 48 * MIB;
    CUresult ret = cuLibraryGetModule(&mod, lib);
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !mod && g_library_get_module_calls == 1 &&
          g_lazy_contexts == 1 && device_lock_free(), "overlap %d underestimated: %d", overlap, ret);
    g_used = overlap >= TRIM_FAILED ? LIMIT - 64 * MIB : 128 * MIB;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && mod && g_lazy_contexts == 2 &&
          device_lock_free(), "overlap %d retry", overlap);
    g_current_ctx = CTX_C;
    g_used = LIMIT - 64 * MIB;
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && g_used == LIMIT,
          "overlap %d relearn", overlap);
    CHECK(cuLibraryUnload(lib) == CUDA_SUCCESS, "overlap unload");
    if (pool && overlap != DESTROY_POOL) CHECK(cuMemPoolDestroy(pool) == CUDA_SUCCESS, "pool cleanup");
  }
}

static void library_lock_recovery(void) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), LOCK_FILE_FORMAT, session_path(SESSION_LOCK_DIR), 0);
  state(64 * MIB, 0);
  g_lazy_takes = 128 * MIB;
  CUlibrary library;
  CUkernel kernel;
  lazy_fixture(&library, &kernel, "driver fixture");
  g_current_ctx = CTX;
  REQUIRE(unlink(path) == 0 || errno == ENOENT, "clear library lock");
  REQUIRE(!mkdir(path, 0755), "block library lock");
  g_lock_probe_may_fail = 1;
  for (int i = 0; i < (int)ENTRY_COUNT; ++i) {
    lazy_entry_out_t out;
    lazy_entry_arm(&out);
    CUresult ret = call_lazy_entry(i, library, kernel, &out);
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && lazy_entry_outputs_cleared(i, &out) &&
          !lazy_entry_calls(i) && !g_lazy_loaded_mask,
          "%s proceeded without the library lock: %d", lazy_entry_name(i), ret);
  }
  CUfunction fn = (CUfunction)0xdead;
  CUresult ret = cuKernelGetFunction(&fn, kernel);
  CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !fn && !g_kernel_get_calls && !g_lazy_loaded_mask,
        "function proceeded without the library lock: %d", ret);
  REQUIRE(!rmdir(path), "restore library lock");
  g_lock_probe_may_fail = 0;
  CHECK(cuKernelGetFunction(&fn, kernel) == CUDA_SUCCESS && fn == FUNCTION &&
        g_used == 192 * MIB && device_lock_free(), "library lock recovery failed");
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_used == 64 * MIB, "library lock cleanup");
}

static void library_partial_samples(void) {
  for (int graphics = 0; graphics <= 1; ++graphics) {
    for (unsigned mask = 1; mask <= 2; ++mask) {
      state(256 * MIB, 0);
      g_lazy_takes = 128 * MIB;
      CUlibrary library;
      CUkernel kernel;
      lazy_fixture(&library, &kernel, "driver fixture");
      g_current_ctx = CTX;
      g_nvml_compute_seq = g_nvml_graphics_seq = 0;
      if (graphics) {
        g_graphics_part = LIMIT;
        g_nvml_graphics_fail_mask = mask;
      } else {
        g_nvml_compute_fail_mask = mask;
      }
      CUmodule mod = NULL;
      CUresult ret = cuLibraryGetModule(&mod, library);
      CHECK(ret == CUDA_SUCCESS && mod == MOD && g_nvml_failures == 1 &&
            g_nvml_compute_seq == 3 && device_lock_free(),
            "partial library sample graphics=%d mask=%u ret=%d samples=%d",
            graphics, mask, ret, g_nvml_compute_seq);
      g_nvml_compute_fail_mask = g_nvml_graphics_fail_mask = 0;
      g_graphics_part = 0;
      g_current_ctx = CTX_B;
      g_used = LIMIT - 64 * MIB;
      ret = cuLibraryGetModule(&mod, library);
      CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !mod && g_lazy_contexts == 1 &&
            g_used == LIMIT - 64 * MIB && device_lock_free(), "lost library cost: %d", ret);
      g_used = LIMIT - 160 * MIB;
      g_nvml_compute_seq = 0;
      g_nvml_compute_fail_mask = 3;
      ret = cuLibraryGetModule(&mod, library);
      CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !mod && g_lazy_contexts == 1 &&
            g_nvml_compute_seq == 2 && device_lock_free(), "unverified library admission: %d", ret);
      g_nvml_compute_fail_mask = 0;
      CHECK(cuLibraryGetModule(&mod, library) == CUDA_SUCCESS && mod == MOD &&
            g_lazy_contexts == 2 && g_used == LIMIT - 32 * MIB && device_lock_free(),
            "inflated library cost graphics=%d mask=%u", graphics, mask);
      CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && !g_lazy_loaded_mask,
            "partial library sample cleanup");
    }
  }
}

/* There is no prior cost to check. A failed baseline must not turn a
 * successful driver call into a permanently unmeasured first use. */
static void library_cold_sample_recovery(void) {
  for (int fault = 0; fault < 4; ++fault) {
    state(64 * MIB, 0);
    g_lazy_takes = 128 * MIB;
    CUlibrary library;
    CUkernel kernel;
    lazy_fixture(&library, &kernel, "driver fixture");
    g_current_ctx = CTX;
    g_nvml_compute_seq = g_nvml_graphics_seq = g_nvml_handle_seq = 0;
    if (fault == 0) g_nvml_compute_fail_mask = 3;
    if (fault == 1) g_nvml_graphics_fail_mask = 3;
    if (fault == 2) g_nvml_handle_fail_mask = 3;
    if (fault == 3) {
      g_nvml_compute_fail_mask = 1;
      g_nvml_graphics_fail_mask = 2;
    }
    CUdeviceptr ptr = 1;
    size_t bytes = 1;
    CUresult ret = cuLibraryGetGlobal(&ptr, &bytes, library, "big");
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !ptr && !bytes && !g_library_get_global_calls &&
          g_nvml_failures == 2 && !g_lazy_loaded_mask && g_used == 64 * MIB && device_lock_free(),
          "cold sample fault=%d ret=%d calls=%d failures=%d", fault, ret,
          g_library_get_global_calls, g_nvml_failures);
    g_nvml_compute_fail_mask = g_nvml_graphics_fail_mask = g_nvml_handle_fail_mask = 0;
    ret = cuLibraryGetGlobal(&ptr, &bytes, library, "big");
    CHECK(ret == CUDA_SUCCESS && ptr == 0x1234 && bytes == 128 * MIB &&
          g_library_get_global_calls == 1 && g_used == 192 * MIB && device_lock_free(),
          "cold sample retry fault=%d ret=%d", fault, ret);
    g_current_ctx = CTX_B;
    g_used = LIMIT - 64 * MIB;
    ret = cuLibraryGetGlobal(&ptr, &bytes, library, "big");
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !ptr && !bytes && g_lazy_contexts == 1 &&
          g_library_get_global_calls == 1 && g_used == LIMIT - 64 * MIB && device_lock_free(),
          "cold sample peer fault=%d ret=%d", fault, ret);
    CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && !g_lazy_loaded_mask,
          "cold sample cleanup fault=%d", fault);
  }
}

static CUresult module_retire_first(CUmodule *mod, CUlibrary library) {
  CUresult ret = drv_library_get_module(mod, library);
  CHECK(ret == CUDA_SUCCESS && cuCtxDestroy_v2(CTX) == CUDA_SUCCESS && g_lazy_contexts == 1,
        "owner retirement during second materialization");
  return ret;
}

/* A missed post-sample must not let B call CUDA with only half a copy
 * free. A recovered measurement in B must replace the provisional bound. */
static void library_lost_post_sample(void) {
  for (int fault = 0; fault < 8; ++fault) {
    state(32 * MIB, 0);
    g_lazy_takes = 64 * MIB;
    CUlibrary lib;
    CUkernel kernel;
    lazy_fixture(&lib, &kernel, "driver fixture");
    g_nvml_compute_seq = g_nvml_graphics_seq = g_nvml_handle_seq = 0;
    if (fault == 0) g_nvml_compute_fail_mask = 6;
    else if (fault == 1) g_nvml_graphics_fail_mask = 30;
    else if (fault == 2) g_nvml_handle_fail_mask = 30;
    else g_nvml_compute_fail_mask = 30;
    CUmodule mod = NULL;
    CUresult ret = cuLibraryGetModule(&mod, lib);
    CHECK(ret == CUDA_SUCCESS && mod == MOD && g_lazy_contexts == 1 &&
          g_nvml_failures == (fault ? 4 : 2) && device_lock_free(),
          "post-sample fault=%d ret=%d failures=%d", fault, ret, g_nvml_failures);
    g_nvml_compute_fail_mask = g_nvml_graphics_fail_mask = g_nvml_handle_fail_mask = 0;
    g_nvml_compute_seq = 0;
    g_nvml_compute_fail_mask = 3;
    CUfunction fn = NULL;
    CHECK(cuKernelGetFunction(&fn, kernel) == CUDA_SUCCESS && fn == FUNCTION &&
          !g_nvml_compute_seq, "resident context was recharged fault=%d", fault);
    g_current_ctx = CTX_B;
    CUdeviceptr ptr = 1;
    size_t bytes = 1;
    ret = cuLibraryGetGlobal(&ptr, &bytes, lib, "big");
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !ptr && !bytes && !g_library_get_global_calls &&
          g_lazy_contexts == 1 && device_lock_free(), "offline admission fault=%d", fault);
    g_nvml_compute_fail_mask = 0;
    g_used = LIMIT - 32 * MIB;
    if (fault == 4) {
      CHECK(cuCtxDestroy_v2(CTX) == CUDA_SUCCESS && !g_lazy_contexts, "unmeasured owner cleanup");
    } else if (fault == 5) {
      CHECK(cuLibraryUnload(lib) == CUDA_SUCCESS, "unmeasured unload");
      lazy_fixture(&lib, &kernel, "driver fixture");
    } else if (fault >= 6) {
      g_used = 96 * MIB;
      g_nvml_compute_seq = 0;
      g_nvml_compute_fail_mask = 24; /* bound, admission and baseline succeed */
      if (fault == 7) CUDA_FAKE(cuLibraryGetModule, module_retire_first);
      CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && g_lazy_contexts == (fault == 6 ? 2 : 1) &&
            g_nvml_compute_seq == 5, "second lost measurement");
      CUDA_FAKE(cuLibraryGetModule, drv_library_get_module);
      g_nvml_compute_fail_mask = 0;
      if (fault == 6)
        CHECK(cuCtxDestroy_v2(CTX) == CUDA_SUCCESS && g_lazy_contexts == 1, "first owner cleanup");
      g_current_ctx = CTX_D;
      g_used = LIMIT - 32 * MIB;
      CHECK(cuLibraryGetGlobal(&ptr, &bytes, lib, "big") == CUDA_ERROR_OUT_OF_MEMORY &&
            !ptr && !bytes && !g_library_get_global_calls, "surviving owner lost guard");
      CHECK(cuCtxDestroy_v2(CTX_B) == CUDA_SUCCESS && !g_lazy_contexts, "last owner cleanup");
    } else {
      ret = cuLibraryGetGlobal(&ptr, &bytes, lib, "big");
      CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !ptr && !bytes && !g_library_get_global_calls &&
            g_lazy_contexts == 1 && device_lock_free(), "post-loss tight fault=%d ret=%d", fault, ret);
      g_used = fault == 0 ? LIMIT - 64 * MIB : 96 * MIB;
      if (fault == 3) {
        report_self = 1;
        g_graphics_part = LIMIT - 192 * MIB;
        g_used += g_graphics_part;
      }
    }
    ret = cuLibraryGetGlobal(&ptr, &bytes, lib, "big");
    CHECK(ret == CUDA_SUCCESS && bytes == 64 * MIB && g_library_get_global_calls == 1 &&
          device_lock_free(), "post-loss recovery fault=%d ret=%d", fault, ret);
    report_self = 0;
    g_graphics_part = 0;
    g_current_ctx = CTX_C;
    g_used = LIMIT - 64 * MIB;
    CHECK(cuKernelGetFunction(&fn, kernel) == CUDA_SUCCESS && fn == FUNCTION &&
          g_used == LIMIT && device_lock_free(), "provisional cost persisted fault=%d", fault);
    CHECK(cuLibraryUnload(lib) == CUDA_SUCCESS && !g_lazy_contexts, "post-loss cleanup");
  }
}

enum ptx_case {
  PTX_BINARY, PTX_SHORT, PTX_OPTIONS, PTX_MANAGED, PTX_COMMENT_ONLY, PTX_EAGER, PTX_WRONG_DEVICE,
  PTX_NO_CONTEXT, PTX_NO_DESTROY, PTX_CREATE_ERROR, PTX_ADD_ERROR, PTX_COMPLETE_ERROR,
  PTX_TRUNCATED, PTX_DESTROY_ERROR, PTX_CASES
};
static enum ptx_case ptx_case_id;
static int ptx_creates, ptx_adds, ptx_completes, ptx_destroys;
static const char ptx_source[] = ".version 7.0\n.target sm_60\n// .managed\n"
                                 ".visible /* .managed */ .global .b8 data[32];\n";

static CUresult ptx_mode(CUmoduleLoadingMode *mode) {
  *mode = ptx_case_id == PTX_EAGER ? CU_MODULE_EAGER_LOADING : CU_MODULE_LAZY_LOADING;
  return CUDA_SUCCESS;
}
static CUresult ptx_version(int *version) { *version = 13000; return CUDA_SUCCESS; }
static CUresult ptx_device(CUdevice *device) {
  *device = 0;
  return ptx_case_id == PTX_NO_CONTEXT ? CUDA_ERROR_INVALID_CONTEXT : CUDA_SUCCESS;
}
static CUresult ptx_attr(int *value, CUdevice_attribute key, CUdevice device) {
  (void)device;
  *value = key == CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR ?
           (ptx_case_id == PTX_WRONG_DEVICE ? 8 : 6) : 1;
  return CUDA_SUCCESS;
}
static CUresult ptx_grain(size_t *size, const CUmemAllocationProp *prop,
                          CUmemAllocationGranularity_flags flag) {
  CHECK(prop->location.id == 0 && flag == CU_MEM_ALLOC_GRANULARITY_MINIMUM, "wrong granularity query");
  *size = 2 * MIB;
  return CUDA_SUCCESS;
}
static CUresult ptx_create(unsigned count, CUjit_option *opts, void **args, CUlinkState *link) {
  CHECK(!count && !opts && !args && device_lock_free(), "link options or lock changed");
  ++ptx_creates;
  *link = (CUlinkState)0x345;
  return ptx_case_id == PTX_CREATE_ERROR ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS;
}
static CUresult ptx_add(CUlinkState link, CUjitInputType type, void *data, size_t size,
                        const char *name, unsigned count, CUjit_option *opts, void **args) {
  CHECK(link == (CUlinkState)0x345 && type == CU_JIT_INPUT_PTX && data != ptx_source &&
        size == sizeof(ptx_source) && !memcmp(data, ptx_source, size) &&
        name && !count && !opts && !args, "PTX copy or link arguments changed");
  ++ptx_adds;
  return ptx_case_id == PTX_ADD_ERROR ? CUDA_ERROR_INVALID_PTX : CUDA_SUCCESS;
}
static CUresult ptx_complete(CUlinkState link, void **data, size_t *size) {
  static char truncated[] = "ELF";
  CHECK(link == (CUlinkState)0x345, "PTX completion state");
  ++ptx_completes;
  *data = truncated;
  *size = sizeof(truncated);
  return ptx_case_id == PTX_COMPLETE_ERROR ? CUDA_ERROR_INVALID_PTX : CUDA_SUCCESS;
}
static CUresult ptx_destroy(CUlinkState link) {
  CHECK(link == (CUlinkState)0x345, "PTX destroy state");
  ++ptx_destroys;
  return ptx_case_id == PTX_DESTROY_ERROR ? CUDA_ERROR_UNKNOWN : CUDA_SUCCESS;
}

static void install_ptx_driver(void) {
  CUDA_FAKE(cuCtxGetDevice, ptx_device);
  CUDA_FAKE(cuModuleGetLoadingMode, ptx_mode);
  CUDA_FAKE(cuDriverGetVersion, ptx_version);
  CUDA_FAKE(cuDeviceGetAttribute, ptx_attr);
  CUDA_FAKE(cuMemGetAllocationGranularity, ptx_grain);
  CUDA_FAKE(cuLinkCreate_v2, ptx_create);
  CUDA_FAKE(cuLinkAddData_v2, ptx_add);
  CUDA_FAKE(cuLinkComplete, ptx_complete);
  CUDA_FAKE(cuLinkDestroy, ptx_destroy);
  unsetenv("CUDA_MODULE_DATA_LOADING");
}

static void library_ptx_fallbacks(void) {
  install_ptx_driver();
  for (ptx_case_id = PTX_BINARY; ptx_case_id < PTX_CASES; ++ptx_case_id) {
    state(64 * MIB, 0);
    g_lazy_takes = 128 * MIB;
    ptx_creates = ptx_adds = ptx_completes = ptx_destroys = 0;
    CUDA_FAKE(cuLinkDestroy, ptx_case_id == PTX_NO_DESTROY ? NULL : ptx_destroy);
    const char *input = ptx_case_id == PTX_BINARY ? "\177ELF" :
                        ptx_case_id == PTX_SHORT ? "." :
                        ptx_case_id == PTX_COMMENT_ONLY ? ".version 7.0\n// .global\n" :
                        ptx_case_id == PTX_MANAGED ? ".version 7.0\n.file 1 \"//\"\n.global /* x */ .managed .u32 x;" : ptx_source;
    CUlibrary lib = NULL;
    CUjit_option option = CU_JIT_OPTIMIZATION_LEVEL;
    void *level = (void *)3;
    int opts = ptx_case_id == PTX_OPTIONS;
    CUresult ret = cuLibraryLoadData(&lib, input, opts ? &option : NULL, opts ? &level : NULL,
                                     opts, NULL, NULL, 0);
    CHECK(ret == CUDA_SUCCESS && lib == LIBRARY && ptx_creates == (ptx_case_id >= PTX_CREATE_ERROR) &&
          ptx_adds == (ptx_case_id >= PTX_ADD_ERROR) && ptx_destroys == ptx_adds &&
          ptx_completes == (ptx_case_id >= PTX_COMPLETE_ERROR),
          "PTX fallback %d: ret=%d create/add/complete/destroy=%d/%d/%d/%d", ptx_case_id,
          ret, ptx_creates, ptx_adds, ptx_completes, ptx_destroys);
    CUmodule mod = NULL;
    if (ptx_case_id != PTX_NO_CONTEXT)
      CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && mod == MOD && g_used == 192 * MIB,
            "PTX fallback %d made the library unusable", ptx_case_id);
    CHECK(cuLibraryUnload(lib) == CUDA_SUCCESS && g_used == 64 * MIB && device_lock_free(),
          "PTX fallback %d unload", ptx_case_id);
  }
}

/* Minimal linker output for the prediction path. Only the section table and
 * the names of the driver-owned ELF image are consumed by the estimator. */
static CUresult ptx_valid_image(CUlinkState link, void **data, size_t *size) {
  struct fixture {
    Elf64_Ehdr header;
    Elf64_Shdr sections[3];
    char names[16];
  };
  static struct fixture image = {
    .header = {
      .e_ident = {0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB},
      .e_type = ET_EXEC, .e_machine = 190, .e_flags = 61, .e_ehsize = sizeof(Elf64_Ehdr),
      .e_shoff = offsetof(struct fixture, sections), .e_shentsize = sizeof(Elf64_Shdr),
      .e_shnum = 3, .e_shstrndx = 1,
    },
    .sections = {
      [1] = {.sh_type = SHT_STRTAB, .sh_offset = offsetof(struct fixture, names), .sh_size = 16},
      [2] = {.sh_name = 1, .sh_type = SHT_NOBITS, .sh_size = 128 * MIB},
    },
    .names = "\0.nv.global",
  };
  CHECK(link == (CUlinkState)0x345, "PTX state for complete image");
  *data = &image;
  *size = sizeof(image);
  return CUDA_SUCCESS;
}

static const char file_template[] = "/tmp/vgpu-cubin-XXXXXX";
static char file_path[sizeof(file_template)];
static int snapshot_fd;
static CUresult drv_library_file(CUlibrary *lib, const char *path, CUjit_option *jit,
                                 void **args, unsigned nj, CUlibraryOption *opts,
                                 void **values, unsigned no) {
  if (strcmp(path, file_path)) {
    CHECK(sscanf(path, "/proc/self/fd/%d", &snapshot_fd) == 1, "unexpected file path");
#ifdef F_GET_SEALS
    CHECK(fcntl(snapshot_fd, F_GET_SEALS) ==
          (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL), "unsealed image");
#endif
  }
  return drv_library_load(lib, path, jit, args, nj, opts, values, no);
}

static int create_library_file(void) {
  memcpy(file_path, file_template, sizeof(file_path));
  int fd = mkstemp(file_path);
  void *data;
  size_t size;
  ptx_valid_image((CUlinkState)0x345, &data, &size);
  int ok = fd >= 0 && write(fd, data, size) == (ssize_t)size;
  CHECK(ok, "create CUBIN");
  if (fd < 0) return 0;
  close(fd);
  if (!ok) unlink(file_path);
  return ok;
}

static void library_file_prediction(void) {
  install_ptx_driver();
  CUDA_FAKE(cuLibraryLoadFromFile, drv_library_file);
  if (!create_library_file()) return;
  enum { FILE_OK, FILE_OPTIONS, FILE_EAGER, FILE_CAPTURE, FILE_FAIL, FILE_NAMES, FILE_SHORT,
         FILE_PTX, FILE_PTX_NUL, FILE_PTX_ERROR, FILE_PTX_EMBEDDED };
  for (int i = FILE_OK; i <= FILE_PTX_EMBEDDED; ++i) {
    state(LIMIT - 64 * MIB, 0);
    g_lazy_takes = 128 * MIB;
    ptx_case_id = i == FILE_EAGER ? PTX_EAGER : PTX_CASES;
    snapshot_fd = -1;
    CUlibrary lib = NULL;
    CUjit_option option = CU_JIT_OPTIMIZATION_LEVEL;
    void *level = (void *)3;
    if (i == FILE_FAIL) g_driver_ret = CUDA_ERROR_INVALID_IMAGE;
    if (i == FILE_CAPTURE) {
      CUDA_FAKE(cuStreamBeginCaptureToGraph, drv_launch_capture_begin);
      CUDA_FAKE(cuStreamEndCapture, drv_launch_capture_end);
      g_launch_capture_invalidated = 0;
      CUresult begin = CUDA_ERROR_UNKNOWN;
      start_launch_capture(&begin);
      CHECK(begin == CUDA_SUCCESS, "file capture begin");
    }
    if (i == FILE_NAMES) {
      int fd = open(file_path, O_WRONLY);
      CHECK(fd >= 0 && lseek(fd, -1, SEEK_END) >= 0 && write(fd, "x", 1) == 1,
            "unterminated name table");
      if (fd >= 0) close(fd);
    }
    if (i == FILE_SHORT) CHECK(!truncate(file_path, 64), "truncate CUBIN");
    if (i >= FILE_PTX) {
      CUDA_FAKE(cuLinkComplete, ptx_valid_image);
      ptx_adds = 0;
      int fd = open(file_path, O_WRONLY | O_TRUNC);
      size_t n = sizeof(ptx_source) - (i == FILE_PTX);
      CHECK(fd >= 0 && write(fd, ptx_source, n) == (ssize_t)n, "write PTX");
      if (i == FILE_PTX_EMBEDDED) CHECK(write(fd, "x", 1) == 1, "write suffix");
      if (fd >= 0) close(fd);
      if (i == FILE_PTX_ERROR) g_driver_ret = CUDA_ERROR_INVALID_PTX;
    }
    CUresult ret = cuLibraryLoadFromFile(&lib, file_path, &option, &level, i == FILE_OPTIONS,
                                         NULL, NULL, 0);
    int predicted = i == FILE_OK || i == FILE_PTX || i == FILE_PTX_NUL;
    if (i >= FILE_PTX) CHECK(ptx_adds == predicted, "file PTX prediction %d", i);
    CHECK(ret == g_driver_ret && (snapshot_fd >= 0) == (predicted || i == FILE_FAIL || i == FILE_PTX_ERROR),
          "file case %d path or status", i);
    if (snapshot_fd >= 0) CHECK(fcntl(snapshot_fd, F_GETFD) < 0 && errno == EBADF, "fd leak");
    if (i == FILE_CAPTURE) {
      CUgraph graph = NULL;
      CHECK(cuStreamEndCapture(launch_capture_stream, &graph) == CUDA_SUCCESS &&
            graph == GRAPH, "file capture end");
    }
    if (ret != CUDA_SUCCESS) continue;
    CUmodule mod = NULL;
    ret = cuLibraryGetModule(&mod, lib);
    CHECK(predicted ? ret == CUDA_ERROR_OUT_OF_MEMORY && !g_library_get_module_calls :
          ret == CUDA_SUCCESS && mod == MOD, "file case %d admission %d", i, ret);
    CHECK(cuLibraryUnload(lib) == CUDA_SUCCESS && device_lock_free(), "file case %d unload", i);
  }
  unlink(file_path);
}

enum module_proof { MODULE_READY, MODULE_EMPTY, MODULE_ERROR, MODULE_ABSENT };
static enum module_proof proof;
static CUresult ptx_module(CUmodule *mod, CUlibrary library) {
  CHECK(library == LIBRARY && !device_lock_free(), "module proof outside admission");
  ++g_library_get_module_calls;
  *mod = proof == MODULE_EMPTY ? NULL : MOD;
  if (proof == MODULE_ERROR) return CUDA_ERROR_NOT_FOUND;
  return proof == MODULE_READY ? lazy_materialize() : CUDA_SUCCESS;
}

/* Finish native work, then let a second thread retire the handle before
 * the wrapper can publish its observation. No concurrent fake-state writes. */
enum retirement_case { RETIRE_LIBRARY, RETIRE_CTX, RETIRE_OTHER, RETIRE_FAILED, RETIRE_WRAP };
static enum retirement_case retire_case;
static CUresult retire_unload(CUlibrary lib) {
  return lib == LIBRARY ? CUDA_SUCCESS : CUDA_ERROR_INVALID_HANDLE;
}
static CUresult retire_destroy(CUcontext ctx) {
  (void)ctx;
  return retire_case == RETIRE_FAILED ? CUDA_ERROR_INVALID_CONTEXT : CUDA_SUCCESS;
}
static void *retire_worker(void *arg) {
  CUresult *ret = arg;
  if (retire_case == RETIRE_LIBRARY) {
    *ret = cuLibraryUnload(LIBRARY);
  } else {
    *ret = cuCtxDestroy_v2(retire_case == RETIRE_OTHER ? CTX_B : CTX);
    if (retire_case == RETIRE_WRAP)
      for (int i = 0; i < 260; ++i) cuCtxDestroy_v2(CTX_B);
  }
  return NULL;
}
static void retire_interleave(void) {
  pthread_t t;
  CUresult ret = CUDA_ERROR_UNKNOWN;
  int rc = pthread_create(&t, NULL, retire_worker, &ret);
  CHECK(!rc, "retirement worker creation");
  if (!rc) {
    pthread_join(t, NULL);
    CHECK(ret == (retire_case == RETIRE_FAILED ? CUDA_ERROR_INVALID_CONTEXT : CUDA_SUCCESS),
          "retirement result %d", ret);
  }
}
static CUresult delayed_module(CUmodule *out, CUlibrary library) {
  (void)library;
  *out = MOD;
  retire_interleave();
  g_used += 128 * MIB;
  return CUDA_SUCCESS;
}
static CUresult delayed_kernel(CUkernel *out, CUlibrary library, const char *name) {
  CUresult ret = drv_library_get_kernel(out, library, name);
  retire_interleave();
  return ret;
}
static void library_late_publication(void) {
  CUDA_FAKE(cuLibraryUnload, retire_unload);
  CUDA_FAKE(cuCtxDestroy_v2, retire_destroy);
  alarm(15);
  for (retire_case = RETIRE_LIBRARY; retire_case <= RETIRE_WRAP; ++retire_case) {
    state(LIMIT - 160 * MIB, 0);
    CUDA_FAKE(cuLibraryGetModule, delayed_module);
    CUmodule mod = NULL;
    CHECK(cuLibraryGetModule(&mod, LIBRARY) == CUDA_SUCCESS && mod == MOD && device_lock_free(),
          "late module %d", retire_case);
    int retained = retire_case == RETIRE_OTHER || retire_case == RETIRE_FAILED;
    CUDA_FAKE(cuLibraryGetModule, drv_library_get_module);
    g_lazy_takes = 0;
    g_lock_free_in_call = -1;
    CHECK(cuLibraryGetModule(&mod, LIBRARY) == CUDA_SUCCESS && g_lock_free_in_call == retained,
          "late residency %d lock free=%d", retire_case, g_lock_free_in_call);
    g_current_ctx = CTX_C;
    CUresult ret = cuLibraryGetModule(&mod, LIBRARY);
    CHECK(ret == (retained ? CUDA_ERROR_OUT_OF_MEMORY : CUDA_SUCCESS),
          "late cost %d ret=%d", retire_case, ret);
    CHECK(cuLibraryUnload(LIBRARY) == CUDA_SUCCESS && device_lock_free(), "retirement cleanup");
  }
  state(0, 0);
  retire_case = RETIRE_LIBRARY;
  CUDA_FAKE(cuLibraryGetKernel, delayed_kernel);
  CUDA_FAKE(cuKernelGetLibrary, drv_library_get_library);
  CUkernel k = NULL;
  CUfunction fn = NULL;
  CHECK(cuLibraryGetKernel(&k, LIBRARY, "touch") == CUDA_SUCCESS && k == KERNEL, "late kernel");
  int before = g_kernel_get_library_calls;
  CHECK(cuKernelGetFunction(&fn, k) == CUDA_SUCCESS && g_kernel_get_library_calls == before + 1,
        "reused kernel must resolve its owner again");
  CHECK(cuLibraryUnload(LIBRARY) == CUDA_SUCCESS, "kernel cleanup");
  CUDA_FAKE(cuLibraryGetKernel, drv_library_get_kernel);
  CUDA_FAKE(cuLibraryUnload, drv_library_unload);
  CUDA_FAKE(cuCtxDestroy_v2, drv_ctx_destroy);
  alarm(0);
}

static CUresult capacity_unload(CUlibrary lib) {
  (void)lib;
  return CUDA_SUCCESS;
}

static CUresult capacity_module(CUmodule *mod, CUlibrary library) {
  (void)library;
  ++g_library_get_module_calls;
  *mod = MOD;
  g_used += MIB;
  return CUDA_SUCCESS;
}

static void library_capacity(void) {
  state(0, 0);
  CUmodule mod = NULL;
  CUkernel kernel = NULL;
  fail_cells = 256;
  CHECK(cuLibraryGetKernel(&kernel, LIBRARY, "touch") == CUDA_ERROR_OUT_OF_MEMORY &&
        !kernel, "kernel without a cache slot");
  g_config.devices[0].memory_limit = 0;
  CHECK(cuLibraryGetKernel(&kernel, LIBRARY, "touch") == CUDA_SUCCESS && kernel == KERNEL,
        "unlimited kernel must remain usable");
  g_config.devices[0].memory_limit = 1;
  CHECK(cuLibraryGetModule(&mod, LIBRARY) == CUDA_ERROR_OUT_OF_MEMORY && !mod &&
        !g_library_get_module_calls && device_lock_free(), "missing resident slot");
  install_ptx_driver();
  ptx_case_id = PTX_CASES;
  CUDA_FAKE(cuLinkComplete, ptx_valid_image);
  CUlibrary lib = NULL;
  CHECK(cuLibraryLoadData(&lib, ptx_source, NULL, NULL, 0, NULL, NULL, 0) ==
        CUDA_ERROR_OUT_OF_MEMORY && !lib && g_undone == 1, "lost PTX prediction");
  g_library_undo_ret = CUDA_ERROR_UNKNOWN;
  CHECK(cuLibraryLoadData(&lib, ptx_source, NULL, NULL, 0, NULL, NULL, 0) ==
        CUDA_SUCCESS && lib == LIBRARY, "rollback failure hid live library");
  g_library_undo_ret = CUDA_SUCCESS;
  CHECK(cuLibraryUnload(lib) == CUDA_SUCCESS, "live library cleanup");
  if (create_library_file()) {
    CUDA_FAKE(cuLibraryLoadFromFile, drv_library_file);
    snapshot_fd = -1;
    int undos = g_undone;
    CHECK(cuLibraryLoadFromFile(&lib, file_path, NULL, NULL, 0, NULL, NULL, 0) ==
          CUDA_ERROR_OUT_OF_MEMORY && !lib && g_undone == undos + 1,
          "lost file prediction");
    CHECK(snapshot_fd >= 0 && fcntl(snapshot_fd, F_GETFD) < 0 && errno == EBADF,
          "file rollback leaked snapshot");
    unlink(file_path);
  }
  fail_cells = 0;
  install();
  state(0, 0);
  CUDA_FAKE(cuLibraryUnload, capacity_unload);
  fail_cells = 512;
  /* The first allocation has 256 cells, one must stay empty. A failed
   * driver call must not retain either reservation. */
  CUDA_FAKE(cuLibraryGetModule, drv_library_get_module);
  g_driver_ret = CUDA_ERROR_INVALID_HANDLE;
  CHECK(cuLibraryGetModule(&mod, LIBRARY) == CUDA_ERROR_INVALID_HANDLE && device_lock_free(),
        "driver failure with reserved slots");
  CUDA_FAKE(cuLibraryGetModule, capacity_module);
  g_driver_ret = CUDA_SUCCESS;
  for (uintptr_t i = 1; i <= 255; ++i) {
    lib = i == 1 ? LIBRARY : (CUlibrary)(0x10000 + i);
    CHECK(cuLibraryGetModule(&mod, lib) == CUDA_SUCCESS && mod == MOD, "fill slot %zu", (size_t)i);
  }
  CHECK(cuLibraryGetModule(&mod, LIBRARY) == CUDA_SUCCESS, "existing residency at capacity");
  int calls = g_library_get_module_calls;
  CUlibrary next = (CUlibrary)0x20000;
  CHECK(cuLibraryGetModule(&mod, next) == CUDA_ERROR_OUT_OF_MEMORY && !mod &&
        g_library_get_module_calls == calls && device_lock_free(), "full tables reached driver");
  CHECK(cuCtxDestroy_v2(CTX) == CUDA_SUCCESS, "release resident slots");
  g_current_ctx = CTX_B;
  CHECK(cuLibraryGetModule(&mod, next) == CUDA_ERROR_OUT_OF_MEMORY && !mod &&
        g_library_get_module_calls == calls && device_lock_free(), "full cost table reached driver");
  CHECK(cuLibraryGetModule(&mod, LIBRARY) == CUDA_SUCCESS, "existing cost at capacity");
  CHECK(cuLibraryUnload(LIBRARY) == CUDA_SUCCESS &&
        cuLibraryGetModule(&mod, next) == CUDA_SUCCESS && mod == MOD && device_lock_free(),
        "unload did not restore capacity");
  fail_cells = 0;
  for (uintptr_t i = 2; i <= 255; ++i) cuLibraryUnload((CUlibrary)(0x10000 + i));
  cuLibraryUnload(next);
  install();
  state(0, 0);
}

static void library_module_proof(void) {
  install_ptx_driver();
  ptx_case_id = PTX_CASES;
  CUDA_FAKE(cuLinkComplete, ptx_valid_image);
  for (proof = MODULE_READY; proof <= MODULE_ABSENT; ++proof) {
    CUDA_FAKE(cuLibraryGetModule, proof == MODULE_ABSENT ? NULL : ptx_module);
    state(LIMIT - 160 * MIB, 0);
    g_lazy_takes = 128 * MIB;
    CUlibrary lib = NULL;
    CHECK(cuLibraryLoadData(&lib, ptx_source, NULL, NULL, 0, NULL, NULL, 0) == CUDA_SUCCESS &&
          lib == LIBRARY, "module proof %d load", proof);
    CUdeviceptr ptr = 0;
    size_t bytes = 0;
    g_driver_ret = CUDA_ERROR_NOT_FOUND;
    CUresult ret = cuLibraryGetGlobal(&ptr, &bytes, lib, "absent");
    CHECK(ret == CUDA_ERROR_NOT_FOUND && g_library_get_module_calls == (proof != MODULE_ABSENT) &&
          g_library_get_global_calls == 1 && g_lazy_contexts == (proof == MODULE_READY) &&
          device_lock_free(), "module proof %d lookup ret=%d", proof, ret);
    g_driver_ret = CUDA_SUCCESS;
    if (proof != MODULE_READY) g_used += 128 * MIB; /* unrelated allocation */
    g_current_ctx = CTX_B;
    ret = cuLibraryGetGlobal(&ptr, &bytes, lib, "big");
    CHECK(ret == CUDA_ERROR_OUT_OF_MEMORY && !ptr && !bytes && g_library_get_global_calls == 1 &&
          g_library_get_module_calls == (proof != MODULE_ABSENT) && device_lock_free(),
          "module proof %d admitted another context", proof);
    g_current_ctx = CTX;
    ret = cuLibraryGetGlobal(&ptr, &bytes, lib, "big");
    CHECK(ret == (proof == MODULE_READY ? CUDA_SUCCESS : CUDA_ERROR_OUT_OF_MEMORY) &&
          g_library_get_global_calls == 1 + (proof == MODULE_READY) &&
          g_library_get_module_calls == (proof != MODULE_ABSENT) && g_used == LIMIT - 32 * MIB &&
          device_lock_free(), "module proof %d retry ret=%d", proof, ret);
    CHECK(cuLibraryUnload(lib) == CUDA_SUCCESS && !g_lazy_loaded_mask, "module proof %d cleanup", proof);
  }
}

static void library_sample_recovery(void) {
  CUlibrary library = NULL;
  CUkernel kernel = NULL;
  const char code[] = "driver fixture";
  state(64 * MIB, 0);
  g_lazy_takes = 128 * MIB;
  lazy_fixture(&library, &kernel, code);
  g_current_ctx = CTX;
  CUdeviceptr ptr = 0;
  size_t length = 0;
  g_nvml_compute_seq = 0;
  g_nvml_compute_fail_mask = 2;
  CUresult ret = cuLibraryGetGlobal(&ptr, &length, library, "big");
  CHECK(ret == CUDA_SUCCESS && ptr == 0x1234 && length == 128 * MIB &&
        g_nvml_failures == 1 && device_lock_free(),
        "library missed resample: ret %d faults %d", ret, g_nvml_failures);
  g_nvml_compute_fail_mask = 0;
  unsigned long long used = g_used;
  ret = cuLibraryGetGlobal(&ptr, &length, library, "big");
  CHECK(ret == CUDA_SUCCESS && ptr == 0x1234 && g_used == used && device_lock_free(),
        "library retry after lost sample: ret %d used %llu", ret, g_used);
  CHECK(cuLibraryUnload(library) == CUDA_SUCCESS && g_lazy_loaded_mask == 0,
        "library cleanup after lost sample");
}

static void capture_charge_identity(void) {
  size_t baseline = get_captured_gpu_virt_memory(0);
  malloc_gpu_virt_memory_captured(0x17001, MIB, GRAPH, 100, 0, UINT64_MAX);
  malloc_gpu_virt_memory_captured(0x17002, 2 * MIB, GRAPH, 101, 0, UINT64_MAX);
  CHECK(get_captured_gpu_virt_memory(0) == baseline + 3 * MIB,
        "both capture generations should be charged before retirement");
  free_gpu_virt_memory_by_capture(GRAPH, 100);
  CHECK(get_captured_gpu_virt_memory(0) == baseline + 2 * MIB,
        "retiring an abandoned capture must preserve the reused graph's charge");
  free_gpu_virt_memory_by_capture(GRAPH, 100);
  CHECK(get_captured_gpu_virt_memory(0) == baseline + 2 * MIB,
        "repeated capture retirement must preserve the newer charge");
  free_gpu_virt_memory_by_graph(GRAPH, UINT64_MAX);
  CHECK(get_captured_gpu_virt_memory(0) == baseline,
        "ordinary graph cleanup must retire the remaining charge");
}

int main(void) {
  legacy_nvml_count();
  test_session();
  install();
  init_devices_mapping();
  size_t used = 0;
  state(123 * MIB, 0);
  REQUIRE(get_used_gpu_memory_by_host_index(0, &used) == 0 && used == 123 * MIB, "fake NVML not in use: %zu", used);
  explicit_context_abi();
  library_capacity();

  creations();
  active_primary_context();
  primary_serialization();
  limits();
  heap_limits();
  limit_serialization();
  launch_preflight_restore_failure();
  launch_limit_serialization(0);
  launch_limit_serialization(1);
  launch_growth_with_capture_announcement();
  launch_growth_with_open_capture(CTX);
  launch_growth_with_open_capture(CTX_B);
  limit_waits_do_not_block_allocation();
  graph_and_setter_do_not_overwrite_stack();
  rollback_failures();
  green_context();
  pitched_allocation();
  pinned_host_memory();
  array_residency();
  mipmap_sample_failure();
  load_sample_failures();
  library_residency();
  library_lazy_admission();
  library_mixed_entries();
  library_materializer_failure();
  library_materializer_failure_growth();
  library_materializer_nullable();
  library_ptx_headers();
  library_delayed_nvml();
  library_shared_lag();
  driver_delayed_nvml();
  lock_open_failure();
  driver_nvml_failures();
  lock_timeout();
  graph_stack_lock_failure();
  locality_admission();
  core_limit_env();
  exact_version_dispatch();
  resolver_native_routes();
  legacy_nvml_session_index();
  legacy_width_allocations();
  capture_charge_identity();
  capture_interleaving();
  library_sample_recovery();
  library_lock_recovery();
  library_partial_samples();
  library_cold_sample_recovery();
  library_lost_post_sample();
  capture_trim_faults();
  async_reclaim_faults();
  library_pool_overlap();
  library_free_overlap();
  library_async_overlap();
  library_ptx_fallbacks();
  library_file_prediction();
  library_module_proof();
  library_late_publication();
  return test_report("test_driver_growth_limit");
}
