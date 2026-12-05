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
 * Device memory held only through exported fds ("orphans"):
 * docs/library_orphan_export_accounting_design.md.
 *
 * Once the process that allocated exportable memory frees its memory object,
 * NVML attributes that memory to no process for as long as any copy of any
 * export fd is open. Such memory is charged to the allocator's container:
 *
 *   - every exported fd is added to a private epoll instance of the exporting
 *     process. A registration lives exactly as long as the file, whatever
 *     happens to the fd number, and any process of the same user can list the
 *     live ones in /proc/<pid>/fdinfo/<epfd>;
 *   - the registration data carries the device and the size;
 *   - a small registry next to the vmem ledger -- private to one accounting
 *     unit: a container, a DRA partition or a session -- names each exporting
 *     process's epoll and the memory groups it has released;
 *   - the charge is capped by what NVML leaves unattributed on the device.
 */
#ifndef VGPU_ORPHAN_H
#define VGPU_ORPHAN_H

#include <stddef.h>
#include <stdint.h>

#define ORPHAN_HIDDEN __attribute__((visibility("hidden")))

/* ---- registration data ----------------------------------------------------
 * bit  63     1: a memory registration, 0: the sentinel
 * bits 58-62  host device index
 * bits 32-57  size in MiB, rounded up
 * bits  0-31  memory group, unique within the process; 0 for the sentinel */
#define ORPHAN_PAGE_BYTES (1ULL << 20)
#define ORPHAN_MAX_HOST_INDEX 31
#define ORPHAN_MAX_PAGES ((1ULL << 26) - 1)

typedef struct {
  uint32_t host_index;
  uint32_t group;
  uint64_t bytes; /* pages * ORPHAN_PAGE_BYTES */
} orphan_registration_t;

/* 0 on success; -1 for group 0, a host index out of range, a zero size or a
 * size beyond ORPHAN_MAX_PAGES. */
ORPHAN_HIDDEN int orphan_encode(uint32_t host_index, uint64_t bytes, uint32_t group,
                                uint64_t *data);
/* 1 when data is a memory registration, 0 for a sentinel or anything else. */
ORPHAN_HIDDEN int orphan_decode(uint64_t data, orphan_registration_t *out);
/* Sentinel data: bit 63 clear, group 0, and a per-instance tag in bits 32-62. */
ORPHAN_HIDDEN uint64_t orphan_sentinel(uint32_t tag);

/* One line of /proc/<pid>/fdinfo/<epfd>: 1 and *data filled for a "tfd:" line,
 * 0 for any other line, -1 for a "tfd:" line without a readable data field.
 * Only "tfd:" and "data:" are relied on, and nothing about the line order. */
ORPHAN_HIDDEN int orphan_parse_fdinfo_line(const char *line, uint64_t *data);

/* min(orphan, device_used - attributed), never negative. */
ORPHAN_HIDDEN uint64_t orphan_cap(uint64_t orphan, uint64_t device_used, uint64_t attributed);

/* ---- the shared registry ---------------------------------------------------
 * SESSION_ORPHAN_FILE, in SESSION_VMEM_DIR: it has the scope of the accounting
 * unit, so every slot in it is ours and no ownership of NVML's host pids is
 * judged. Slots record getpid() and are checked with kill(pid, 0), as the vmem
 * ledger does; the sentinel tells whether /proc/<pid>/fdinfo/<epfd> is still
 * that process's instance.
 *
 * THIS STRUCT IS AN ABI: written to a file and mapped by several processes. */
#define ORPHAN_REGISTRY_MAGIC 0x56474f52U /* "VGOR" */
#define ORPHAN_REGISTRY_VERSION 2U /* also in ORPHAN_FILE_NAME (hook.h) */
#define ORPHAN_REGISTRY_FILE_SIZE (288 * 1024) /* sparse: only pages written take room */
/* one per exporting process, as many as the library counts per container
 * (MAX_PIDS); fixed, like every shared region of the library: a mapped file
 * shared by several processes cannot grow under them */
#define ORPHAN_SLOTS 1024
#define ORPHAN_RELEASED 64

typedef struct {
  int32_t pid; /* 0: free */
  int32_t epfd;
  uint64_t sentinel;
  uint32_t released_count;
  uint32_t overflow; /* released[] ran out: every live group counts as released */
  uint32_t released[ORPHAN_RELEASED];
} orphan_slot_t;

typedef struct {
  /* frozen header */
  uint32_t magic;
  uint32_t layout_version;
  uint32_t region_size;
  uint32_t slot_count;
  /* slots ever claimed and not yet vacated; 0 means no process of this
   * container has exported anything, and the accounting path stops there */
  uint32_t active_slots;
  /* one past the highest slot ever claimed: the checking side reads only
   * [0, high_water). Never lowered; claims reuse low slots first. */
  uint32_t high_water;
  uint32_t reserved[10];
  orphan_slot_t slots[ORPHAN_SLOTS];
} orphan_registry_t;

