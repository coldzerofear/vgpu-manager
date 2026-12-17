/* Multi-process checks for the sm_node shared token bucket. No GPU, no CUDA.
 *
 * Covers what cannot be established by reading the code:
 *   [0] the region ABI is the size and shape hook.h declares.
 *   [1] N processes CASing one MAP_SHARED counter lose no updates -- the
 *       container cannot over-launch by racing.
 *   [2] the refill election admits at most one winner per period, so N
 *       watchers cannot supply the bucket N times over.
 *   [3] sampling ownership is exclusive per device, independent between
 *       devices, and passes to a standby when the owner dies.
 *   [4] fork() shares the lock's open file description -- asserted to be REAL,
 *       so the close in child_after_fork cannot be removed as redundant.
 *   [5] the owner wins refills, without the refill RATE collapsing.
 *   [6] the staleness limit follows the owner's real cadence, so a
 *       slow-but-alive owner is not mistaken for a stopped one.
 *   [7] the refill mark measures consumption exactly when the winner is a
 *       different process every cycle, drains included.
 *
 * Run via `make test` (which builds and runs this first) or `make test-nogpu`.
 */
#include "hook.h"

#include <sys/mman.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#define CAS_(p, o, n) __sync_bool_compare_and_swap((p), (o), (n))
#define NOMINAL_PERIOD_NS   (100LL * 1000000LL)
#define SM_REFILL_PERIOD_NS (NOMINAL_PERIOD_NS * 9 / 10)

static int64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static sm_node_region_t *map_region(const char *path) {
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) { perror("open"); exit(1); }
  if (ftruncate(fd, SM_NODE_FILE_SIZE) != 0) { perror("ftruncate"); exit(1); }
  void *p = mmap(NULL, SM_NODE_FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) { perror("mmap"); exit(1); }
  close(fd);
  return (sm_node_region_t *)p;
}

/* ---- 1. no lost updates across processes ------------------------------- */
static int test_no_lost_tokens(sm_node_region_t *r) {
  const int   NPROC = 8;
  const int   ITERS = 400000;
  const int64_t KERNEL = 3;
  const int64_t START = (int64_t)NPROC * ITERS * KERNEL;

  volatile int64_t *bucket = (volatile int64_t *)&r->devices[0].cur_cuda_cores;
  *bucket = START;

  /* Start barrier. Without it the children run essentially serially -- fork is
   * sequential and the loop is short -- so the counter is never actually
   * contended and the test would pass even with a non-atomic deduction.
   * (Verified: it did.) Every child must be spinning before any of them
   * deducts, or this measures nothing. */
  int32_t *go = &r->devices[0].excl_streak;
  __atomic_store_n(go, 0, __ATOMIC_RELAXED);

  for (int i = 0; i < NPROC; i++) {
    pid_t pid = fork();
    if (pid == 0) {
      while (__atomic_load_n(go, __ATOMIC_ACQUIRE) == 0) { /* spin */ }
      for (int k = 0; k < ITERS; k++) {
        int64_t before, after;
        do {                      /* mirrors rate_limiter's deduction loop */
          before = *bucket;
          after  = before - KERNEL;
        } while (!CAS_(bucket, before, after));
      }
      _exit(0);
    }
    if (pid < 0) { perror("fork"); return 1; }
  }
  usleep(50000);                                  /* let every child reach the spin */
  __atomic_store_n(go, 1, __ATOMIC_RELEASE);      /* release them together */
  for (int i = 0; i < NPROC; i++) wait(NULL);

  int64_t expect = START - (int64_t)NPROC * ITERS * KERNEL;
  printf("  [1] %d procs x %d deductions: bucket=%ld expect=%ld -> %s\n",
         NPROC, ITERS, (long)*bucket, (long)expect,
         (*bucket == expect) ? "PASS" : "FAIL");
  return (*bucket == expect) ? 0 : 1;
}

