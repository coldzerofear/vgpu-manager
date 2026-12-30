/*
 * Tencent is pleased to support the open source community by making TKEStack
 * available.
 *
 * Copyright (C) 2012-2019 Tencent. All Rights Reserved.
 * Copyright 2024-2026 coldzerofear
 * Modifications made for the vgpu-manager project by coldzerofear.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not
 * use this file except in compliance with the License. You may obtain a copy of
 * the License at
 *
 * https://opensource.org/licenses/Apache-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OF ANY KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations under the License.
 */

#ifndef HIJACK_LIBRARY_H
#define HIJACK_LIBRARY_H

#ifdef __cplusplus
extern "C" {
#endif

#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>

/* Toolchain assumption gate. libvgpu-control.so is a glibc-only,
 * GCC-compatible-only build target: it depends on glibc's private
 * _dl_sym and dlvsym(GLIBC_2.X) symbol versioning in loader.c, GCC
 * __attribute__/__builtin_expect extensions in this header, and GCC
 * atomic builtins elsewhere -- none of which have a portable fallback.
 * Hard-failing here gives a clear error instead of letting the build
 * limp on until linker errors point at obscure undefined references.
 * Clang is accepted (it implements the same GCC extensions on glibc);
 * musl (Alpine), Bionic (Android), and MSVC are out of scope, since the
 * LD_PRELOAD dlsym-interception mechanism can't be assembled on them. */
#if !defined(__GNUC__) || !defined(__GLIBC__)
#  error "libvgpu-control.so requires a GCC-compatible compiler "        \
         "(GCC or Clang) AND glibc. The library uses _dl_sym, dlvsym "   \
         "with GLIBC_* versions, __attribute__((visibility/alias/used)), "\
         "__builtin_expect / __builtin_return_address, and "             \
         "__sync_bool_compare_and_swap / __atomic_* builtins, none of "  \
         "which have portable fallbacks. musl libc (Alpine), Bionic "    \
         "(Android), and MSVC are out of scope."
#endif

#include "nvml-subset.h"
#include "cuda-subset.h"
#include "session.h"

/**
 * vGPU manager base path
 */
#define VGPU_MANAGER_PATH "/etc/vgpu-manager"

/**
 * Controller configuration base path
 */
#define VGPU_CONFIG_PATH_LOCAL (VGPU_MANAGER_PATH "/config")

/**
 * Controller configuration file name
 */
#define CONTROLLER_CONFIG_FILE_NAME "vgpu.config"
/**
 * Controller configuration file path
 */
#define CONTROLLER_CONFIG_FILE_PATH_LOCAL (VGPU_MANAGER_PATH "/config/" CONTROLLER_CONFIG_FILE_NAME)

/**
 * Container pids configuration file name
 */
#define CONTAINER_PIDS_CONFIG_FILE_NAME "pids.config"
/**
 * Container pids configuration file path
 */
#define CONTAINER_PIDS_CONFIG_FILE_PATH_LOCAL (VGPU_MANAGER_PATH "/config/" CONTAINER_PIDS_CONFIG_FILE_NAME)

/**
 * Controller sm utilization watcher file name
 */
#define CONTROLLER_SM_UTIL_FILE_NAME "sm_util.config"
/**
 * Controller sm utilization watcher file path
 */
#define CONTROLLER_SM_UTIL_FILE_PATH_LOCAL (VGPU_MANAGER_PATH "/watcher/" CONTROLLER_SM_UTIL_FILE_NAME)

/**
 * Controller driver file name
 */
#define CONTROLLER_DRIVER_FILE_NAME "libvgpu-control.so"
/**
 * Controller driver file path
 */
#define CONTROLLER_DRIVER_FILE_PATH (VGPU_MANAGER_PATH "/driver/" CONTROLLER_DRIVER_FILE_NAME)

#define PID_SELF_CGROUP_PATH "/proc/self/cgroup"

#define PID_CGROUP_PATH "/proc/%u/cgroup"

#define PID_SELF_NS_PATH "/proc/self/ns"

#define HOST_PROC_PATH (VGPU_MANAGER_PATH "/.host_proc")

#define HOST_PROC_CGROUP_PID_PATH (VGPU_MANAGER_PATH "/.host_proc/%u/cgroup")

/* The HOST's init, and this container's local pid 1. Both are read to settle
 * CGROUP_MATCH_NEEDS_NS_MODE; see self_cgroup_ns_is_private() in src/util.c
 * for which one answers in which mode and why. */
#define HOST_PROC_INIT_CGROUP_PATH (VGPU_MANAGER_PATH "/.host_proc/1/cgroup")
#define PID_INIT_CGROUP_PATH "/proc/1/cgroup"

/* A systemd+containerd cgroup path is ~190 bytes on its own and may nest
 * deeper, so buffers holding one are sized for a path rather than a guess.
 * The old 128-byte guess overflowed by 64 bytes on a stock Kubernetes node. */
#define CGROUP_LINE_MAX 4096
#define CGROUP_KEY_MAX  256

/* An init process's cgroup path is read only to look for a ".." component, and
 * the real strings are tiny: "/init.scope" under cgroupns=host, and at most
 * "/../../../../init.scope" under private (four levels, measured on a CRI
 * Pod). Sizing that buffer at CGROUP_LINE_MAX would put another 4 KiB on a
 * stack that is already ~62 KiB deep on the utilization path. If a path ever
 * does exceed this, read_cgroup() refuses it rather than truncating, the probe
 * reports "could not tell", and the caller falls through to its next source --
 * the degrading direction, not a wrong answer. */
#define CGROUP_INIT_LINE_MAX 1024

/* "My own cgroup path", read once per device query instead of once per pid.
 *
 * check_device_pid_in_proc_cgroup_path() runs per pid inside the device lock
 * and used to open and read /proc/self/cgroup on every call. A
 * `pid_cgroup == "/"` short-circuit hid that cost for our own pids under
 * cgroupns=private, where our processes do render as "/" -- but the same
 * string is what a process sitting in the HOST root cgroup renders as under
 * cgroupns=host, so the short-circuit claimed it. That over-counts, and it is
 * reachable on cgroup v1 nodes: containerd gives containers the host cgroup
 * namespace there, which a real-hardware matrix hit in all twelve CRI
 * configurations (162 of 2338 judgements).
 *
 * Dropping the short-circuit on its own doubled the per-pid cost -- measured
 * 4524 -> 9155 ns on cgroup v2 and 2924 -> 5771 ns on v1. Hoisting the read
 * into this snapshot makes it free (4523 / 2849 ns) and also halves what
 * every pid that is NOT ours already paid, since the short-circuit never
 * covered those.
 *
 * Stack-local by design: a caller declares one per loop and hands out a
 * pointer. Two threads of one process can both be inside the device lock
 * (fcntl byte-range locks are per-process), so a file-static would race.
 * Loaded lazily on first use so a mode that never consults cgroups -- SESSION,
 * or a device with no processes on it -- pays nothing. */
#define CGROUP_KEY_SLOTS 2
typedef struct {
  /* NULL-terminated, and the ORDER matters on cgroup v1; see
   * self_cgroup_init() in src/util.c for which order and why. */
  const char *keys[CGROUP_KEY_SLOTS + 1];
  char paths[CGROUP_KEY_SLOTS][CGROUP_LINE_MAX];
  unsigned char resolved[CGROUP_KEY_SLOTS];
  unsigned char loaded;
  /* Whether we are in a private cgroup namespace, per key: -1 not probed yet,
   * 0 no (or could not tell), 1 yes. Probed at most once per key per device
   * query, and only when the strings came back CGROUP_MATCH_NEEDS_NS_MODE --
   * which on cgroup v2 with cgroupns=private, what containerd gives
   * containers, never happens. */
  signed char ns_private[CGROUP_KEY_SLOTS];
} self_cgroup_t;

/* Mode the library relaxes its own shared-state files to after creating them.
 * The plugin already creates the enclosing directories 0777 so that a
 * workload running as any uid can populate them; without this the intent
 * stops at the first file, because the creator owns it 0644 and the next uid
 * sharing the directory cannot open it O_RDWR. No wider than the directory
 * it sits in. */
#define VGPU_SHARED_FILE_MODE 0666
/* Mode for a directory the library creates itself, matching what EnsureDir
 * gives the ones the plugin provides. Only reached when the plugin did not
 * provide the mount, in which case the directory lives in the container's
 * own filesystem and the same cross-uid argument applies to it. */
#define VGPU_SHARED_DIR_MODE 0777

/* Applies the mode above to a file this library just created. Declared here
 * rather than as a local extern in each of the three callers, since the mode
 * it applies is the only reason the constant exists. Defined in util.c. */
void relax_shared_file_mode(int fd, const char *file_path);
void relax_shared_file_mode_once(int fd, const char *file_path,
                                 unsigned char *slot);
void relax_shared_dir_mode(const char *dir_path);

#define TMP_DIR "/tmp"

#define VGPU_LOCK_DIR "/.vgpu_lock"

#define VGPU_LOCK_PATH_LOCAL (TMP_DIR VGPU_LOCK_DIR)

#define VMEMORY_NODE_DIR "/.vmem_node"

#define VMEMORY_NODE_PATH_LOCAL (TMP_DIR VMEMORY_NODE_DIR)

#define VMEMORY_NODE_FILE_PATH_LOCAL (TMP_DIR VMEMORY_NODE_DIR "/vmem_node.config")

/* The orphaned-export registry (orphan.h), next to the vmem ledger: that
 * directory is private to one accounting unit. */
/* The layout version is part of the name (Q-28): processes of one container
 * running two library versions each use their own file instead of refusing
 * the other's layout. Change it with ORPHAN_REGISTRY_VERSION (orphan.h). */
#define ORPHAN_FILE_NAME "orphan_registry.v2.config"
#define ORPHAN_FILE_PATH_LOCAL (TMP_DIR VMEMORY_NODE_DIR "/" ORPHAN_FILE_NAME)

/* Every path above is the LOCAL-mode location. What the code actually uses is
 * the session-aware form below: inside a lupine-server child it resolves under
 * that connection's session directory, everywhere else it is the local path
 * verbatim. See session.h for the layout and why this scoping exists. */
#define VGPU_CONFIG_PATH                session_path(SESSION_CONFIG_DIR)
#define CONTROLLER_CONFIG_FILE_PATH     session_path(SESSION_CONFIG)
#define CONTAINER_PIDS_CONFIG_FILE_PATH session_path(SESSION_PIDS)
#define CONTROLLER_SM_UTIL_FILE_PATH    session_path(SESSION_SM_UTIL)
#define VGPU_LOCK_PATH                  session_path(SESSION_LOCK_DIR)
#define VMEMORY_NODE_PATH               session_path(SESSION_VMEM_DIR)
#define VMEMORY_NODE_FILE_PATH          session_path(SESSION_VMEM_FILE)
#define ORPHAN_FILE_PATH                session_path(SESSION_ORPHAN_FILE)

/**
 * Proc file path for driver version
 */
#define DRIVER_VERSION_PATH "/proc/driver/nvidia/version"

/**
 * Driver regular expression pattern
 */
#define DRIVER_VERSION_MATCH_PATTERN "([0-9]+)(\\.[0-9]+)+"

#define MAX_DEVICE_COUNT 16

/* Padding granule for per-device hot state. 128 rather than 64 because Intel's
 * L2 adjacent-line prefetcher pulls lines in 128B-aligned pairs (so 64B padding
 * can still leave two devices effectively sharing) and some ARM64 parts use a
 * 128B granule. Lives here, not in cuda_hook.c, because both the per-process
 * dev_hot_t and the shared sm_node_dev_t below are built on it -- and the
 * latter is a cross-version ABI, so the granule must be pinned in one place.
 * See the false-sharing rationale above dev_hot_t in cuda_hook.c. */
#define CACHELINE_SIZE 128

/**
 * Max sample pid size
 */
#define MAX_PIDS (1024)
#define UUID_BUFFER_SIZE (48)
#define NAME_BUFFER_SIZE (64)
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)

