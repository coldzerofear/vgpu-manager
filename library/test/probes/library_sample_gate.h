/* Disposable hook experiment. Device ordinals here are process-local. */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>

#define PROBE_DEVICE_COUNT 64
static pthread_rwlock_t probe_gates[PROBE_DEVICE_COUNT];
static pthread_once_t probe_once = PTHREAD_ONCE_INIT;
static _Thread_local unsigned probe_depth[PROBE_DEVICE_COUNT];
extern void probe_gate_event(int sampling, int event) __attribute__((weak));

static void probe_init_gates(void) {
  for (int i = 0; i < PROBE_DEVICE_COUNT; ++i) {
    if (pthread_rwlock_init(&probe_gates[i], NULL)) abort();
  }
}

/* Sampling requires exclusive access. Independent frees share the gate. */
static void probe_gate_enter(int device, int sampling) {
  if ((unsigned)device >= PROBE_DEVICE_COUNT) abort();
  if (pthread_once(&probe_once, probe_init_gates)) abort();
  if (probe_depth[device]) {
    /* Never silently upgrade a nested free to an exclusive sample. */
    if (sampling) abort();
    ++probe_depth[device];
    if (probe_gate_event) probe_gate_event(sampling, 3);
    return;
  }
  pthread_rwlock_t *gate = &probe_gates[device];
  int rc = sampling ? pthread_rwlock_trywrlock(gate) : pthread_rwlock_tryrdlock(gate);
  if (rc == EBUSY) {
    if (probe_gate_event) probe_gate_event(sampling, 1);
    rc = sampling ? pthread_rwlock_wrlock(gate) : pthread_rwlock_rdlock(gate);
  }
  if (rc) abort();
  probe_depth[device] = 1;
  if (probe_gate_event) probe_gate_event(sampling, 2);
}

static void probe_gate_leave(int device, int sampling) {
  if ((unsigned)device >= PROBE_DEVICE_COUNT || !probe_depth[device]) abort();
  if (probe_depth[device] > 1) {
    --probe_depth[device];
    return;
  }
  if (probe_gate_event) probe_gate_event(sampling, 4);
  if (pthread_rwlock_unlock(&probe_gates[device])) abort();
  probe_depth[device] = 0;
}