/* ---- 2. election admits one winner per period -------------------------- */
static int test_election_single_winner(sm_node_region_t *r) {
  const int NPROC = 8;
  const int64_t RUN_NS = 900LL * 1000000LL;      /* ~10 periods */

  int64_t *stamp = &r->devices[1].last_refill_ns;
  /* Shared win counter, incremented atomically by every winner. */
  int64_t *wins  = &r->devices[2].cur_cuda_cores;
  __atomic_store_n(stamp, mono_ns(), __ATOMIC_RELAXED);
  __atomic_store_n(wins, 0, __ATOMIC_RELAXED);

  int64_t deadline = mono_ns() + RUN_NS;
  for (int i = 0; i < NPROC; i++) {
    pid_t pid = fork();
    if (pid == 0) {
      while (mono_ns() < deadline) {
        /* mirrors sm_try_claim_refill() */
        int64_t last = __atomic_load_n(stamp, __ATOMIC_RELAXED);
        int64_t now  = mono_ns();
        if (now - last >= SM_REFILL_PERIOD_NS && CAS_(stamp, last, now)) {
          __atomic_add_fetch(wins, 1, __ATOMIC_RELAXED);
        }
      }
      _exit(0);
    }
    if (pid < 0) { perror("fork"); return 1; }
  }
  for (int i = 0; i < NPROC; i++) wait(NULL);

  int64_t got = __atomic_load_n(wins, __ATOMIC_RELAXED);
  int64_t max_allowed = RUN_NS / SM_REFILL_PERIOD_NS + 1;
  /* Lower bound: the election must not starve the bucket either. */
  int64_t min_expected = RUN_NS / SM_REFILL_PERIOD_NS - 1;
  int ok = (got <= max_allowed) && (got >= min_expected);
  printf("  [2] %d procs hammering election for %ldms: wins=%ld allowed=[%ld..%ld] -> %s\n",
         NPROC, (long)(RUN_NS / 1000000), (long)got,
         (long)min_expected, (long)max_allowed, ok ? "PASS" : "FAIL");
  return ok ? 0 : 1;
}

#ifndef F_OFD_SETLK
#define F_OFD_SETLK 37
#endif

static int try_lock_byte(int fd, int byte) {
  struct flock fl;
  memset(&fl, 0, sizeof(fl));
  fl.l_type = F_WRLCK; fl.l_whence = SEEK_SET; fl.l_start = byte; fl.l_len = 1;
  return fcntl(fd, F_OFD_SETLK, &fl) == 0;
}

/* ---- 3. one sampling owner per device, and takeover when it dies -------- */
static int test_sampling_ownership(const char *lockpath) {
  int fd = open(lockpath, O_RDWR | O_CREAT, 0644);
  if (fd < 0) { perror("open lock"); return 1; }

  pid_t owner = fork();
  if (owner == 0) {
    int f = open(lockpath, O_RDWR);
    if (!try_lock_byte(f, 0)) _exit(2);
    usleep(400000);
    _exit(0);                      /* exit releases the lock via the kernel */
  }
  usleep(150000);                  /* let the owner take it */

  int denied_while_alive = !try_lock_byte(fd, 0);
  int other_device_free  = try_lock_byte(fd, 5);   /* per-device independence */

  int st = 0;
  waitpid(owner, &st, 0);
  usleep(50000);
  int acquired_after_death = try_lock_byte(fd, 0);

  int ok = denied_while_alive && other_device_free && acquired_after_death;
  printf("  [3] ownership: denied-while-owner-alive=%d other-device-free=%d "
         "took-over-after-death=%d -> %s\n",
         denied_while_alive, other_device_free, acquired_after_death,
         ok ? "PASS" : "FAIL");
  close(fd);
  return ok ? 0 : 1;
}

/* ---- 4. fork() shares the lock's open file description ------------------
 * This is the hazard child_after_fork() exists to defuse: an OFD lock belongs
 * to the description, not the process, so a forked child keeps its parent's
 * lock alive after the parent dies -- and no standby can ever take over. The
 * test asserts the hazard is REAL, so the close in child_after_fork can never
 * be "cleaned up" by someone who thinks it is redundant. */