#define ROUND_UP(n, base) ((n) % (base) ? (n) + (base) - (n) % (base) : (n))

#define BUILD_BUG_ON(condition) ((void)sizeof(char[1 - 2 * !!(condition)]))

#define CAS(ptr, old, new) __sync_bool_compare_and_swap((ptr), (old), (new))
#define UNUSED __attribute__((unused))

#define MILLISEC (1000UL * 1000UL)

#define TIME_TICK (10)
/* SM token pool = threads/SM x SMs x FACTOR. 256 since launches are charged
 * their thread count (sm_launch_tokens, include/sm_delta.h); the controller's
 * constants are fractions of the pool, so FACTOR only sets where real
 * workloads land relative to it -- chosen against the kernel-mix model
 * (docs/sm_delta_validation.md section 11). Was 32 under grid charging. */
#define FACTOR (256)
#define MAX_UTILIZATION (100)

#define GET_VALID_VALUE(x) (((x) >= 0 && (x) <= 100) ? (x) : 0)
#define CODEC_NORMALIZE(x) (x * 85 / 100)

#define FAKE_GPU_UUID "GPU-00000000-0000-0000-0000-000000000000"

typedef struct {
  void *fn_ptr;
  char *name;
} entry_t;

typedef struct {
  int start_index;
  int end_index;
  int batch_code;
  /* -1: the batch is the CUDA devices [start_index, end_index). Otherwise one
   * host device attached without CUDA (vgpu_sm_attach_host, the Vulkan
   * layer): start_index 0, end_index 1. */
  int vk_host;
} batch_t;

typedef struct {
  int major;
  int minor;
} version_t;

/* ---- vgpu.config shared-region ABI ---- *
 * resource_data_t is written by the Go manager (pkg/config/vgpu) or, on the
 * env-fallback path, by the first library process in the container, and
 * read by every library process. Once the Go side mutates a device_t at
 * runtime, a plain multi-field read on the hot path can tear (see
 * docs/resource_data_seqlock_versioning_design.md), so each device_t
 * carries a seqlock version (`seq`) and is padded to one cache line --
 * always read via get_device_snapshot(), never a bare field access on
 * anything that may be mutated. The region opens with a frozen header
 * validated on map, same contract as vmem_node/sm_node.
 *
 * THIS STRUCT IS AN ABI: fixed-width types, explicit padding,
 * _Static_asserts, and a Go mirror (pkg/config/vgpu/vgpu_config.go) pinned
 * by the same offsets. Bump CONFIG_LAYOUT_VERSION on any field type/order/
 * offset change and update both sides' asserts. No _Atomic here -- a
 * non-lock-free _Atomic would downgrade to libatomic's per-process lock
 * table (see the sm_node note below); plain fixed-width types plus
 * __atomic_* with explicit order at each site instead. */
