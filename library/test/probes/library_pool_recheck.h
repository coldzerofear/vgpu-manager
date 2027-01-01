/* Single library and device. The fixture serializes trim, unload and lookup. */
static struct {
  CUlibrary library;
  CUcontext context;
  CUdevice device;
  int host;
  unsigned epoch;
  size_t before;
} unavailable;

static struct {
  CUlibrary library;
  unsigned revision;
  size_t usage;
} raw_sample;

static void probe_retry_usage(void) {
  if (!unavailable.library || probe_current_ctx() != unavailable.context || capture_reg_any()) return;
  size_t a, b;
  unsigned ea, eb;
  if (!pair_usage(1, unavailable.device, unavailable.host, &a, &ea) ||
      !pair_usage(1, unavailable.device, unavailable.host, &b, &eb) ||
      ea != unavailable.epoch || eb != ea || a != b || a <= unavailable.before) return;
  tentative.library = unavailable.library;
  tentative.dev = unavailable.device;
  tentative.owner = NULL;
  tentative.growth = a - unavailable.before;
  unavailable.library = NULL;
  extern void probe_raw_budget(size_t) __attribute__((weak));
  if (probe_raw_budget) probe_raw_budget(tentative.growth);
}

CUresult probe_trim(CUmemoryPool pool, size_t keep) {
  size_t before, after, verify;
  uint64_t generation = 0;
  uint64_t epoch = __atomic_load_n(&probe_free_epoch, __ATOMIC_SEQ_CST);
  if (raw_sample.library && raw_sample.library == tentative.library &&
      raw_sample.revision == probe_pool_revision && !capture_reg_any() &&
      !__atomic_load_n(&probe_active_frees, __ATOMIC_SEQ_CST) &&
      library_used_bytes(tentative.host, &before) && before == raw_sample.usage)
    generation = pool_dev_generation(pool);

  CUresult result = CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemPoolTrimTo, pool, keep);
  if (!generation || result != CUDA_SUCCESS || capture_reg_any() ||
      !library_used_bytes(tentative.host, &after) ||
      !library_used_bytes(tentative.host, &verify) || after != verify || after >= before ||
      before - after >= tentative.growth || generation != pool_dev_generation(pool) ||
      raw_sample.revision != probe_pool_revision ||
      __atomic_load_n(&probe_active_frees, __ATOMIC_SEQ_CST) ||
      epoch != __atomic_load_n(&probe_free_epoch, __ATOMIC_SEQ_CST)) return result;

  tentative.growth -= before - after;
  raw_sample.library = NULL;
  extern void probe_trimmed(size_t) __attribute__((weak));
  if (probe_trimmed) probe_trimmed(tentative.growth);
  return result;
}
