/* Disposable hook experiment. Device ordinals here are process-local. */
#include <pthread.h>
#include <stdlib.h>

#define PROBE_DEVICE_COUNT 64
typedef struct probe_waiter {
  struct probe_waiter *prev, *next;
  int device, unlocked;
} probe_waiter_t;

typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t changed;
  probe_waiter_t *head, *tail;
  unsigned frees;
  int sampling;
} probe_device_gate_t;

static probe_device_gate_t probe_gates[PROBE_DEVICE_COUNT];
static pthread_once_t probe_once = PTHREAD_ONCE_INIT;
static _Thread_local unsigned probe_depth[PROBE_DEVICE_COUNT];
extern void probe_gate_event(int sampling, int event) __attribute__((weak));

static pthread_key_t probe_owner_key;
static _Thread_local int probe_sample_owner[PROBE_DEVICE_COUNT];

static void probe_release_slot(int device) {
  probe_device_gate_t *gate = &probe_gates[device];
  if (pthread_mutex_lock(&gate->mutex)) abort();
  if (probe_sample_owner[device]) {
    if (!gate->sampling) abort();
    gate->sampling = 0;
  } else {
    if (!gate->frees) abort();
    --gate->frees;
  }
  probe_depth[device] = 0;
  if (!gate->frees && gate->head && pthread_cond_broadcast(&gate->changed)) abort();
  if (pthread_mutex_unlock(&gate->mutex)) abort();
}

/* One admission per device, even when a nested free has not returned. */
static void probe_owner_exit(void *unused) {
  (void)unused;
  for (int i = 0; i < PROBE_DEVICE_COUNT; ++i) {
    if (probe_depth[i]) probe_release_slot(i);
  }
}

static void probe_unlink(probe_device_gate_t *gate, probe_waiter_t *w) {
  if (w->prev) w->prev->next = w->next;
  else gate->head = w->next;
  if (w->next) w->next->prev = w->prev;
  else gate->tail = w->prev;
}

/* A cancelled condition wait holds the mutex again. The observer runs
 * outside the mutex and may itself contain a cancellation point. */
static void probe_cancel_wait(void *arg) {
  probe_waiter_t *w = arg;
  probe_device_gate_t *gate = &probe_gates[w->device];
  if (w->unlocked && pthread_mutex_lock(&gate->mutex)) abort();
  probe_unlink(gate, w);
  if (gate->head && pthread_cond_broadcast(&gate->changed)) abort();
  if (pthread_mutex_unlock(&gate->mutex)) abort();
}

static void probe_init_gates(void) {
  if (pthread_key_create(&probe_owner_key, probe_owner_exit)) abort();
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
  probe_waiter_t waiter = {.prev = gate->tail, .device = device};
  if (gate->tail) gate->tail->next = &waiter;
  else gate->head = &waiter;
  gate->tail = &waiter;
  pthread_cleanup_push(probe_cancel_wait, &waiter);
  int notified = 0;
  while (gate->head != &waiter || gate->sampling || (sampling && gate->frees)) {
    if (!notified && probe_gate_event) {
      notified = 1;
      if (pthread_mutex_unlock(&gate->mutex)) abort();
      waiter.unlocked = 1;
      probe_gate_event(sampling, 1);
      if (pthread_mutex_lock(&gate->mutex)) abort();
      waiter.unlocked = 0;
      continue;
    }
    if (pthread_cond_wait(&gate->changed, &gate->mutex)) abort();
  }
  /* Advance on admission so consecutive frees may overlap. A queued
   * sample stops later frees, and later samples cannot pass a free. */
  pthread_cleanup_pop(0);
  probe_unlink(gate, &waiter);
  if (sampling) gate->sampling = 1;
  else ++gate->frees;
  if (!sampling && gate->head && pthread_cond_broadcast(&gate->changed)) abort();
  if (pthread_mutex_unlock(&gate->mutex)) abort();
  probe_sample_owner[device] = sampling;
  probe_depth[device] = 1;
  if (pthread_setspecific(probe_owner_key, probe_gates)) abort();
  if (probe_gate_event) probe_gate_event(sampling, 2);
}

static void probe_gate_leave(int device, int sampling) {
  if ((unsigned)device >= PROBE_DEVICE_COUNT || !probe_depth[device]) abort();
  if (probe_depth[device] > 1) {
    --probe_depth[device];
    return;
  }
  if (probe_gate_event) probe_gate_event(sampling, 4);
  probe_release_slot(device);
}