#define CONFIG_MAGIC               0x56474346U   /* "VGCF" */
#define CONFIG_LAYOUT_VERSION      1U
#define CONFIG_FILE_SIZE           8192          /* fixed; decoupled from sizeof so a
                                                  * later, larger struct never resizes
                                                  * the file and SIGBUSes an old map */
#define DRIVER_VERSION_BUFFER_SIZE 32            /* NVIDIA driver string "550.90.07" */
#define DEVICE_T_RESERVED_I32      7             /* per-device growth room, fills line */

typedef struct {
  /* seqlock version: even = stable, odd = write in progress. Offset 0, accessed
   * atomically by C (get_device_snapshot) and Go (ModifyDevice). */
  uint32_t seq;
  uint32_t _seq_pad;               /* keep total_memory 8-byte aligned */
  char     uuid[UUID_BUFFER_SIZE];
  uint64_t total_memory;           /* was size_t; fixed width for the ABI */
  uint64_t real_memory;
  int32_t  hard_core;
  int32_t  soft_core;
  int32_t  core_limit;
  int32_t  hard_limit;
  int32_t  memory_limit;
  int32_t  memory_oversold;
  int32_t  activate;
  int32_t  reserved[DEVICE_T_RESERVED_I32];
} __attribute__((aligned(CACHELINE_SIZE))) device_t;

_Static_assert(sizeof(device_t) == CACHELINE_SIZE, "device_t must be one cache line");
_Static_assert(_Alignof(device_t) == CACHELINE_SIZE, "device_t must be cache-line aligned");
_Static_assert(offsetof(device_t, seq) == 0, "seqlock word must stay at offset 0");
_Static_assert(offsetof(device_t, total_memory) == 56, "device_t total_memory offset");

/**
 * Controller configuration data format
 */
typedef struct {
  /* ---- FROZEN HEADER: 128 bytes (one cache line), permanent ABI ---- */
  uint32_t  magic;                 /* CONFIG_MAGIC */
  uint32_t  layout_version;        /* CONFIG_LAYOUT_VERSION */
  uint32_t  region_size;           /* = sizeof(resource_data_t) */
  uint32_t  device_count;          /* = MAX_DEVICE_COUNT */
  version_t cuda_version;          /* CUDA major.minor (was misnamed driver_version) */
  char      driver_version[DRIVER_VERSION_BUFFER_SIZE]; /* NVIDIA driver string */
  uint8_t   _hdr_reserved[CACHELINE_SIZE - 56];
  /* ---- end frozen header (offset 128) ---- */

  /* Pod identity + flags: written once, never mutated at runtime -- no seqlock. */
  char pod_uid[UUID_BUFFER_SIZE];
  char pod_name[NAME_BUFFER_SIZE];
  char pod_namespace[NAME_BUFFER_SIZE];
  char container_name[NAME_BUFFER_SIZE];
  char reg_uuid[UUID_BUFFER_SIZE];
  int32_t compatibility_mode;
  int32_t sm_watcher;
  int32_t vmem_node;
  /* Vulkan layer switches (VulkanMemoryLimit / VulkanCoreLimit gates). 0 = off,
   * so a config written before these fields existed leaves the layer a pure
   * forwarder; VGPU_VULKAN_DISABLE=1 turns both off whatever they say. */
  int32_t vulkan_memory_limit;
  int32_t vulkan_core_limit;
  uint8_t _meta_reserved[76];      /* pad devices[] onto a cache line (offset 512) */

  /* Per-device config, each one cache line, seqlock-protected via devices[i].seq. */
  device_t devices[MAX_DEVICE_COUNT];
} resource_data_t;

_Static_assert(offsetof(resource_data_t, magic) == 0, "frozen header: magic@0");
_Static_assert(offsetof(resource_data_t, layout_version) == 4, "frozen header: layout_version@4");
_Static_assert(offsetof(resource_data_t, pod_uid) == CACHELINE_SIZE,
               "frozen header must be exactly one cache line");
_Static_assert(offsetof(resource_data_t, vmem_node) == 424, "vmem_node@424");
_Static_assert(offsetof(resource_data_t, vulkan_memory_limit) == 428, "vulkan_memory_limit@428");
_Static_assert(offsetof(resource_data_t, vulkan_core_limit) == 432, "vulkan_core_limit@432");
_Static_assert(offsetof(resource_data_t, devices) == 512,
               "devices[] must start on a cache line (offset 512)");
_Static_assert(offsetof(resource_data_t, devices) % CACHELINE_SIZE == 0,
               "devices[] must be cache-line aligned");
_Static_assert(sizeof(resource_data_t) <= CONFIG_FILE_SIZE,
               "config region must fit the permanently reserved file size");

/* Byte-range lock offset of device i's seq word -- for the Go writer's F_WRLCK
 * and get_device_snapshot()'s F_RDLCK slow-path fallback. Go's
 * getConfigLockOffset() must agree. */
#define GET_CONFIG_LOCK_OFFSET(i) \
  (offsetof(resource_data_t, devices) + (size_t)(i) * sizeof(device_t) + offsetof(device_t, seq))

/* Tear-free snapshot of devices[host_index], read under the per-device seqlock.
 * Out of range or config not yet loaded -> a zeroed device_t (activate=0,
 * memory_limit=0), which every caller already treats as "no limit". Use this
 * for any decision that reads TWO OR MORE co-varying fields together. */
device_t get_device_snapshot(int host_index);

/* Same, against a config the caller mapped itself -- the checkpoint provider
 * reads the session quota before the library is initialized. */
device_t get_device_snapshot_of(const resource_data_t *cfg, int host_index);

/* vgpu.config region I/O (src/config_io.c). Both target
 * CONTROLLER_CONFIG_FILE_PATH, so they follow the session in remote mode.
 * Return 0 on success. */
int mmap_file_to_config_path(resource_data_t **data);
int write_file_to_config_path(resource_data_t *data);

/* Host indexes of activated devices, ascending; returns the count. The single
 * source of the container's device ordering -- see the definition. */
int config_allowed_devices(const resource_data_t *cfg, int *host_indexes, int max);

/* Translate between the container's device numbering and the node's. Prefer
 * these over indexing the array yourself: they carry the bounds check, and
 * getting that wrong resolves to another session's GPU rather than crashing. */
int config_allowed_device_at(const resource_data_t *cfg, unsigned int visible_index);
int config_visible_index_of(const resource_data_t *cfg, int host_index);

/* Has the config path moved since the live config was read? See the definition
 * -- this is what keeps a forked child from using another session.s quota
 * without making a plain local fork re-map the same file. */
int config_source_moved(void);
void config_source_record(void);

extern resource_data_t *g_vgpu_config;

/* The Vulkan layer switches, for a build of vgpu_config_init when no config
 * file is mounted (same fallback as VMEMORY_NODE_ENABLED): VGPU_VULKAN_MEMORY_LIMIT
 * and VGPU_VULKAN_CORE_LIMIT, written like the other boolean variables. Return
 * -1 when the variable is unset and leave *i alone. */
#define VULKAN_MEMORY_LIMIT_ENV "VGPU_VULKAN_MEMORY_LIMIT"
#define VULKAN_CORE_LIMIT_ENV "VGPU_VULKAN_CORE_LIMIT"
int get_vulkan_memory_limit_enabled(int *i);
int get_vulkan_core_limit_enabled(int *i);

/* What the loaded vgpu.config says about the Vulkan layer; 0 when no config is
 * loaded. A single aligned int32 each, so no seqlock. */
