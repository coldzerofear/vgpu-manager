/* Disposable hook experiment. Device ordinals here are process-local. */
#include <stdint.h>
#include <pthread.h>
#include <stdlib.h>

#define PROBE_DEVICE_COUNT 64
typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  uint64_t next, serving;
  unsigned frees;
  int sampling;
} probe_device_gate_t;

static probe_device_gate_t probe_gates[PROBE_DEVICE_COUNT];
static pthread_once_t probe_once = PTHREAD_ONCE_INIT;
static _Thread_local unsigned probe_depth[PROBE_DEVICE_COUNT];
extern void probe_gate_event(int sampling, int event) __attribute__((weak));

static void probe_init_gates(void) {
  for (int i = 0; i < PROBE_DEVICE_COUNT; ++i) {
    if (pthread_mutex_init(&probe_gates[i].mutex, NULL)) abort();
    if (pthread_cond_init(&probe_gates[i].changed, NULL)) abort();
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
  probe_device_gate_t *gate = &probe_gates[device];
  if (pthread_mutex_lock(&gate->mutex)) abort();
  uint64_t ticket = gate->next++;
  int notified = 0;
  while (ticket != gate->serving || gate->sampling || (sampling && gate->frees)) {
    if (!notified && probe_gate_event) {
      notified = 1;
      if (pthread_mutex_unlock(&gate->mutex)) abort();
      probe_gate_event(sampling, 1);
      if (pthread_mutex_lock(&gate->mutex)) abort();
      continue;
    }
    if (pthread_cond_wait(&gate->changed, &gate->mutex)) abort();
  }
  /* Advance on admission so consecutive frees may overlap. A queued
   * sample stops later frees, and later samples cannot pass a free. */
  ++gate->serving;
  if (sampling) gate->sampling = 1;
  else ++gate->frees;
  if (!sampling && gate->next != gate->serving && pthread_cond_broadcast(&gate->changed)) abort();
  if (pthread_mutex_unlock(&gate->mutex)) abort();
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
  probe_device_gate_t *gate = &probe_gates[device];
  if (pthread_mutex_lock(&gate->mutex)) abort();
  if (sampling) {
    if (!gate->sampling) abort();
    gate->sampling = 0;
  } else {
    if (!gate->frees) abort();
    --gate->frees;
  }
  if (!gate->frees && gate->next != gate->serving && pthread_cond_broadcast(&gate->changed)) abort();
  if (pthread_mutex_unlock(&gate->mutex)) abort();
  probe_depth[device] = 0;
}