static int test_fork_keeps_lock_alive(const char *lockpath) {
  pid_t owner = fork();
  if (owner == 0) {
    int f = open(lockpath, O_RDWR);
    if (!try_lock_byte(f, 2)) _exit(2);
    pid_t kid = fork();
    if (kid == 0) {
      usleep(700000);              /* keeps the INHERITED fd open */
      _exit(0);
    }
    _exit(0);                      /* owner dies immediately */
  }
  int st = 0;
  waitpid(owner, &st, 0);
  usleep(200000);                  /* owner is gone; grandchild still holds fd */

  int fd = open(lockpath, O_RDWR);
  int still_held = !try_lock_byte(fd, 2);
  usleep(700000);                  /* grandchild exits, dropping the last ref */
  int free_after = try_lock_byte(fd, 2);

  int ok = still_held && free_after;
  printf("  [4] fork hazard: lock-outlives-dead-owner=%d released-once-child-exits=%d"
         " -> %s%s\n", still_held, free_after, ok ? "PASS" : "FAIL",
         still_held ? "  (hazard confirmed: child_after_fork MUST close this fd)" : "");
  close(fd);
  return ok ? 0 : 1;
}

/* ---- 5. the owner wins refills; standbys stay a backstop ----------------
 * Mirrors sm_try_claim_refill's asymmetric thresholds. Two properties matter
 * and they pull in opposite directions, which is why both are asserted:
 *   - the owner should win essentially every refill (that is the point), and
 *   - the refill RATE must not drop, or the bucket starves.
 * The second is the one that catches the subtle failure: if no process holds
 * the 1x ticket, everyone waits 2x and the container is refilled half as
 * often, which looks like nothing at all until throughput drops. */
static int test_owner_wins_refill(sm_node_region_t *r) {
  const int64_t RUN_NS = 900LL * 1000000LL;
  const int64_t STANDBY_PERIOD_NS = 2 * SM_REFILL_PERIOD_NS;

  int64_t *stamp = &r->devices[3].last_refill_ns;
  int64_t *owner_wins = &r->devices[3].share;
  int64_t *standby_wins = &r->devices[4].share;
  __atomic_store_n(stamp, mono_ns(), __ATOMIC_RELAXED);
  __atomic_store_n(owner_wins, 0, __ATOMIC_RELAXED);
  __atomic_store_n(standby_wins, 0, __ATOMIC_RELAXED);

  int64_t deadline = mono_ns() + RUN_NS;
  for (int i = 0; i < 4; i++) {
    pid_t pid = fork();
    if (pid == 0) {
      int is_owner = (i == 0);
      int64_t threshold = is_owner ? SM_REFILL_PERIOD_NS : STANDBY_PERIOD_NS;
      /* Give the OWNER the latest phase deliberately. If the owner started
       * first it would win on timing alone and this test would pass even with
       * the asymmetry removed -- verified: it did. Starting it last means the
       * only reason it can win is the lower threshold, so removing the
       * asymmetry makes a standby win and the assertion below fails. */
      usleep((useconds_t)((3 - i) * 25000));
      while (mono_ns() < deadline) {
        int64_t last = __atomic_load_n(stamp, __ATOMIC_RELAXED);
        int64_t now = mono_ns();
        if (now - last >= threshold && CAS_(stamp, last, now)) {
          __atomic_add_fetch(is_owner ? owner_wins : standby_wins, 1, __ATOMIC_RELAXED);
        }
        usleep(50000);             /* poll well under the threshold so the
                                    * owner reliably claims at its own cadence
                                    * rather than aliasing against it */
      }
      _exit(0);
    }
    if (pid < 0) { perror("fork"); return 1; }
  }
  for (int i = 0; i < 4; i++) wait(NULL);

  int64_t owned = __atomic_load_n(owner_wins, __ATOMIC_RELAXED);
  int64_t stood = __atomic_load_n(standby_wins, __ATOMIC_RELAXED);
  int64_t total = owned + stood;
  /* The failure this guards is "nobody holds the 1x ticket, so the whole
   * container refills at 2x". Compare against the rate that regime would
   * produce rather than against the ideal, so the bound separates the two
   * outcomes with margin on both sides instead of sitting on the boundary. */
  int64_t halved_rate = RUN_NS / STANDBY_PERIOD_NS;
  int ok = (owned > stood) && (total > halved_rate + 1);
  printf("  [5] owner priority: owner=%ld standby=%ld total=%ld (must exceed halved-rate %ld) -> %s\n",
         (long)owned, (long)stood, (long)total, (long)(halved_rate + 1),
         ok ? "PASS" : "FAIL");
  return ok ? 0 : 1;
}