int vulkan_memory_limit_configured(void);
int vulkan_core_limit_configured(void);

/* Cheap single-field read for a hot gate that consults exactly ONE int32 device
 * field (core_limit / memory_limit / memory_oversold). A single aligned int32
 * cannot tear, so this needs no seqlock and no whole-struct copy -- it is the
 * per-launch-safe path; reach for get_device_snapshot() only when two or more
 * fields must be read as a consistent set. Returns 0 when the index is out of
 * range or the config is not loaded (== feature off), matching the snapshot's
 * zeroed fallback. `host_index` must be side-effect-free (it is evaluated more
 * than once); `field` must be an int32 member of device_t. */
#define get_device_flag(host_index, field)                                     \
  (((host_index) >= 0 && (host_index) < MAX_DEVICE_COUNT &&                    \
    likely(g_vgpu_config != NULL))                                             \
     ? __atomic_load_n(&g_vgpu_config->devices[(host_index)].field,            \
                       __ATOMIC_ACQUIRE)                                       \
     : 0)

/**
 * Dynamic SM controller configuration. All tunables that affect runtime
 * algorithm behaviour live here so the boot log can dump them in a single
 * line and operators have one place to look.
 *
 * Field ordering: keep usage_threshold at its original position and
 * append new fields to the tail, since g_dynamic_config is non-static
 * (hidden via the linker version script) and reordering would shift
 * offsets other linked code relies on.
 *
 * Loaded once at sm_controller_init() (under pthread_once g_init_set),
 * then read-only at runtime by the watcher thread -- no volatile/atomics
 * needed, since init always runs before any watcher thread is spawned.
 *
 * usage_threshold:    avg-free-headroom threshold for soft-mode up_limit
 *                     periodic adjust. >= 0; env CUDA_SM_USAGE_THRESHOLD.
 * excl_debounce_cycles: N consecutive observations to flip the exclusivity
 *                     FSM; env CUDA_SM_AUTO_DEBOUNCE_CYCLES (name kept from the
 *                     removed auto controller, so existing settings still apply).
 * excl_external_util_threshold: external util percent above which the
 *                     device is considered "shared with other Pods"; env
 *                     CUDA_SM_AUTO_EXTERNAL_UTIL_THRESHOLD (name kept likewise).
 * delta_increment_divisor: seed divisor -- delta's minimum step is
 *                     total*MIN_INCREMENT/R, its granularity. 1310720 default;
 *                     see include/sm_delta.h.
 * delta_ramp_floor_divisor: emergency cut floor -- when util is over twice
 *                     the target, the cut is floored at g_total*diff/(u*N);
 *                     grow is never floored. Default 64. N <= 0 disables the
 *                     floor; delta() guards the division on N > 0, so a
 *                     non-positive value is not load-clamped.
 */
typedef struct {
  /* Preserved: was already in this struct in earlier versions. */
  int    usage_threshold;
  int    excl_debounce_cycles;
  int    excl_external_util_threshold;
  int    delta_increment_divisor;
  int    delta_ramp_floor_divisor;
  /* APPENDED (see the field-ordering note above): container-wide shared token
   * bucket, on by default -- one bucket per container is what a core quota
   * means. 0 = per-process bucket; env CUDA_SM_SHARED_BUCKET opts out, except
   * in a session where the opt-out is refused. */
  int    sm_shared_bucket;
} dynamic_config_t;

typedef struct {
  unsigned int pid;
  unsigned long long usedGpuMemory;
  unsigned int  gpuInstanceId;
  unsigned int  computeInstanceId;
} nvmlProcessInfoV2_t;

typedef struct {
  nvmlProcessUtilizationSample_t process_util_samples[MAX_PIDS];
  unsigned int process_util_samples_size;
  unsigned long long lastSeenTimeStamp;
  nvmlProcessInfoV2_t compute_processes[MAX_PIDS];
  unsigned int compute_processes_size;
  nvmlProcessInfoV2_t graphics_processes[MAX_PIDS];
  unsigned int graphics_processes_size;
  unsigned char lock_byte;
} device_process_t;

typedef struct {
  device_process_t devices[MAX_DEVICE_COUNT];
} device_util_t;

/* memory_node_t.type -- what a virtual-memory record stands for, and
 * therefore how cuMemFreeAsync must retire it (see cuda_hook.c).
 *
 * UVA_SYNC/UVA_ASYNC name memory the oversold path handed out as managed
 * memory; only UVA_ASYNC has to drain the stream and fall back to
 * cuMemFree. CAPTURE names ordinary device memory that's only being
 * ACCOUNTED for, covering a window where the allocation is invisible to
 * NVML: the capture itself (cuMemAllocAsync only reserves an address during
 * capture -- no physical memory exists until the graph launches and NVML
 * reports the pool). A cuMemAllocAsync outside a capture has no such window:
 * the driver has the memory, and NVML shows it, when the call returns,
 * however busy the stream is. cuStreamEndCapture
 * retires the CAPTURE charge, since holding it past launch would
 * double-count against NVML. */
#define MEMORY_TYPE_UVA_SYNC     1
#define MEMORY_TYPE_UVA_ASYNC    2
#define MEMORY_TYPE_CAPTURE      3

/* One virtual-memory record. Process-private heap, never shared memory (the
 * chain pointer alone rules that out), so it carries no layout contract with
 * the Go side -- what Go mirrors is device_vmemory_t, the shared region these
 * records are summarised into.
 *
 * Lives in the hash table described by include/vmem_table.h; `hnext` is that
 * table's bucket chain, owned by it and meaningless outside. */
typedef struct memory_node_s {
  CUdeviceptr dptr;
  size_t bytes;
  /* One of MEMORY_TYPE_* above. */
  int type;
  /* Owning graph, for MEMORY_TYPE_CAPTURE only; NULL otherwise. Records are
   * only ever charged when this is known, so every charge can be retired at
   * cuStreamEndCapture. */
  CUgraph graph;
  /* Allocating context for managed memory, or the capture's context.
   * NULL when ownership could not be established. */
  CUcontext ctx;
  /* Process-local identity. A reused address or context handle may already
   * refer to a new allocation when a driver teardown returns. */
  uint64_t sequence;
  /* Device the record was charged against, or -1 if it was never charged.
   * Retiring a capture charge must not depend on being able to ask the driver
   * which device is current -- by then the context may be gone, and failing to
   * discharge after the node is dropped would strand the charge forever. */
  int host_index;
  /* Bucket chain link. Managed exclusively by include/vmem_table.h. */
  struct memory_node_s *hnext;
} memory_node_t;

typedef struct {
  int pid;
  size_t used;
} process_used_t;

typedef struct {
  process_used_t processes[MAX_PIDS];
  unsigned int processes_size;
  unsigned char lock_byte;
} device_vmem_used_t;

/* vmem_node region. Same frozen-header idea as sm_node below (the host
 * directory outlives a container while the .so is version-pinned per
 * container, so a newer library can inherit a file an older one wrote),
 * but with one hard difference: this region has a host-side Go reader
 * (pkg/config/vmem), so the layout is a CROSS-LANGUAGE ABI. Anything
 * changed here must be mirrored in DeviceVMemoryT, and getVmemoryLockOffset()
 * must keep agreeing with GET_VMEMORY_LOCK_OFFSET in lock.c -- Go computes
 * that offset by hand, so a mismatch produces no error, just silently
 * non-overlapping locks. TestVMemoryLayoutMatchesC exists to catch it. */
