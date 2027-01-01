/* One process per scenario. The peer owns two explicit pools and issues
 * default-stream frees. Thread creation/join orders all peer mutations
 * against sampling, except the empty-pool race guarded by the lifetime lock. */
typedef struct {
  CUmemoryPool pool;
  CUdeviceptr ptr;
  size_t bytes;
  CUcontext ctx;
  int pending, retired;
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
      probe_blocks[i] = (probe_block_t){pool, ptr, bytes, probe_current_ctx(), 0, 0};
      return;
    }
  }
  abort();
}

static void probe_enqueued(CUdeviceptr ptr) {
  for (int i = 0; i < 2; ++i) {
    probe_block_t *b = &probe_blocks[i];
    if (b->ptr == ptr && !b->pending) {
      b->ctx = probe_current_ctx();
      b->pending = 1;
      return;
    }
  }
}

static void probe_synced(void) {
  for (int i = 0; i < 2; ++i) {
    probe_block_t *b = &probe_blocks[i];
    if (b->pending && b->ctx == probe_current_ctx()) {
      if (b->retired && probe_retired_state) probe_retired_state(0);
      *b = (probe_block_t){0};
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

static int probe_retired_offset(size_t *value) {
  for (int i = 0; i < 2; ++i) {
    probe_block_t *b = &probe_blocks[i];
    if (!b->retired) continue;
    if (b->pending || b->bytes > SIZE_MAX - *value) return 0;
    *value += b->bytes;
  }
  return 1;
}
