/* Run without CUDA. The barrier must be reached while both gates are held. */
#include <stdio.h>
#include <unistd.h>
#include "library_sample_gate.h"

static pthread_barrier_t overlap;
static int peer_device, peer_sampling;

static void meet(void) {
  int rc = pthread_barrier_wait(&overlap);
  if (rc && rc != PTHREAD_BARRIER_SERIAL_THREAD) abort();
}

static void *peer(void *unused) {
  (void)unused;
  probe_gate_enter(peer_device, peer_sampling);
  meet();
  probe_gate_leave(peer_device, peer_sampling);
  return NULL;
}

static void check_overlap(int sampling, int device, int other_sampling) {
  pthread_t worker;
  peer_device = device;
  peer_sampling = other_sampling;
  probe_gate_enter(0, sampling);
  if (pthread_create(&worker, NULL, peer, NULL)) abort();
  meet();
  probe_gate_leave(0, sampling);
  if (pthread_join(worker, NULL)) abort();
}

int main(void) {
  alarm(15);
  if (pthread_barrier_init(&overlap, NULL, 2)) abort();
  for (int i = 0; i < 100; ++i) {
    check_overlap(0, 0, 0);
    check_overlap(1, 1, 0);
    check_overlap(1, 1, 1);
    check_overlap(0, 1, 1);
  }
  if (pthread_barrier_destroy(&overlap)) abort();
  puts("PASS: 400 overlaps, shared frees and independent device slots");
  return 0;
}