#define VMEM_NODE_MAGIC          0x564D4E44U   /* "VMND" */
#define VMEM_NODE_LAYOUT_VERSION 1U
/* Permanent constant, like SM_NODE_FILE_SIZE, and here it prevents a real
 * crash rather than merely simplifying: the Go manager keeps this file mmap'd.
 * If a container restarted with a library that shrank the struct and
 * ftruncate'd the file down, the manager's existing mapping would extend past
 * EOF and touching it is SIGBUS. A size that never changes removes that class
 * outright. Current use 256.25 KiB; reserved 320 KiB (~1.25x). */
#define VMEM_NODE_FILE_SIZE      (320 * 1024)

typedef struct {
  /* ---- FROZEN HEADER: 16 bytes, permanent ABI. Same contract as sm_node. */
  uint32_t magic;             /* VMEM_NODE_MAGIC          */
  uint32_t layout_version;    /* VMEM_NODE_LAYOUT_VERSION */
  uint32_t region_size;       /* sizeof(device_vmemory_t) */
  uint32_t device_count;      /* MAX_DEVICE_COUNT         */
  /* ---- end frozen header. */
  uint8_t  _pad[CACHELINE_SIZE - 16];
  device_vmem_used_t devices[MAX_DEVICE_COUNT];   /* shifted down by 128B */
} device_vmemory_t;

_Static_assert(offsetof(device_vmemory_t, devices) == CACHELINE_SIZE,
               "vmem region header must be exactly one cache line");
_Static_assert(sizeof(device_vmemory_t) <= VMEM_NODE_FILE_SIZE,
               "vmem region must fit the permanently reserved file size");
_Static_assert(offsetof(device_vmemory_t, magic) == 0,
               "frozen header ABI: magic stays at offset 0");
_Static_assert(offsetof(device_vmemory_t, layout_version) == 4,
               "frozen header ABI: layout_version stays at offset 4");

/* ---- sm_node -- container-wide shared token bucket for SM (compute) limiting ---- *
 * Symmetric with vmem_node: that region carries cross-process MEMORY
 * isolation state, this one COMPUTE isolation state. See
 * docs/sm_multiproc_shared_bucket_design.md.
 *
 * Why it exists: g_dev_hot[].cur_cuda_cores is per-PROCESS, so N processes
 * in one container each hold their own bucket and can each independently
 * decide "tokens available, go" at the same instant. Moving it into
 * MAP_SHARED memory makes "how much may this container still launch" a
 * physical invariant rather than a statistical average, at no hot-path
 * cost (a CAS doesn't care which address space the word lives in).
 *
 * THIS STRUCT IS AN ABI: written to a file, mapped by several processes,
 * outliving any single library version -- hence fixed-width types,
 * explicit padding, and _Static_asserts. Unlike vmem_node it has no
 * host-side Go reader, but it still crosses library versions. */

/* Container-side path. NOT the container's own /tmp: this directory is bind
 * mounted per container by the device plugin / DRA driver, exactly like
 * /tmp/.vgpu_lock and /tmp/.vmem_node, because the workload's own /tmp may be
 * shadowed, read-only, or swept. */
#define SM_NODE_DIR       "/.sm_node"
#define SM_NODE_PATH_LOCAL      (TMP_DIR SM_NODE_DIR)
#define SM_NODE_FILE_PATH_LOCAL (TMP_DIR SM_NODE_DIR "/sm_node.config")

/* Sampling-ownership lock. A separate file from the region, on purpose:
 * the init lock in map_sm_node_region is taken and dropped inside one
 * function, but this one is held for the process's whole life. On kernels
 * without OFD locks, a classic POSIX record lock drops when the process
 * closes ANY descriptor for that file -- which map_sm_node_region does
 * during init -- so sharing one file would let leadership evaporate
 * silently. Must also never be deleted while containers run: a new inode
 * from unlink+recreate wouldn't be mutually exclusive with the old one's
 * locks, so pre-start cleanup removes sm_node.config but not this file. */
#define SM_NODE_LOCK_PATH_LOCAL (TMP_DIR SM_NODE_DIR "/sm_node.lock")

/* Session-aware forms; see the block next to VMEMORY_NODE_FILE_PATH. */
#define SM_NODE_PATH      session_path(SESSION_SM_DIR)
#define SM_NODE_FILE_PATH session_path(SESSION_SM_FILE)
#define SM_NODE_LOCK_PATH session_path(SESSION_SM_LOCK)

/* The file size is a PERMANENT constant, deliberately decoupled from
 * sizeof(sm_node_region_t): a later version may grow the struct without
 * changing the file size, so the region is never resized, so an older process
 * still holding a mapping can never have its tail fall past EOF (which would
 * be SIGBUS on access). Current use is 128 + 16*384 = 6272B. */
#define SM_NODE_FILE_SIZE 8192

#define SM_NODE_MAGIC          0x534D4E44U   /* "SMND" */
/* BUMP THIS whenever any field below changes type, order, or offset.
 * The guard compares it and rebuilds the region on mismatch; forgetting to
 * bump it means a new library silently reads an old layout's bytes. */
#define SM_NODE_LAYOUT_VERSION 5U   /* v5: + sample timestamp, sample-driven estimate state on its own two lines; - AIMD md_cooldown, - total_cuda_cores */

/* Sample-driven estimate state (include/sm_delta.h, sm_delta_est_control_avg).
 * Defined here so the shared region can hold it: the sample window spans
 * cycles won by different processes, so it is controller state like the mark.
 * The ring keeps the last SM_DELTA_EST_RING cycles' consumption with the
 * wall-clock millisecond each was read at, so a sample is paired with exactly
 * the cycles its timestamps cover, however late the driver publishes it. */
#define SM_DELTA_EST_RING 16
typedef struct {
  uint64_t last_ts;                      /* ms of the last sample seen (0: none)     */
  uint64_t win_ts;                       /* ms the open estimate window starts at    */
  int32_t  win_reading_ms;               /* sum of reading x period over the window  */
  int32_t  win_ms;                       /* sampled time in the window               */
  int64_t  ref_consumed;                 /* per-cycle consumption the estimate saw   */
  int32_t  have_est;                     /* an estimate has been taken               */
  int32_t  zero_starved;                 /* last fresh sample read 0 while starved   */
  int32_t  drop_cycles;                  /* consecutive cycles of a demand drop      */
  int32_t  period_ms;                    /* smoothed sample period (0: not yet)      */
  int32_t  long_gaps;                    /* consecutive gaps over twice period_ms    */

  uint32_t head;                         /* records written (ring index = head % N)  */
  uint32_t starved_mask;                 /* bit k: record k's bucket ran (about) dry */
  uint32_t t_ms[SM_DELTA_EST_RING];      /* wall-clock ms the record was read at     */
  int64_t  consumed[SM_DELTA_EST_RING];  /* tokens consumed in the cycle it closes   */
} sm_delta_est_t;

/* No volatile, no _Atomic. volatile provides no concurrency guarantee (today's
 * correctness comes entirely from the CAS macro), and _Atomic risks a
 * lock-free downgrade: a non-lock-free _Atomic makes the compiler use
 * libatomic's address-keyed lock table, which is PER PROCESS -- two processes
 * mapping the same word would take different locks and the protection would
 * silently evaporate. Plain fixed-width types plus __atomic_* builtins with an
 * explicit memory order at each site. */