/* ---- 6. staleness limit adapts to the owner's real cadence --------------
 * Mirrors sm_owner_cadence_ns(). The watcher's per-device period is not
 * fixed: when processing overruns its slot the loop falls back to a 10ms floor
 * sleep, so the period becomes (processing + 10ms) per iteration and a device
 * is revisited only every dev_count iterations -- slow NVML on a 4-device batch
 * pushes it past 400ms. A limit fixed at ~3x100ms would then be exceeded every
 * cycle, every standby would resume sampling, and the extra load would slow the
 * owner further. This asserts a slow-but-alive owner is trusted while a stopped
 * one is still caught. */
#define CADENCE_MAX_PERIODS 10
#define STALE_BEATS         3

/* mirrors sm_owner_cadence_ns(): everything is a multiple of the nominal
 * period, so there are no free-floating durations to justify. */
static int64_t owner_cadence_for(int64_t interval_ns) {
  if (interval_ns < NOMINAL_PERIOD_NS) return NOMINAL_PERIOD_NS;
  int64_t cap = NOMINAL_PERIOD_NS * CADENCE_MAX_PERIODS;
  return interval_ns > cap ? cap : interval_ns;
}

static int64_t stale_limit_for(int64_t interval_ns) {
  return owner_cadence_for(interval_ns) * STALE_BEATS;
}

static int test_adaptive_staleness(void) {
  struct { int64_t interval_ns, age_ns; int want_fresh; const char *what; } cases[] = {
    /* healthy owner: floor applies, and a sample one cycle old is fine */
    { 100 * 1000000LL,  100 * 1000000LL, 1, "healthy owner, 1-cycle-old sample" },
    /* the regression: owner overrunning at 440ms/device. A fixed 270ms limit
     * would reject this every cycle and collapse back to N-way sampling. */
    { 440 * 1000000LL,  440 * 1000000LL, 1, "slow-but-alive owner (440ms cycle)" },
    { 440 * 1000000LL, 1200 * 1000000LL, 1, "slow owner, sample under 3 intervals" },
    /* stopped owner is still caught, at both cadences */
    { 100 * 1000000LL,  400 * 1000000LL, 0, "stopped owner, fast cadence" },
    { 440 * 1000000LL, 1500 * 1000000LL, 0, "stopped owner, slow cadence" },
    /* an absurd interval must not park the limit beyond reach */
    { 3600LL * 1000000000LL, 6LL * 1000000000LL, 0, "absurd interval clamped by ceiling" },
  };
  int ok = 1;
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    int fresh = cases[i].age_ns <= stale_limit_for(cases[i].interval_ns);
    if (fresh != cases[i].want_fresh) {
      printf("      MISMATCH: %s -> fresh=%d want=%d (limit=%ldms age=%ldms)\n",
             cases[i].what, fresh, cases[i].want_fresh,
             (long)(stale_limit_for(cases[i].interval_ns) / 1000000),
             (long)(cases[i].age_ns / 1000000));
      ok = 0;
    }
  }
  /* The property that actually matters, stated directly: a fixed limit tuned
   * for a 100ms cadence must NOT be what governs a 440ms owner. */
  int fixed_would_reject = (440 * 1000000LL) > NOMINAL_PERIOD_NS * STALE_BEATS;
  int adaptive_accepts   = (440 * 1000000LL) <= stale_limit_for(440 * 1000000LL);
  if (!(fixed_would_reject && adaptive_accepts)) ok = 0;
  printf("  [6] adaptive staleness: %zu cases, fixed-limit-would-reject-slow-owner=%d "
         "adaptive-accepts=%d -> %s\n",
         sizeof(cases) / sizeof(cases[0]), fixed_would_reject, adaptive_accepts,
         ok ? "PASS" : "FAIL");
  return ok ? 0 : 1;
}

/* ---- 7. consumption measured through the shared refill mark ------------
 * sm_delta_observe trusts `delta_mark - bucket` to be what the container
 * launched since the last refill. With the shared bucket the refill winner
 * changes process from cycle to cycle, so this only holds if the mark travels
 * with the controller state, and only if launches racing the window between
 * the controller's bucket read and its refill CAS are not dropped -- which is
 * why the mark is "the read plus every change the winner applied", not a
 * post-refill snapshot (the snapshot version of this test lost 100-200
 * tokens per run). Consumers mirror rate_limiter (deduct while the bucket is
 * non-negative, else back off); winners mirror the watcher (claim,
 * sm_ctl_load, read + measure, optional drain, refill, sm_ctl_publish).
 * Measured must equal deducted exactly, with and without drains.
 *
 * Exact only while one winner at a time runs between claim and publish. A
 * winner stalled past the 2 ms test period (CPU throttling, preemption) lets
 * the next one claim, and the two overwrite each other's mark: the measure is
 * then off by up to a few hundred tokens. The shipped period is 90 ms or more,
 * so there it takes a far longer stall. A trial in which two winners overlapped
 * proves nothing about the mark and is run again; the assertion stays exact. */
