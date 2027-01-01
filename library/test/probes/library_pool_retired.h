/* One process per scenario. The peer owns two explicit pools and issues
 * legacy-family frees. Thread creation/join orders all peer mutations
 * against sampling, except the empty-pool race guarded by the lifetime lock. */
typedef struct {
  CUmemoryPool pool;
  CUdeviceptr ptr;
  size_t bytes;
  CUcontext ctx;
  int pending, retired;
  CUevent event;
} probe_block_t;

static probe_block_t probe_blocks[2];
extern void probe_retired_state(size_t) __attribute__((weak));

static CUcontext probe_current_ctx(void) {
  CUcontext ctx = NULL;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuCtxGetCurrent, &ctx) != CUDA_SUCCESS || !ctx) abort();
  return ctx;
}

static void probe_allocated(CUmemoryPool pool, CUdeviceptr ptr, size_t bytes) {
  for (int i = 0; i < 2; ++i) {
    if (!probe_blocks[i].ptr) {
      probe_blocks[i] = (probe_block_t){pool, ptr, bytes, probe_current_ctx(), 0, 0, NULL};
      return;
    }
  }
  abort();
}

static void probe_clear_block(probe_block_t *b) {
  if (b->event && CUDA_INTERNAL_CHECK(cuda_library_entry, cuEventDestroy_v2, b->event) != CUDA_SUCCESS)
    abort();
  if (b->retired && probe_retired_state) probe_retired_state(0);
  *b = (probe_block_t){0};
}

#ifdef PROBE_EVENTS
/* Thread join guarantees exclusive slot access during the post-sample. */
static CUresult probe_recheck(int fault) {
  for (int i = 0; i < 2; ++i) {
    probe_block_t *b = &probe_blocks[i];
    if (!b->event) continue;
    if (b->ctx != probe_current_ctx()) return CUDA_ERROR_INVALID_CONTEXT;
    if (capture_reg_any()) return CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED;
    CUresult r = fault ? CUDA_ERROR_UNKNOWN :
        CUDA_INTERNAL_CHECK(cuda_library_entry, cuEventQuery, b->event);
    if (r != CUDA_SUCCESS) return r;
    r = CUDA_INTERNAL_CHECK(cuda_library_entry, cuEventSynchronize, b->event);
    if (r == CUDA_SUCCESS) probe_clear_block(b);
    return r;
  }
  return CUDA_ERROR_NOT_FOUND;
}
#ifdef PROBE_AUTO
extern int probe_query_fault(void) __attribute__((weak));
static void probe_finish_events(void) {
  if (capture_reg_any()) return;
  for (int i = 0; i < 2; ++i) {
    probe_block_t *b = &probe_blocks[i];
    if (!b->event) continue;
    CUcontext owner = b->ctx, current = probe_current_ctx(), popped = NULL;
    if (owner != current && _cuCtxPushCurrent(owner) != CUDA_SUCCESS) return;
    (void)probe_recheck(probe_query_fault && probe_query_fault());
    if (owner != current && (_cuCtxPopCurrent(&popped) != CUDA_SUCCESS ||
        popped != owner || probe_current_ctx() != current)) abort();
    return; /* Only one retired allocation in this experiment. */
  }
}
#endif
extern void probe_register_check(CUresult (*check)(int)) __attribute__((weak));
#endif

static void probe_enqueued(CUdeviceptr ptr, CUstream stream) {
  (void)stream;
  for (int i = 0; i < 2; ++i) {
    probe_block_t *b = &probe_blocks[i];
    if (b->ptr == ptr && !b->pending) {
      b->ctx = probe_current_ctx();
      b->pending = 1;
#ifdef PROBE_EVENTS
      CUevent event = NULL;
      if (b->retired && !capture_reg_any() &&
          !stream_is_capturing(stream, 0) &&
          CUDA_INTERNAL_CHECK(cuda_library_entry, cuEventCreate, &event,
                              CU_EVENT_DISABLE_TIMING) == CUDA_SUCCESS) {
        if (gap_event_record(event, stream, 0) == CUDA_SUCCESS) {
          b->event = event;
#ifndef PROBE_AUTO
          if (probe_register_check) probe_register_check(probe_recheck);
#endif
        } else {
          if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuEventDestroy_v2, event) != CUDA_SUCCESS)
            abort();
        }
      }
#endif
      return;
    }
  }
}

#ifdef PROBE_CALIBRATE
/* One library, one retired block, no intervening operations except the
 * explicit drift control. Never overwrite a confirmed high-water mark. */
static struct {
  CUlibrary library;
  CUdevice dev;
  CUcontext owner;
  int host, matched;
  unsigned epoch;
  size_t growth, post, bytes;
} tentative;
static void probe_sync_sample(int after);
#ifdef PROBE_FREE_EPOCH
/* Detect overlapping ordinary frees without blocking a CUDA synchronization. */
static unsigned probe_active_frees;
static uint64_t probe_free_epoch, probe_sync_epoch;
static int probe_quiet_start;
#endif
#endif

static void probe_synced(void) {
  for (int i = 0; i < 2; ++i) {
    probe_block_t *b = &probe_blocks[i];
    if (b->pending && b->ctx == probe_current_ctx()) {
      probe_clear_block(b);
    }
  }
}

/* Only an exact one-block match can be carried across retirement. */
static probe_block_t *probe_live_block(CUmemoryPool pool) {
  probe_block_t *match = NULL;
  for (int i = 0; i < 2; ++i) {
    probe_block_t *b = &probe_blocks[i];
    if (b->pool != pool || b->retired) continue;
    if (match || b->pending) return NULL;
    match = b;
  }
  extern int probe_retire_fault(void) __attribute__((weak));
  if (!match || capture_reg_any() || (probe_retire_fault && probe_retire_fault())) return NULL;
  uint64_t held, used;
  if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemPoolGetAttribute, pool,
                          CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &held) != CUDA_SUCCESS ||
      CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemPoolGetAttribute, pool,
                          CU_MEMPOOL_ATTR_USED_MEM_CURRENT, &used) != CUDA_SUCCESS ||
      held != match->bytes || used != held) return NULL;
  return match;
}

static int probe_retired_offset(size_t *value, int post) {
  (void)post;
  for (int i = 0; i < 2; ++i) {
    probe_block_t *b = &probe_blocks[i];
    if (!b->retired) continue;
#ifdef PROBE_AUTO
    /* Only the post-sample may retain uncertain bytes in the upper estimate. */
    if (post && b->pending) continue;
#endif
    if (b->pending || b->bytes > SIZE_MAX - *value) return 0;
    *value += b->bytes;
  }
  return 1;
}
