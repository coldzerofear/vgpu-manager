/* Disposable single-device fixture. Only the two registered pools belong
 * to this experiment. Keep slot pointers inside the table critical section. */
#include <errno.h>
static pthread_rwlock_t probe_pool_lifetime = PTHREAD_RWLOCK_INITIALIZER;
static unsigned probe_pool_revision;
/* Structural changes always invalidate an individual read pair. Only a
 * verified zero retirement can preserve the interval across two pairs. */
static unsigned probe_cost_revision;

static int probe_pool_empty(CUmemoryPool pool) {
  extern int probe_retire_fault(void) __attribute__((weak));
  uint64_t held, used;
  if (capture_reg_any() || (probe_retire_fault && probe_retire_fault())) return 0;
  return CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemPoolGetAttribute, pool,
                             CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &held) == CUDA_SUCCESS &&
         CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemPoolGetAttribute, pool,
                             CU_MEMPOOL_ATTR_USED_MEM_CURRENT, &used) == CUDA_SUCCESS &&
         !held && !used;
}
extern void probe_pool_event(int) __attribute__((weak));

static void probe_destroy_enter(void) {
  int rc = pthread_rwlock_trywrlock(&probe_pool_lifetime);
  if (rc == EBUSY) {
    if (probe_pool_event) probe_pool_event(1);
    rc = pthread_rwlock_wrlock(&probe_pool_lifetime);
  }
  if (rc) abort();
}

static int probe_registry_snapshot(CUdevice dev, size_t values[2], unsigned *epoch, unsigned *cost_epoch) {
  extern int probe_pool_fault(size_t *) __attribute__((weak));
  CUmemoryPool handles[2];
  size_t count = 0;
  int ok = 1;
  if (capture_reg_any()) return 0;
  if (pthread_rwlock_rdlock(&probe_pool_lifetime)) abort();
  pthread_mutex_lock(&g_pool_dev_lock);
  *epoch = probe_pool_revision;
  *cost_epoch = probe_cost_revision;
  for (size_t i = 0; i < g_pool_dev.capacity; ++i) {
    pool_dev_t *e = (pool_dev_t *)slot_table_cell(&g_pool_dev, i);
    if (!e->h.key || e->dev != dev) continue;
    if (count == 2) {
      ok = 0;
      break;
    }
    handles[count++] = (CUmemoryPool)e->h.key;
  }
  pthread_mutex_unlock(&g_pool_dev_lock);

  if (probe_pool_event) probe_pool_event(0);
  values[0] = values[1] = 0;
  for (size_t i = 0; ok && i < count; ++i) {
    uint64_t bytes;
    if (CUDA_INTERNAL_CHECK(cuda_library_entry, cuMemPoolGetAttribute, handles[i],
                            CU_MEMPOOL_ATTR_RESERVED_MEM_CURRENT, &bytes) != CUDA_SUCCESS ||
        bytes > SIZE_MAX) {
      ok = 0;
      break;
    }
    values[i] = (size_t)bytes;
  }
  pthread_mutex_lock(&g_pool_dev_lock);
  ok = ok && count && *epoch == probe_pool_revision;
  pthread_mutex_unlock(&g_pool_dev_lock);
  if (pthread_rwlock_unlock(&probe_pool_lifetime)) abort();
  if (probe_pool_event) probe_pool_event(2);
  return ok && probe_pool_fault && probe_pool_fault(values);
}