typedef struct {
  /* Hot: CAS'd by every launching thread in every process. */
  int64_t cur_cuda_cores;       /* the token bucket itself                  */
  int64_t last_refill_ns;       /* refill election stamp, CAS'd per cycle   */
  int64_t share;                /* was shares[]                             */
  /* Monotonic stamp of the last published utilization sample, written LAST
   * (release) by the sampling owner so a reader that acquire-loads it knows
   * the s_* fields below are complete. Also the staleness signal: if this
   * falls too far behind, the owner is alive but not sampling (hung in NVML,
   * say) and a standby resamples for itself rather than trusting it. */
  int64_t sample_published_ns;
  /* Controller integrator state. Only the cycle's election winner reads or
   * writes these, so the election itself serialises them -- no lock needed,
   * only acquire/release pairing so each winner sees the previous winner's
   * writes. Every one of these MUST live here: the election hands the device
   * to a different PROCESS each cycle, so a per-process copy would advance at
   * ~1/N rate and fracture into N divergent controllers. */
  int32_t up_limit;             /* was up_limits[]                          */
  int32_t is_cnt;               /* was is[]                                 */
  int32_t avg_sys_free;         /* was avg_sys_frees[]                      */
  int32_t pre_external_proc;    /* was pre_external_process_nums[]          */
  int32_t excl_debounced;       /* was g_is_exclusive_debounced[]      ┐    */
  int32_t excl_streak;          /* was g_exclusive_pending_streak[]    │FSM */
  int32_t lost_excl_pending;    /* was g_lost_exclusivity_pending[]    ┘    */
  /* Written by rate_limiter() on throttle (any thread, any process),
   * read-and-cleared once per cycle by the election winner. Sharing it
   * changes the question from "did THIS PROCESS throttle" to "did ANYONE in
   * the container throttle", which is the correct question once the bucket
   * is shared. */
  int32_t throttled_since_watch;
  /* Utilization sample published by whichever process owns sampling for this
   * device. Standbys read these instead of calling NVML themselves.
   *
   * This is the whole point of centralising sampling: nvmlDeviceGetProcessUtilization
   * is expensive and degrades when called often -- the local-driver path already
   * carries a comment saying frequent calls legitimately return NOT_FOUND. N
   * processes each polling it every ~100ms multiplies exactly the call rate the
   * driver dislikes, and N is largest in the notebook containers this design
   * targets. Publishing one sample makes the cost O(1) per device, not O(N). */
  int32_t s_user_current;       /* container-aggregate utilization           */
  int32_t s_sys_current;        /* device-wide utilization                   */
  int32_t s_sys_process_num;
  int32_t s_external_proc_num;
  /* Owning process of the sampling lock. Diagnostics only -- never a liveness
   * signal. Ownership is decided by the kernel-held file lock, which stays
   * correct when a pid is recycled or a record goes stale. */
  int32_t leader_pid;
  /* The owner's OWN measured interval between publishes, so a standby can tell
   * "slow" from "stuck" without assuming how fast sampling ought to be.
   *
   * The watcher's cadence is not guaranteed: when per-device processing
   * overruns its slot the loop falls back to a 10ms floor sleep, so the period
   * becomes (processing + 10ms) per iteration and a device is revisited every
   * dev_count iterations. Slow NVML on a 4-device batch can push a device's
   * period into the hundreds of milliseconds. A fixed staleness limit tuned
   * for ~100ms would then fire permanently, every standby would resume
   * sampling, and the extra NVML load would make the owner slower still --
   * a feedback loop that ends with centralisation providing nothing. */
  int64_t sample_interval_ns;
  /* The bucket right after the last refill, written by that cycle's election
   * winner. The next winner -- often a different process -- reads
   * delta_mark - bucket as the tokens the whole container launched in
   * between (include/sm_delta.h, sm_delta_observe). Controller integrator
   * state like the fields above, so it must live here for the same reason:
   * a per-process copy would be the bucket of whichever cycle THIS process
   * last won, and the difference would be garbage. valid is 0 until the
   * first refill after a rebuild. */
  int64_t delta_mark;
  int32_t delta_mark_valid;
  /* NVML timestamp of the published sample: a standby sees a fresh sample
   * exactly when the owner did (sm_delta_est_control_avg acts once per sample). */
  uint64_t s_sample_ts;
  /* Its own two lines: the winner rewrites it whole every cycle. */
  sm_delta_est_t est __attribute__((aligned(CACHELINE_SIZE)));
} __attribute__((aligned(CACHELINE_SIZE))) sm_node_dev_t;

typedef struct {
  /* ---- FROZEN HEADER: these 16 bytes are a PERMANENT ABI. ----
   * The layout guard has to read them before it knows which version wrote
   * the file, so they must predate every possible version difference.
   * Never change their type, order, or offset. */
  uint32_t magic;
  uint32_t layout_version;
  uint32_t region_size;
  uint32_t device_count;
  /* ---- end frozen header; everything below may evolve with the version. */
  uint8_t  _pad[CACHELINE_SIZE - 16];
  sm_node_dev_t devices[MAX_DEVICE_COUNT];
} sm_node_region_t;

_Static_assert(offsetof(sm_node_dev_t, est) == CACHELINE_SIZE,
               "estimate state starts on the second cache line, off the hot one");
_Static_assert(sizeof(sm_node_dev_t) == 3 * CACHELINE_SIZE,
               "sm_node_dev_t must occupy exactly three padded cache lines");
_Static_assert(_Alignof(sm_node_dev_t) == CACHELINE_SIZE,
               "sm_node_dev_t must be cache-line aligned or false sharing returns");
_Static_assert(offsetof(sm_node_region_t, devices) == CACHELINE_SIZE,
               "region header must be exactly one cache line");
_Static_assert(sizeof(sm_node_region_t) <= SM_NODE_FILE_SIZE,
               "region must fit the permanently reserved file size");
_Static_assert(offsetof(sm_node_region_t, magic) == 0,
               "frozen header ABI: magic stays at offset 0");
_Static_assert(offsetof(sm_node_region_t, layout_version) == 4,
               "frozen header ABI: layout_version stays at offset 4");
_Static_assert(offsetof(sm_node_region_t, region_size) == 8,
               "frozen header ABI: region_size stays at offset 8");
_Static_assert(offsetof(sm_node_region_t, device_count) == 12,
               "frozen header ABI: device_count stays at offset 12");

/** dynamic rate control */
typedef struct {
  int user_current;
  int sys_current;
  uint64_t checktime;
  int valid;
  int sys_process_num;
  /* Count of PIDs on this device that are NOT in our container. Updated
   * by get_used_gpu_utilization in lockstep with user/sys per the active
   * compatibility mode. Used by the watcher to decide whether to reset
   * up_limits on new-process arrival without being fooled by our own
   * intra-container fork (DataLoader workers, etc). Strict counting:
   * NVIDIA driver always-resident threads (nvidia-persistenced, MPS)
   * DO count as external -- but they appear once and stay forever, so
   * they don't cause repeated resets. HOST_COMPATIBILITY_MODE has no
   * container boundary -> this field stays 0. */
  int external_process_num;
  /* Newest NVML timestamp among the samples read this cycle (0: none). It
   * moves only when the driver produces a new sample, which on some parts is
   * once a second while the watcher runs every 100 ms. */
  uint64_t sample_ts;
} utilization_t;

