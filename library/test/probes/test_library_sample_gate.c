/* Run without CUDA. The barrier must be reached while both gates are held. */
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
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

/* Eight workers contend with the opposite operation. Stop the workload
 * after two seconds so a starved waiter can report failure and unwind. */
static atomic_int stopped, ready;
static int load_sampling;
static struct timespec start;

static long elapsed_ms(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now)) abort();
  return ((now.tv_sec - start.tv_sec) * 1000000000LL + now.tv_nsec - start.tv_nsec) / 1000000LL;
}

static void *load_worker(void *unused) {
  (void)unused;
  int first = 1;
  while (!atomic_load(&stopped)) {
    probe_gate_enter(0, load_sampling);
    if (first) {
      atomic_fetch_add(&ready, 1);
      first = 0;
    }
    usleep(1000);
    probe_gate_leave(0, load_sampling);
  }
  return NULL;
}

static void *watchdog(void *unused) {
  (void)unused;
  while (!atomic_load(&stopped) && elapsed_ms() < 2000) usleep(1000);
  atomic_store(&stopped, 1);
  return NULL;
}

static int check_pressure(int sampling) {
  load_sampling = !sampling;
  atomic_store(&ready, 0);
  atomic_store(&stopped, 0);
  pthread_t workers[8], timer;
  for (int i = 0; i < 8; ++i) {
    if (pthread_create(&workers[i], NULL, load_worker, NULL)) abort();
  }
  while (atomic_load(&ready) != 8) usleep(100);
  if (clock_gettime(CLOCK_MONOTONIC, &start)) abort();
  if (pthread_create(&timer, NULL, watchdog, NULL)) abort();
  probe_gate_enter(0, sampling);
  long waited = elapsed_ms();
  int expired = atomic_exchange(&stopped, 1);
  probe_gate_leave(0, sampling);
  for (int i = 0; i < 8; ++i) {
    if (pthread_join(workers[i], NULL)) abort();
  }
  if (pthread_join(timer, NULL)) abort();
  printf("%s wait_ms=%ld watchdog=%d\n", sampling ? "sample" : "free", waited, expired);
  return expired || waited >= 2000;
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
  int failed = check_pressure(1);
  failed |= check_pressure(0);
  if (failed) return 2;
  puts("PASS: 400 overlaps, shared frees and independent device slots");
  return 0;
}