#define MARK_DEV 5

/* Mirrors change_token: returns the change actually applied. */
static int64_t mirror_change_token(volatile int64_t *bucket, int64_t delta, int64_t total) {
  int64_t before, after;
  do {
    before = *bucket;
    after = before + delta;
    if (after > total) after = total;
    else if (after < 0) after = 0;
  } while (!CAS_(bucket, before, after));
  return after - before;
}

/* Returns 0 on a clean trial, 1 on a harness error, 2 if two winners overlapped. */
static int run_mark_trial(sm_node_region_t *r, int with_drain, int64_t *measured_out,
                          int64_t *deducted_out) {
  const int NCONS = 6, NWIN = 3;
  const int64_t TOTAL = 1000000, SHARE = 40000;
  const int64_t RUN_NS = 600LL * 1000000LL;
  sm_node_dev_t *d = &r->devices[MARK_DEV];
  volatile int64_t *bucket = (volatile int64_t *)&d->cur_cuda_cores;

  /* Per-process tallies outside the region: the region's layout is the thing
   * under test, so the harness must not borrow its fields for bookkeeping. */
  const size_t TALLY_BYTES = sizeof(int64_t) * (NCONS + NWIN + 3);
  int64_t *tally = mmap(NULL, TALLY_BYTES, PROT_READ | PROT_WRITE,
                        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (tally == MAP_FAILED) { perror("mmap"); return 1; }
  memset(tally, 0, TALLY_BYTES);
  volatile int64_t *go = &tally[NCONS + NWIN];
  int64_t *inside = &tally[NCONS + NWIN + 1];     /* winners between claim and publish */
  int64_t *overlaps = &tally[NCONS + NWIN + 2];

  /* -1, not 0: rate_limiter deducts from any non-negative bucket, so at 0
   * every consumer would get one launch in before the first winner's read --
   * consumption that no mark exists to measure yet (valid = 0 by design). */
  *bucket = -1;
  d->delta_mark = 0;
  d->delta_mark_valid = 0;
  d->last_refill_ns = 0;
  __atomic_store_n(&d->share, 0, __ATOMIC_RELEASE);

  for (int i = 0; i < NCONS + NWIN; i++) {
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid != 0) continue;
    while (__atomic_load_n(go, __ATOMIC_ACQUIRE) == 0) { /* spin */ }
    int64_t end = mono_ns() + RUN_NS;
    unsigned seed = (unsigned)(i * 2654435761u + 1);
    if (i < NCONS) {
      int64_t mine = 0;
      while (mono_ns() < end) {
        int64_t k = 1 + (int64_t)(rand_r(&seed) % 300), before;
        do {                                  /* mirrors rate_limiter */
          before = *bucket;
          if (before < 0) break;
        } while (!CAS_(bucket, before, before - k));
        if (before < 0) { usleep(200); continue; }
        mine += k;
      }
      tally[i] = mine;
    } else {
      int64_t mine = 0;
      while (mono_ns() < end) {
        int64_t *stamp = &d->last_refill_ns, last = __atomic_load_n(stamp, __ATOMIC_RELAXED);
        int64_t now = mono_ns();
        if (now - last < 2000000 || !CAS_(stamp, last, now)) { usleep(300); continue; }
        if (__atomic_fetch_add(inside, 1, __ATOMIC_SEQ_CST) != 0) {
          __atomic_fetch_add(overlaps, 1, __ATOMIC_SEQ_CST);
        }
        (void)__atomic_load_n(&d->share, __ATOMIC_ACQUIRE);           /* sm_ctl_load */
        int64_t mark = d->delta_mark;
        int valid = d->delta_mark_valid;
        int64_t b = *bucket;                                          /* delta(): one read */
        if (valid) mine += mark - b;
        mark = b;
        if (with_drain && (rand_r(&seed) & 3) == 0) {
          mark += mirror_change_token(bucket, -b, TOTAL);
        }
        mark += mirror_change_token(bucket, SHARE, TOTAL);            /* refill */
        d->delta_mark = mark;
        d->delta_mark_valid = 1;
        __atomic_store_n(&d->share, SHARE, __ATOMIC_RELEASE);         /* sm_ctl_publish */
        __atomic_fetch_sub(inside, 1, __ATOMIC_SEQ_CST);
      }
      tally[i] = mine;
    }
    _exit(0);
  }
  usleep(50000);
  __atomic_store_n(go, 1, __ATOMIC_RELEASE);
  for (int i = 0; i < NCONS + NWIN; i++) wait(NULL);

  int64_t deducted = 0, measured = 0;
  for (int i = 0; i < NCONS; i++) deducted += tally[i];
  for (int i = NCONS; i < NCONS + NWIN; i++) measured += tally[i];
  /* Launches after the final refill are measured by the cycle that never came. */
  if (d->delta_mark_valid) measured += d->delta_mark - *bucket;
  *measured_out = measured;
  *deducted_out = deducted;
  int overlapped = __atomic_load_n(overlaps, __ATOMIC_SEQ_CST) != 0;
  munmap(tally, TALLY_BYTES);
  return overlapped ? 2 : 0;
}

