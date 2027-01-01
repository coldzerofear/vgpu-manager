/* Exercise deferred cancellation with the gate still occupied. */
#include <semaphore.h>
#include <stdio.h>
#include <unistd.h>
#include "library_sample_gate.h"

static sem_t queued, acquired, parked;
static _Thread_local int role;
static int sampling;

void probe_gate_event(int sample, int event) {
  (void)sample;
  if (role && event == 1) {
    if (sem_post(&queued)) abort();
    if (role == 2 && sem_wait(&parked)) abort();
  }
}

static void *waiter(void *park) {
  role = park ? 2 : 1;
  probe_gate_enter(0, sampling);
  probe_gate_leave(0, sampling);
  return NULL;
}

static void cancel_and_join(pthread_t thread) {
  void *result;
  if (pthread_cancel(thread) || pthread_join(thread, &result)) abort();
  if (result != PTHREAD_CANCELED) abort();
}

static void check_queue(int victim) {
  pthread_t threads[3];
  probe_gate_enter(0, 1);
  for (int i = 0; i < 3; ++i) {
    void *park = i == victim && victim == 1 ? &parked : NULL;
    if (pthread_create(&threads[i], NULL, waiter, park) || sem_wait(&queued)) abort();
  }
  cancel_and_join(threads[victim]);
  probe_gate_leave(0, 1);
  for (int i = 0; i < 3; ++i) {
    if (i != victim && pthread_join(threads[i], NULL)) abort();
  }
  probe_device_gate_t *gate = &probe_gates[0];
  if (pthread_mutex_trylock(&gate->mutex)) abort();
  if (gate->head || gate->tail || gate->frees || gate->sampling) abort();
  if (pthread_mutex_unlock(&gate->mutex)) abort();
}

static void *owner(void *exit_now) {
  probe_gate_enter(0, sampling);
  probe_gate_enter(0, 0);
  probe_gate_enter(1, !sampling);
  if (exit_now) pthread_exit(NULL);
  if (sem_post(&acquired) || sem_wait(&parked)) abort();
  abort();
}

static void check_owner(int exit_now) {
  pthread_t thread;
  if (pthread_create(&thread, NULL, owner, exit_now ? &thread : NULL)) abort();
  if (exit_now) {
    if (pthread_join(thread, NULL)) abort();
  } else {
    if (sem_wait(&acquired)) abort();
    cancel_and_join(thread);
  }
  for (int i = 0; i < 2; ++i) {
    probe_gate_enter(i, 1);
    probe_gate_leave(i, 1);
  }
}

int main(void) {
  alarm(15);
  if (sem_init(&queued, 0, 0) || sem_init(&acquired, 0, 0) || sem_init(&parked, 0, 0)) abort();
  for (sampling = 0; sampling <= 1; ++sampling) {
    for (int i = 0; i < 20; ++i) {
      for (int victim = 0; victim < 3; ++victim) check_queue(victim);
      check_owner(0);
      check_owner(1);
    }
  }
  if (sem_destroy(&queued) || sem_destroy(&acquired) || sem_destroy(&parked)) abort();
  puts("PASS: 120 queued cancellations and 80 owner exits");
  return 0;
}
