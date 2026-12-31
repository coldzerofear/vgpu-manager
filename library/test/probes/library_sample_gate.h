/* Disposable single-device experiment only. Observers schedule the peer,
 * but the hook owns the lock and decides when sampling and frees can run. */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>

static pthread_mutex_t probe_gate = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local unsigned probe_depth;
extern void probe_gate_event(int sampling, int event) __attribute__((weak));

static void probe_gate_enter(int sampling) {
  if (probe_depth++) {
    if (probe_gate_event) probe_gate_event(sampling, 3);
    return;
  }
  int rc = pthread_mutex_trylock(&probe_gate);
  if (rc == EBUSY) {
    if (probe_gate_event) probe_gate_event(sampling, 1);
    rc = pthread_mutex_lock(&probe_gate);
  }
  if (rc) abort();
  if (probe_gate_event) probe_gate_event(sampling, 2);
}

static void probe_gate_leave(int sampling) {
  if (!probe_depth) abort();
  if (probe_depth > 1) {
    --probe_depth;
    return;
  }
  if (probe_gate_event) probe_gate_event(sampling, 4);
  if (pthread_mutex_unlock(&probe_gate)) abort();
  --probe_depth;
}