/* Reruns a trial in which two winners overlapped, a bounded number of times:
 * a machine that overlaps every time is too loaded to test this on. */
#define MARK_TRIAL_ATTEMPTS 5
static int run_clean_mark_trial(sm_node_region_t *r, int with_drain, int64_t *measured_out,
                                int64_t *deducted_out) {
  for (int i = 0; i < MARK_TRIAL_ATTEMPTS; i++) {
    int rc = run_mark_trial(r, with_drain, measured_out, deducted_out);
    if (rc != 2) return rc;
    printf("      [7] two winners overlapped (stalled past the test period); trial rerun\n");
  }
  printf("      [7] winners overlapped in all %d trials\n", MARK_TRIAL_ATTEMPTS);
  return 1;
}

static int test_consumption_mark(sm_node_region_t *r) {
  int64_t m0, d0, m1, d1;
  if (run_clean_mark_trial(r, 0, &m0, &d0) || run_clean_mark_trial(r, 1, &m1, &d1)) return 1;
  int exact = m0 == d0 && d0 > 0;
  int no_phantom = m1 == d1 && d1 > 0;
  printf("  [7] refill mark across processes: measured %ld = deducted %ld -> %s; "
         "with drains measured %ld = deducted %ld -> %s\n",
         (long)m0, (long)d0, exact ? "PASS" : "FAIL", (long)m1, (long)d1,
         no_phantom ? "PASS" : "FAIL");
  return exact && no_phantom ? 0 : 1;
}

int main(void) {
  printf("sm_node shared-bucket checks (no GPU required)\n");
  printf("  [0] ABI: dev=%zuB region=%zuB devices@%zu file=%d -> %s\n",
         sizeof(sm_node_dev_t), sizeof(sm_node_region_t),
         offsetof(sm_node_region_t, devices), SM_NODE_FILE_SIZE,
         (sizeof(sm_node_dev_t) == 3 * CACHELINE_SIZE &&
          sizeof(sm_node_region_t) <= SM_NODE_FILE_SIZE) ? "PASS" : "FAIL");

  char path[] = "/tmp/sm_node_test_XXXXXX";
  int tfd = mkstemp(path);
  if (tfd >= 0) close(tfd);
  sm_node_region_t *r = map_region(path);

  char lockpath[] = "/tmp/sm_node_lock_XXXXXX";
  int lfd = mkstemp(lockpath);
  if (lfd >= 0) close(lfd);

  int rc = 0;
  rc |= test_no_lost_tokens(r);
  rc |= test_election_single_winner(r);
  rc |= test_sampling_ownership(lockpath);
  rc |= test_fork_keeps_lock_alive(lockpath);
  rc |= test_owner_wins_refill(r);
  rc |= test_adaptive_staleness();
  rc |= test_consumption_mark(r);

  munmap(r, SM_NODE_FILE_SIZE);
  unlink(path);
  unlink(lockpath);
  printf("%s\n", rc ? "FAILED" : "ALL PASS");
  return rc;
}
