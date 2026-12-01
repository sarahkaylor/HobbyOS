/*
 * SCHEDTST.BIN — Native HobbyOS user-space verification for per-CPU runqueues
 * and decoupled proc_lock scheduling.
 */
#include "libc.h"

#define WORKERS 6
#define NTHREADS 4

static int fails;

static void print_num(long v) {
  char buf[24];
  int idx = 0;
  if (v < 0) {
    print("-");
    v = -v;
  }
  if (v == 0) {
    print("0");
    return;
  }
  while (v > 0 && idx < 23) {
    buf[idx++] = (char)('0' + (v % 10));
    v /= 10;
  }
  char out[24];
  for (int i = 0; i < idx; i++)
    out[i] = buf[idx - 1 - i];
  out[idx] = '\0';
  print(out);
}

static void check(const char *name, int ok) {
  print("  [SCHEDTST] ");
  print(name);
  print(ok ? ": PASS\n" : ": FAIL\n");
  if (!ok)
    fails++;
}

struct thr_arg {
  int id;
  volatile int *done;
  volatile int *sum;
  volatile int *cpu_mask;
  volatile int *wake_word;
};

static uint8_t thr_stacks[NTHREADS][8192] __attribute__((aligned(16)));

static void thr_worker(void *raw) {
  struct thr_arg *a = (struct thr_arg *)raw;
  int mask = 0;
  for (int i = 0; i < 64; i++) {
    int c = get_cpuid();
    if (c >= 0 && c < 31)
      mask |= (1 << c);
    __atomic_fetch_add(a->sum, 1, __ATOMIC_SEQ_CST);
    yield();
  }
  __atomic_fetch_or(a->cpu_mask, mask, __ATOMIC_SEQ_CST);
  __atomic_store_n(&a->done[a->id], 1, __ATOMIC_SEQ_CST);
  __atomic_store_n(a->wake_word, 1, __ATOMIC_SEQ_CST);
  ho_futex_wake(a->wake_word, NTHREADS);
  ho_thread_exit_raw(0);
}

__attribute__((section(".text._start")))
void _start(void) {
  print("\n==============================\n"
        "HobbyOS Per-CPU Scheduler Test\n"
        "==============================\n");

  struct sys_cpuinfo ci;
  ci.num_cpus = 0;
  int sirc = sysinfo(5, &ci, sizeof(ci));
  int ncpu = ci.num_cpus;
  print("  [SCHEDTST] sysinfo(5) ncpu=");
  print_num(ncpu);
  print("\n");
  check("smp_cpus_ge_4", sirc == 0 && ncpu >= 4);

  /* 1. Fork multiple CPU-burning/yielding workers and gather observed CPUs. */
  int fds[2];
  check("pipe_create", pipe(fds) == 0);

  int child_pids[WORKERS];
  int spawned = 0;
  for (int w = 0; w < WORKERS; w++) {
    int pid = fork();
    if (pid == 0) {
      close(fds[0]);
      unsigned int mask = 0;
      for (int it = 0; it < 80; it++) {
        int c = get_cpuid();
        if (c >= 0 && c < 31)
          mask |= (1u << c);
        for (volatile int spin = 0; spin < 40000; spin++) {}
        yield();
      }
      write(fds[1], &mask, sizeof(mask));
      close(fds[1]);
      exit(0);
    }
    if (pid > 0) {
      child_pids[spawned++] = pid;
    }
  }
  close(fds[1]);
  check("fork_all_workers", spawned == WORKERS);

  unsigned int combined_cpu_mask = 0;
  int msg_count = 0;
  for (int w = 0; w < spawned; w++) {
    unsigned int cm = 0;
    int r = read(fds[0], &cm, sizeof(cm));
    if (r == (int)sizeof(cm)) {
      combined_cpu_mask |= cm;
      msg_count++;
    }
  }
  close(fds[0]);

  int reaped_ok = 0;
  for (int w = 0; w < spawned; w++) {
    int st = -1;
    int wr = waitpid(child_pids[w], &st, 0);
    if (wr == child_pids[w] && st == 0)
      reaped_ok++;
  }
  check("fork_workers_pipe_and_wait", msg_count == WORKERS && reaped_ok == WORKERS);

  int cpus_seen = 0;
  for (int c = 0; c < 31; c++) {
    if (combined_cpu_mask & (1u << c))
      cpus_seen++;
  }
  print("  [SCHEDTST] fork workers ran on cpus=");
  print_num(cpus_seen);
  print("\n");
  check("multi_cpu_distribution", cpus_seen >= 2);

  /* 2. Concurrent kernel threads + futex wakeups + runqueue cleanup on exit. */
  volatile int thr_done[NTHREADS];
  volatile int thr_sum = 0;
  volatile int thr_cpu_mask = 0;
  volatile int wake_word = 0;
  struct thr_arg args[NTHREADS];

  for (int i = 0; i < NTHREADS; i++) {
    thr_done[i] = 0;
    args[i].id = i;
    args[i].done = thr_done;
    args[i].sum = &thr_sum;
    args[i].cpu_mask = &thr_cpu_mask;
    args[i].wake_word = &wake_word;
  }

  int created_threads = 0;
  for (int i = 0; i < NTHREADS; i++) {
    uint8_t *sp = &thr_stacks[i][sizeof(thr_stacks[i])];
    int tid = ho_thread_create((void *)thr_worker, &args[i], sp, 0);
    if (tid > 0)
      created_threads++;
  }
  check("thread_create_all", created_threads == NTHREADS);

  for (int round = 0; round < 500; round++) {
    int all_done = 1;
    for (int i = 0; i < NTHREADS; i++) {
      if (!__atomic_load_n(&thr_done[i], __ATOMIC_SEQ_CST)) {
        all_done = 0;
        break;
      }
    }
    if (all_done)
      break;
    __atomic_store_n(&wake_word, 0, __ATOMIC_SEQ_CST);
    ho_futex_wait(&wake_word, 0, 20);
    yield();
  }

  int thr_finished = 0;
  for (int i = 0; i < NTHREADS; i++)
    if (__atomic_load_n(&thr_done[i], __ATOMIC_SEQ_CST))
      thr_finished++;

  check("threads_completed", thr_finished == NTHREADS && thr_sum == NTHREADS * 64);

  if (fails == 0) {
    print("[SCHEDTST] ALL TESTS PASSED!\n");
    exit(0);
  }
  print("[SCHEDTST] FAILED: ");
  print_num(fails);
  print("\n");
  exit(1);
}