typedef enum VGPU_COMPATIBILITY_MODE_enum {
  HOST_COMPATIBILITY_MODE        = 0,
  CGROUPV1_COMPATIBILITY_MODE    = 1,
  CGROUPV2_COMPATIBILITY_MODE    = 2,
  OPEN_KERNEL_COMPATIBILITY_MODE = 100,
  CLIENT_COMPATIBILITY_MODE      = 200,
  /* Remote mode. A lupine-server child is one process of a container, not the
   * container, so attribution is "pid is in this session's pids.config" -- the
   * provider registers every child of the session there. Kept distinct from
   * CLIENT (which reads the same kind of file) because CLIENT also implies the
   * manager-registration handshake, which has no meaning on a GPU node.
   *
   * The dispatch chain tests (mode & X) == X, so the value must not be a
   * subset of another mode's bits, nor they of it: 300 & 200 = 8, 300 & 100 =
   * 36, 200 & 300 = 8, 100 & 300 = 4 -- no false match either way. */
  SESSION_COMPATIBILITY_MODE     = 300
} VGPU_COMPATIBILITY_MODE;

typedef void (*atomic_fn_ptr)(int, void *);

typedef void* (*fp_dlsym)(void*, const char*);

/* Does `symbol` name a driver entry point we hook? Mirrors the export
 * patterns in the version script: cu[A-Z]* / cudbg* / nvml[A-Z]*.
 *
 * The uppercase discriminator is what keeps cuBLAS, cuFFT, cuDNN,
 * cudaMalloc and curl_* out -- they share the "cu" prefix but are not
 * driver API, and matching them costs a symbol lookup plus a misleading
 * unhooked-symbol note on every resolution. Short strings stop at the
 * NUL via && short-circuit, so no read runs past the terminator. */
static inline int symbol_is_cuda_api(const char *s) {
  if (s[0] != 'c' || s[1] != 'u') return 0;
  if (s[2] >= 'A' && s[2] <= 'Z') return 1;      /* cu[A-Z]* */
  return strncmp(s + 2, "dbg", 3) == 0;          /* cudbg*   */
}

static inline int symbol_is_nvml_api(const char *s) {
  return s[0] == 'n' && s[1] == 'v' && s[2] == 'm' && s[3] == 'l' &&
         s[4] >= 'A' && s[4] <= 'Z';             /* nvml[A-Z]* */
}

#define FUNC_ATTR_VISIBLE  __attribute__((visibility("default")))
/* Hidden, but still a global symbol: dlsym_entry.S calls these by name and
 * hidden visibility keeps that a direct call instead of a PLT round trip. */
#define FUNC_ATTR_HIDDEN   __attribute__((visibility("hidden")))

#define container_of(ptr, type, member)                                        \
  ({                                                                           \
    const typeof(((type *)0)->member) *__mptr =                                \
        (const typeof(((type *)0)->member) *)(ptr);                            \
    (type *)((char *)__mptr - offsetof(type, member));                         \
  })

typedef enum {
  FATAL = 0,
  ERROR = 1,
  WARNING = 2,
  INFO = 3,
  VERBOSE = 4,
  DETAIL = 5,
} log_level_enum_t;

static const char *_level_names[] = {
  "FATAL",    /* LOG_LEVEL_FATAL   */
  "ERROR",    /* LOG_LEVEL_ERROR   */
  "WARNING",  /* LOG_LEVEL_WARNING */
  "INFO",     /* LOG_LEVEL_INFO    */
  "VERBOSE",  /* LOG_LEVEL_VERBOSE */
  "DETAIL"    /* LOG_LEVEL_DETAIL  */
};

static inline int get_logger_print_level(void) {
  static int print_level = -1;

  if (print_level == -1) {
    char *print_level_str = getenv("LOGGER_LEVEL");
    if (print_level_str && *print_level_str) {
      print_level = (int)strtoul(print_level_str, NULL, 10);
    }
    print_level = print_level < FATAL ? WARNING : print_level;
    print_level = print_level > DETAIL ? DETAIL : print_level;
  }

  return print_level;
}

#define LOGGER_SHOULD_PRINT(level) \
  ((level) >= 0 && (level) <= get_logger_print_level())

