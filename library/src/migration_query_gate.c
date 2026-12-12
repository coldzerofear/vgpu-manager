/* SPDX-License-Identifier: Apache-2.0 */
#include <limits.h>
#include <stdatomic.h>

#include "include/migration_query_gate.h"

/* The high bit closes entry. The other bits count outstanding queries.
 * Keeping both in one word closes the race between admitting a reader and
 * seeing a drained gate, including the transition from normal operation. */
#define QUERY_CLOSED (UINT_MAX ^ (UINT_MAX >> 1))
static atomic_uint query_state;
static _Thread_local unsigned int query_depth;

bool vgpu_memory_query_close(void) {
  unsigned int previous = atomic_fetch_or_explicit(&query_state, QUERY_CLOSED, memory_order_acq_rel);
  return (previous & ~QUERY_CLOSED) == 0;
}

bool vgpu_memory_query_open(void) {
  unsigned int expected = QUERY_CLOSED;
  return atomic_compare_exchange_strong_explicit(&query_state, &expected, 0,
                                                 memory_order_release, memory_order_relaxed);
}

bool vgpu_memory_query_enter(void) {
  if (query_depth) {
    query_depth++;
    return true;
  }
  unsigned int current = atomic_load_explicit(&query_state, memory_order_relaxed);
  while (current < QUERY_CLOSED - 1) {
    if (atomic_compare_exchange_weak_explicit(&query_state, &current, current + 1,
                                              memory_order_acquire, memory_order_relaxed)) {
      query_depth = 1;
      return true;
    }
  }
  return false;
}

void vgpu_memory_query_leave(void *unused) {
  (void)unused;
  if (--query_depth == 0) atomic_fetch_sub_explicit(&query_state, 1, memory_order_release);
}

void vgpu_memory_query_after_fork(void) {
  /* Other threads and their queries exist only in the parent. Keep a closed
   * child closed until its control path can establish a safe binding. */
  unsigned int previous = atomic_load_explicit(&query_state, memory_order_relaxed);
  atomic_store_explicit(&query_state, (previous & QUERY_CLOSED) | (query_depth != 0), memory_order_relaxed);
}
