/*
 * src/user/linux_probe_sched.c — Linux-ABI verification for per-CPU runqueues,
 * sched_getaffinity/sched_setaffinity, and getpriority/setpriority (including
 * negative nice, clamping, migration, and fork/pthread inheritance).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;

static void check(const char *row, int ok, int got) {
  printf("[LP] %s %s (got=%d errno=%d)\n", row, ok ? "PASS" : "FAIL", got, errno);
  if (!ok)
    fails++;
}

static int mask_single_cpu(const cpu_set_t *s) {
  int found = -1;
  for (int i = 0; i < CPU_SETSIZE; i++) {
    if (CPU_ISSET(i, s)) {
      if (found >= 0)
        return -2;
      found = i;
    }
  }
  return found;
}

struct thr_info {
  int expected_cpu;
  int seen_mask_cpu;
  int seen_cpu;
};

static void *thr_affinity_fn(void *arg) {
  struct thr_info *ti = (struct thr_info *)arg;
  cpu_set_t set;
  CPU_ZERO(&set);
  if (sched_getaffinity(0, sizeof(set), &set) == 0)
    ti->seen_mask_cpu = mask_single_cpu(&set);
  else
    ti->seen_mask_cpu = -1;
  sched_yield();
  ti->seen_cpu = sched_getcpu();
  return NULL;
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  int is_root = (geteuid() == 0);

  /* 1. getpriority / setpriority */
  errno = 0;
  int p0 = getpriority(PRIO_PROCESS, 0);
  check("P1_default_nice_0", p0 == 0 && errno == 0, p0);

  int rc = setpriority(PRIO_PROCESS, 0, 7);
  int p1 = getpriority(PRIO_PROCESS, 0);
  check("P2_set_positive_nice", rc == 0 && p1 == 7, p1);

  /* uid 0 / CAP_SYS_NICE allows negative nice */
  errno = 0;
  rc = setpriority(PRIO_PROCESS, 0, -5);
  int p2 = getpriority(PRIO_PROCESS, 0);
  if (is_root)
    check("P3_set_negative_nice", rc == 0 && p2 == -5, p2);
  else
    check("P3_set_negative_nice",
          (rc == 0 && p2 == -5) || (rc < 0 && (errno == EACCES || errno == EPERM)),
          rc < 0 ? -errno : p2);

  /* Clamp [-20, 19] */
  errno = 0;
  rc = setpriority(PRIO_PROCESS, 0, -35);
  int pmin = getpriority(PRIO_PROCESS, 0);
  if (is_root)
    check("P4_clamp_min_nice", rc == 0 && pmin == -20, pmin);
  else
    check("P4_clamp_min_nice",
          (rc == 0 && pmin == -20) || (rc < 0 && (errno == EACCES || errno == EPERM)),
          rc < 0 ? -errno : pmin);

  rc = setpriority(PRIO_PROCESS, 0, 40);
  int pmax = getpriority(PRIO_PROCESS, 0);
  check("P5_clamp_max_nice", rc == 0 && pmax == 19, pmax);

  if (is_root)
    setpriority(PRIO_PROCESS, 0, 0);

  errno = 0;
  rc = setpriority(99, 0, 0);
  check("P6_bad_which_EINVAL", rc < 0 && errno == EINVAL, errno);

  errno = 0;
  rc = getpriority(PRIO_PROCESS, 999999);
  check("P7_bad_who_ESRCH", rc < 0 && errno == ESRCH, errno);

  /* 2. sched_getaffinity / sched_setaffinity */
  cpu_set_t orig;
  CPU_ZERO(&orig);
  rc = sched_getaffinity(0, sizeof(orig), &orig);
  int ncpus = CPU_COUNT(&orig);
  check("A1_getaffinity_online", rc == 0 && ncpus >= 1, ncpus);

  cpu_set_t empty;
  CPU_ZERO(&empty);
  errno = 0;
  rc = sched_setaffinity(0, sizeof(empty), &empty);
  check("A2_empty_mask_EINVAL", rc < 0 && errno == EINVAL, errno);

  if (ncpus < 62) {
    cpu_set_t offline;
    CPU_ZERO(&offline);
    CPU_SET(62, &offline);
    errno = 0;
    rc = sched_setaffinity(0, sizeof(offline), &offline);
    check("A3_offline_mask_EINVAL", rc < 0 && errno == EINVAL, errno);
  }

  /* Pin to CPU 0 and verify execution migrates onto CPU 0 */
  cpu_set_t pin0;
  CPU_ZERO(&pin0);
  CPU_SET(0, &pin0);
  rc = sched_setaffinity(0, sizeof(pin0), &pin0);
  cpu_set_t rd0;
  CPU_ZERO(&rd0);
  int grc0 = sched_getaffinity(0, sizeof(rd0), &rd0);
  sched_yield();
  int c0 = sched_getcpu();
  check("A4_pin_cpu0", rc == 0 && grc0 == 0 && mask_single_cpu(&rd0) == 0 && c0 == 0, c0);

  /* If SMP >= 2 CPUs, pin to CPU 1 and verify live migration */
  int target_cpu = 0;
  if (ncpus >= 2 && CPU_ISSET(1, &orig)) {
    target_cpu = 1;
    cpu_set_t pin1;
    CPU_ZERO(&pin1);
    CPU_SET(1, &pin1);
    rc = sched_setaffinity(0, sizeof(pin1), &pin1);
    cpu_set_t rd1;
    CPU_ZERO(&rd1);
    int grc1 = sched_getaffinity(0, sizeof(rd1), &rd1);
    sched_yield();
    int c1 = sched_getcpu();
    check("A5_migrate_cpu1", rc == 0 && grc1 == 0 && mask_single_cpu(&rd1) == 1 && c1 == 1, c1);
  }

  /* 3. Inheritance across fork() and pthread_create() */
  int want_prio = is_root ? -4 : 9;
  if (setpriority(PRIO_PROCESS, 0, want_prio) != 0)
    want_prio = getpriority(PRIO_PROCESS, 0);
  pid_t ch = fork();
  if (ch == 0) {
    cpu_set_t cf;
    CPU_ZERO(&cf);
    int gcr = sched_getaffinity(0, sizeof(cf), &cf);
    int cprio = getpriority(PRIO_PROCESS, 0);
    int cc = sched_getcpu();
    /* Mutate child's priority/affinity; parent must stay unaffected */
    setpriority(PRIO_PROCESS, 0, 15);
    sched_setaffinity(0, sizeof(pin0), &pin0);
    int ok = (gcr == 0 && mask_single_cpu(&cf) == target_cpu &&
              cprio == want_prio && cc == target_cpu);
    _exit(ok ? 0 : 1);
  }
  int st = -1;
  waitpid(ch, &st, 0);
  int par_prio = getpriority(PRIO_PROCESS, 0);
  cpu_set_t par_set;
  CPU_ZERO(&par_set);
  sched_getaffinity(0, sizeof(par_set), &par_set);
  check("I1_fork_inherits_prio_and_affinity",
        WIFEXITED(st) && WEXITSTATUS(st) == 0 && par_prio == want_prio &&
            mask_single_cpu(&par_set) == target_cpu,
        WEXITSTATUS(st));

  struct thr_info ti = { .expected_cpu = target_cpu, .seen_mask_cpu = -1, .seen_cpu = -1 };
  pthread_t th;
  int prc = pthread_create(&th, NULL, thr_affinity_fn, &ti);
  if (prc == 0)
    pthread_join(th, NULL);
  check("I2_pthread_inherits_affinity",
        prc == 0 && ti.seen_mask_cpu == target_cpu && ti.seen_cpu == target_cpu,
        ti.seen_cpu);

  /* Restore */
  sched_setaffinity(0, sizeof(orig), &orig);
  setpriority(PRIO_PROCESS, 0, 0);

  printf("[LP] done rc=%d\n", fails);
  return fails ? 1 : 0;
}