_Static_assert(sizeof(orphan_slot_t) == 280, "orphan slot ABI");
_Static_assert(offsetof(orphan_registry_t, slots) == 64, "orphan registry header ABI");
_Static_assert(sizeof(orphan_registry_t) <= ORPHAN_REGISTRY_FILE_SIZE,
               "registry must fit the reserved file size");

/* ---- exporting side (the CUDA and Vulkan hooks) --------------------------- */

/* A new memory group id, never 0. Every export of one memory object uses the
 * same group, so it is counted once. */
ORPHAN_HIDDEN uint32_t orphan_new_group(void);

/* Watch a freshly exported fd. Returns 0 when it is watched; ORPHAN_UNWATCHED
 * when the registry itself could not take it -- not usable, its lock timed
 * out, no slot left, no epoll instance -- which the caller lets pass (Q-28:
 * logged as an ERROR once per reason and process, and counted); -errno when
 * the fd itself could not be registered, which the hooks refuse (R-2). */
#define ORPHAN_UNWATCHED 1
enum {
  ORPHAN_UNWATCHED_REGISTRY, /* the registry file could not be created or mapped */
  ORPHAN_UNWATCHED_LOCK,     /* its lock was held past the bound */
  ORPHAN_UNWATCHED_SLOTS,    /* every slot held by a live process */
  ORPHAN_UNWATCHED_INSTANCE, /* no epoll instance could be built */
  ORPHAN_UNWATCHED_WATCHES,  /* the kernel's epoll watch limit or memory (ENOSPC, ENOMEM) */
  ORPHAN_UNWATCHED_REASONS
};
ORPHAN_HIDDEN int orphan_export_register(int fd, uint32_t host_index, uint64_t bytes,
                                         uint32_t group);

/* 1 when an EPOLL_CTL_ADD errno is the fd's own problem (the hook refuses the
 * export), 0 when it is the kernel's (let through as ORPHAN_UNWATCHED). */
ORPHAN_HIDDEN int orphan_epoll_error_is_fd(int err);

/* How many registrations of this process went unwatched for `reason`. */
ORPHAN_HIDDEN unsigned long orphan_unwatched_count(int reason);

/* The process released the memory object of `group`: from now on its live
 * registrations are orphans. */
ORPHAN_HIDDEN void orphan_export_released(uint32_t group);

/* ---- exportable objects of this process --------------------------------------
 * What the hooks know about an allocation between its creation and its
 * release: its device and size, and -- once exported -- its memory group. One
 * table for every API, keyed by the API's kind and its own handle value. */
#define ORPHAN_KIND_CUDA 1   /* CUmemGenericAllocationHandle */
#define ORPHAN_KIND_VULKAN 2 /* VkDeviceMemory */

/* An exportable allocation was created. 0, or -ENOMEM (then never charged). */
ORPHAN_HIDDEN int orphan_track(int kind, uint64_t object, uint32_t host_index, uint64_t bytes);

/* fd was exported from a tracked object: watched under the object's group,
 * assigned on its first export so that every export of it counts once.
 * 0; -ENOENT for an object not tracked (created before the library was there,
 * or imported); otherwise orphan_export_register()'s error. */
ORPHAN_HIDDEN int orphan_track_exported(int kind, uint64_t object, int fd);

/* An export the hook must refuse (R-2): fd was exported from a tracked object
 * and the fd itself could not be watched (epoll refused it). The fd is closed
 * then, and the hook fails the export. 0 when the export stands: watched; of
 * an object not tracked (imported, or created before the library was there);
 * or not watched because the registry could not take it (Q-28: let through,
 * counted and logged by the registry). */
ORPHAN_HIDDEN int orphan_export_refused(int kind, uint64_t object, int fd);

/* The object was released. An exported one's group becomes released -- from
 * now on its live exports are orphans -- and the record goes either way. No
 * lock and no system call while nothing is tracked. */
ORPHAN_HIDDEN void orphan_track_released(int kind, uint64_t object);

/* Number of tracked objects, for the tests. */
ORPHAN_HIDDEN size_t orphan_tracked(void);

/* ---- accounting side ------------------------------------------------------ */

/* 0 while nothing in this container has ever exported. After the first call
 * (which maps the registry) it costs one load and no system call. */
ORPHAN_HIDDEN int orphan_registry_active(void);

/* Sum of the released, still alive memory groups on host_index, over every
 * live process of the registry whose epoll still carries its sentinel, in
 * bytes. */
ORPHAN_HIDDEN uint64_t orphan_released_bytes(uint32_t host_index);

/* Number of fdinfo files read so far, for the tests. */
ORPHAN_HIDDEN unsigned long orphan_fdinfo_reads(void);

#endif /* VGPU_ORPHAN_H */
