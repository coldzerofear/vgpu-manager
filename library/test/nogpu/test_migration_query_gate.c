/* SPDX-License-Identifier: Apache-2.0 */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "include/migration_query_gate.h"

#define REQUIRE(condition) do {                                    \
  if (!(condition)) {                                              \
    fprintf(stderr, "line %d: %s failed\n", __LINE__, #condition);   \
    abort();                                                       \
  }                                                                \
} while (0)

static pthread_barrier_t entered;
static int blocking_pipe[2];
static int binding_generation;

static void *query(void *arg) {
  (void)arg;
  REQUIRE(vgpu_memory_query_enter());
  pthread_cleanup_push(vgpu_memory_query_leave, NULL);
  (void)pthread_barrier_wait(&entered);
  char byte;
  REQUIRE(read(blocking_pipe[0], &byte, 1) == 1);
  pthread_cleanup_pop(1);
  return NULL;
}

static void *try_closed_query(void *arg) {
  (void)arg;
  REQUIRE(!vgpu_memory_query_enter());
  return NULL;
}

static void *query_new_generation(void *arg) {
  (void)arg;
  while (!vgpu_memory_query_enter()) sched_yield();
  REQUIRE(binding_generation == 2);
  vgpu_memory_query_leave(NULL);
  return NULL;
}

int main(void) {
  REQUIRE(pipe(blocking_pipe) == 0);
  REQUIRE(pthread_barrier_init(&entered, NULL, 2) == 0);
  pthread_t reader;
  REQUIRE(pthread_create(&reader, NULL, query, NULL) == 0);
  (void)pthread_barrier_wait(&entered);

  puts("close rejects new queries and waits for the in-flight reader");
  REQUIRE(!vgpu_memory_query_close());
  REQUIRE(!vgpu_memory_query_enter());
  REQUIRE(!vgpu_memory_query_open());

  puts("fork drops readers from other threads and preserves the closed gate");
  pid_t child = fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    vgpu_memory_query_after_fork();
    REQUIRE(!vgpu_memory_query_enter());
    REQUIRE(vgpu_memory_query_close());
    REQUIRE(vgpu_memory_query_open());
    _exit(0);
  }
  int status;
  REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  REQUIRE(!vgpu_memory_query_close());

  puts("cancelled query releases its reader, and reopen publishes control writes");
  REQUIRE(pthread_cancel(reader) == 0);
  void *result;
  REQUIRE(pthread_join(reader, &result) == 0 && result == PTHREAD_CANCELED);
  REQUIRE(vgpu_memory_query_close());
  REQUIRE(pthread_create(&reader, NULL, query_new_generation, NULL) == 0);
  binding_generation = 2;
  REQUIRE(vgpu_memory_query_open());
  REQUIRE(pthread_join(reader, NULL) == 0);

  puts("nested queries stay on the same side of the gate");
  REQUIRE(vgpu_memory_query_enter());
  REQUIRE(!vgpu_memory_query_close());
  REQUIRE(vgpu_memory_query_enter());
  REQUIRE(pthread_create(&reader, NULL, try_closed_query, NULL) == 0);
  REQUIRE(pthread_join(reader, NULL) == 0);
  vgpu_memory_query_leave(NULL);
  REQUIRE(!vgpu_memory_query_close());
  vgpu_memory_query_after_fork(); /* the forking thread itself holds the query */
  REQUIRE(!vgpu_memory_query_close());
  vgpu_memory_query_leave(NULL);
  REQUIRE(vgpu_memory_query_close());
  REQUIRE(vgpu_memory_query_open());
  REQUIRE(pthread_barrier_destroy(&entered) == 0);
  close(blocking_pipe[0]);
  close(blocking_pipe[1]);
  return 0;
}
