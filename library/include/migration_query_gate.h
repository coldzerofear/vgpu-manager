/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VGPU_MIGRATION_QUERY_GATE_H
#define VGPU_MIGRATION_QUERY_GATE_H

#include <stdbool.h>

/* Covers the first CUDA/NVML memory-query wrappers. The migration controller
 * must serialize close, binding installation and open. Close always prevents
 * new entries and reports whether existing queries have drained. Only install
 * the new binding after close reports success. */
bool vgpu_memory_query_close(void);
bool vgpu_memory_query_open(void);
bool vgpu_memory_query_enter(void);
void vgpu_memory_query_leave(void *unused);
void vgpu_memory_query_after_fork(void);

#endif