#define LOGGER(level, format, ...)                                      \
  ({                                                                    \
    if (LOGGER_SHOULD_PRINT(level)) {                                   \
      fprintf(stderr, "[vGPU %s(%d|%" PRIuPTR "|%s:%d)]: " format "\n", \
              _level_names[level], getpid(), (uintptr_t)pthread_self(), \
              basename(__FILE__), __LINE__, ##__VA_ARGS__);             \
    }                                                                   \
    if (unlikely(level == FATAL)) {                                     \
      exit(1);                                                          \
    }                                                                   \
  })

/**
 * Given the pointer cuGetProcAddress produced for `symbol`, return our hook for
 * that exact entry point, or NULL.
 *
 * The pointer says which function the driver chose -- version and stream
 * variant included -- and `symbol` bounds which family that may belong to: a
 * version or _ptsz/_ptds suffix stated in the request pins that component, one
 * left out is the driver's to choose. So "cuLaunchKernel" can resolve to
 * cuLaunchKernel_v2_ptsz, while "cuMemAlloc_v2" resolves to nothing but v2.
 *
 * Three outcomes, distinguished by BOTH results together:
 *   return non-NULL             - identified, and this is its hook.
 *   return NULL, *name non-NULL - identified, we hook no version of it.
 *                                 Keep the driver's pointer; substituting a
 *                                 base-named hook here would bind an ABI it
 *                                 does not have.
 *   return NULL, *name NULL     - not a driver entry point this build knows.
 *                                 Fall back to name-based substitution.
 */
void* lookup_cuda_hook_ptr(void *real_fn, const char *symbol, const char **name);

/**
 * Record, once per symbol and at VERBOSE level, a driver symbol that went
 * through us uninstrumented. Leaves a trail for versions a newer driver added
 * that this build does not intercept.
 */
void note_unhooked_symbol(const char *symbol);

/**
 * Load library and initialize some data
 */
void load_necessary_data();
/* How many times the library tried to open libcuda, for the tests: once per
 * process, whether it was there or not. */
unsigned long cuda_library_open_attempts(void);

/**
 * Initialize device ID mapping relationship
 */
void init_devices_mapping();

/**
 * Retrieve the currently used memory of the device
 */
void get_used_gpu_memory_by_device(void *, nvmlDevice_t);

/**
 * The same for a host device index: 0 with *used set, -1 when the device has
 * no NVML handle (*used is then 0)
 */
int get_used_gpu_memory_by_host_index(int host_index, size_t *used);
/* The same, plus this process's own entry of that one enumeration in
 * *self_used (0 when it has none, or it cannot be told apart). */
int get_used_gpu_memory_and_self_by_host_index(int host_index, size_t *used, size_t *self_used);
/* A quota view needs a complete process sample. Use the supplied NVML handle,
 * or resolve it from host_index when the caller has no handle. */
int sample_gpu_budget_usage(int host_index, nvmlDevice_t device, size_t *used, size_t *self_used);

/**
 * Retrieve the used virtual memory recorded on the GPU
 */
void get_used_gpu_virt_memory(void *, int device_id);

void check_cleanup_vmem_nodes_by_device(int host_index);

/**
 * Acquire/release an fcntl record lock, preferring OFD locks (Linux >= 3.15)
 * and falling back to classic POSIX locks when the kernel rejects them.
 * wait != 0 blocks (F_OFD_SETLKW), wait == 0 does not. Defined in lock.c.
 */
struct flock;
int ofd_fcntl(int fd, int wait, struct flock *fl);

typedef struct {
  unsigned long generation;
  int fd;
  int device_index;
  int cancel_state;
  int holds_posix_guard;
  int defer_cancel;
} gpu_device_lock_t;

/* Initialize the token before use. Waiting supports deferred cancellation.
 * After acquisition cancellation is disabled until unlock so the allocation can
 * commit its bookkeeping before the next cancellation point. Release on the same thread
 * and in reverse order when taking multiple device locks. */
#define GPU_DEVICE_LOCK_INITIALIZER { .fd = -1 }
int lock_gpu_device(gpu_device_lock_t *lock, int device_index);
void unlock_gpu_device(gpu_device_lock_t *lock);

static inline int lock_gpu_budget(gpu_device_lock_t *lock, int host_index) {
  return lock->fd >= 0 || lock_gpu_device(lock, host_index) >= 0;
}

#ifdef VGPU_EXPERIMENTAL_HEAP_LEDGER
int vgpu_heap_vulkan_release_begin(int host, gpu_device_lock_t *lock);
void vgpu_heap_vulkan_release_end(gpu_device_lock_t *lock, int mode);
#endif

typedef struct {
  pthread_mutex_t *guard;
  unsigned long generation;
  off_t lock_offset;
  off_t lock_length;
  int fd;
  int mapping_fd;
  int unlock;
} shared_file_t;

/* Register shared_file_close as the cleanup handler before opening. Include
 * mapping-only opens in the same scope as record-lock operations:
 * even a close on an unlocked fd drops this process's POSIX locks. */
#define SHARED_FILE_INITIALIZER { .fd = -1, .mapping_fd = -1 }
int config_file_open(shared_file_t *file, int flags);
int watcher_file_open(shared_file_t *file, int flags);
int shared_file_set_lock(shared_file_t *file, off_t offset, short type);
int sm_node_file_write_lock(shared_file_t *file);
void *sm_node_file_map(shared_file_t *file);
void shared_file_close(void *arg);
int config_device_read_lock(shared_file_t *file, int device_index);
int device_util_read_lock(shared_file_t *file, int device_index);
int device_util_write_lock(shared_file_t *file, int device_index);

typedef struct {
  unsigned long generation;
  off_t offset;
  int fd;
  int mapping_fd;
  int unlock_cmd;
  int guarded;
} vmem_file_lock_t;

/* Install vmem_file_unlock with pthread_cleanup_push before acquiring a
 * ledger lock. Run it on normal completion and acquisition failure too. */
#define VMEM_FILE_LOCK_INITIALIZER { .fd = -1, .mapping_fd = -1 }
int vmem_header_write_lock(vmem_file_lock_t *file_lock);
/* Map while the header lock is held. The mapping outlives the lock token. */
void *vmem_header_map(vmem_file_lock_t *file_lock);
int device_vmem_read_lock(vmem_file_lock_t *file_lock, int device_index);
int device_vmem_write_lock(vmem_file_lock_t *file_lock, int device_index);
void vmem_file_unlock(void *arg);

/**
 * Map the container-wide sm_node shared region, creating or rebuilding it as
 * needed. Returns 0 and sets *data on success. On ANY failure returns non-zero
 * and leaves *data NULL: the caller must then fall back to per-process buckets.
 * This never exits -- shared SM limiting is an optimisation, not a correctness
 * prerequisite.
 */
int map_sm_node_region(sm_node_region_t **data);

/**
 * Warn if the vmem_node region file is no longer the inode we mapped -- deleted
 * or replaced from inside the container. Detection only; see the comment on the
 * definition for why re-attaching to a replacement would be worse than leaving
 * the ledger split. Caller supplies the rate limiting.
 */
void vmem_node_check_identity(void);

/**
 * Open (creating if needed) the sm_node sampling-lock file and return its fd,
 * or -1. The caller keeps the fd for the process lifetime and never closes it
 * -- see SM_NODE_LOCK_PATH for why closing matters on the classic-POSIX-lock
 * fallback path. O_CLOEXEC so an exec'd child does not inherit ownership;
 * fork() still shares the descriptor, which child_after_fork undoes.
 */
int open_sm_node_lock(void);

void malloc_gpu_virt_memory(CUdeviceptr dptr, size_t bytes, int type, int device_id);

/**
 * Record a graph-capture allocation. Same as malloc_gpu_virt_memory() with
 * MEMORY_TYPE_CAPTURE, but ties the record to the capturing graph so
 * free_gpu_virt_memory_by_graph() can retire it at cuStreamEndCapture.
 */
void malloc_gpu_virt_memory_captured(CUdeviceptr dptr, size_t bytes, CUgraph graph, int device_id);

void free_gpu_virt_memory(CUdeviceptr dptr, uint64_t sequence);

/**
 * Retire every capture record belonging to graph, discharging the shared
 * counter for each. Called when the capture ends -- successfully or not.
 * Each record carries the device it was charged against, so this needs no
 * device argument and cannot be defeated by a missing current context.
 */
void free_gpu_virt_memory_by_graph(CUgraph graph);

/**
 * Snapshot the record sequence before asking the driver to destroy a
 * context. On success, retire its managed records through that sequence.
 * Callers handling graph teardown also include capture charges. Later
 * allocations may reuse the same context handle.
 */
uint64_t gpu_virt_memory_sequence(void);
void free_gpu_virt_memory_by_ctx(CUcontext ctx, uint64_t through, int include_capture);

/* Bytes this process has charged to captures still open on the host device. */
size_t get_captured_gpu_virt_memory(int host_index);

int get_gpu_virt_memory_type(CUdeviceptr dptr, uint64_t *sequence);

/* Results of device_pid_in_same_container() (src/util.c). Three-valued because
 * "we may not look at this pid" is a different answer from "this pid is not
 * ours": a denial has to be resolved by the caller, which knows the
 * compatibility mode, rather than silently read as "not ours" -- that would
 * under-count a process that IS ours, and under-counting is the quota-escape
 * direction.
 *
 * YES/NO keep the 0 / -1 this function has always returned, so an existing
 * `== 0` test still means "confirmed ours". */
#define PID_IN_CONTAINER_YES      0
#define PID_IN_CONTAINER_UNKNOWN  1
#define PID_IN_CONTAINER_NO     (-1)

int get_nvml_device_index_by_cuda_device(CUdevice device);

int get_host_device_index_by_cuda_device(CUdevice device);

/* SM limiting without CUDA (docs/vulkan_sm_limit_design.md 2.1): attach this
 * process to the SM limiter of host device host_index, whose geometry is
 * sm_count SMs of threads_per_sm threads, and start its watcher unless one
 * already runs. Returns 1 when the device limits cores and the watcher runs,
 * 0 otherwise. Not exported (the export map takes cu* and nvml* only). */
int vgpu_sm_attach_host(int host_index, int sm_count, int threads_per_sm);

/* A Vulkan submit on host device host_index, attached by vgpu_sm_attach_host:
 * charged to the SM token bucket before it is made, waiting while the bucket
 * is overdrawn (docs/vulkan_sm_limit_design.md 6.1). Never holds a lock of the
 * caller's while it waits. */
void vgpu_sm_vk_submit(int host_index);

int get_host_device_index_by_nvml_device(nvmlDevice_t device);

void register_to_remote_with_data(const char* pod_uid, const char* container, const char* reg_uuid);

#ifdef __cplusplus
}
#endif

#endif
