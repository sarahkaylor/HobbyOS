/* SYSTAT_T.BIN - end-to-end user-space accuracy test for SYS_SYSSTAT (113).
 *
 * Verifies on real SMP hardware (QEMU ARM64 / x86_64, >= 4 cores):
 *   1. Syscall pointer/size validation (-EINVAL, -EFAULT).
 *   2. System metadata: num_cpus >= 4, mem_total == mem_used + mem_free > 0.
 *   3. Accurate executable path (/SYSTAT_T.BIN) and process name.
 *   4. Per-process memory accuracy: mmap+touch 4 MiB -> mem_bytes +~4 MiB,
 *      munmap -> mem_bytes drops back down.
 *   5. 1-core ~100% busy workload over a full 1s window -> ~1000 (100.0%).
 *   6. 1-core ~50% duty-cycle workload over a full 1s window -> ~500 (50.0%).
 *   7. 2-thread parallel workload over a full 1s window -> ~2000 (200.0%)
 *      with thread_count == 2.
 *   8. kill() cleanly terminates a child process (disappears from sysstat)
 *      and rejects killing any kernel thread with EPERM.
 */

#include "libc.h"
#include "pthread.h"
#include <sys/mman.h>

static int g_fails;

static void check(const char *name, int ok) {
  print_console("  SYSTAT_T ");
  print_console(name);
  print_console(ok ? ": PASS\n" : ": FAIL\n");
  if (!ok)
    g_fails++;
}

static void print_val(const char *label, long v) {
  print_console("    ");
  print_console(label);
  print_console("=");
  print_dec(v);
  print_console("\n");
}

static const struct sys_proc_stat *find_pid(const struct sys_stat *st, int pid) {
  for (uint32_t i = 0; i < st->proc_count; i++) {
    if (st->procs[i].pid == pid)
      return &st->procs[i];
  }
  return NULL;
}

static uint64_t now_ms(void) {
  int ms = sysinfo(1, 0, 0);
  return ms > 0 ? (uint64_t)ms : 0;
}

static volatile int g_spin_run = 0;
static volatile int g_worker_ready = 0;

static void *spin_worker(void *arg) {
  (void)arg;
  volatile uint64_t acc = 0;
  __atomic_store_n(&g_worker_ready, 1, __ATOMIC_RELEASE);
  while (__atomic_load_n(&g_spin_run, __ATOMIC_ACQUIRE)) {
    for (int i = 0; i < 4096; i++)
      acc += (uint64_t)i;
  }
  return (void *)(uintptr_t)acc;
}

int main(void) {
  print_console("[SYSTAT_T] Starting SYS_SYSSTAT accuracy suite...\n");

  struct sys_stat *st = (struct sys_stat *)malloc(sizeof(struct sys_stat));
  check("alloc-buf", st != NULL);
  if (!st)
    return 1;

  /* 1. Validation */
  errno = 0;
  int r_null = sysstat(NULL, sizeof(*st));
  check("val-null-einval", r_null == -1 && errno == EINVAL);

  errno = 0;
  int r_small = sysstat(st, 16);
  check("val-small-einval", r_small == -1 && errno == EINVAL);

  errno = 0;
  int r_bad = sysstat((struct sys_stat *)0x1234, sizeof(*st));
  check("val-badptr-efault", r_bad == -1 && errno == EFAULT);

  /* 2. Basic system telemetry & self identity */
  int rc = sysstat(st, sizeof(*st));
  check("basic-call", rc == 0);
  check("abi-version", st->version == SYSSTAT_VERSION);
  check("smp-cpus-ge-4", st->num_cpus >= 4);
  check("mem-consistent",
        st->mem_total_bytes > 0 &&
        st->mem_used_bytes > 0 &&
        st->mem_used_bytes + st->mem_free_bytes == st->mem_total_bytes);
  /* v2 categories: program RAM is bounded by active used RAM and the
   * filesystem block cache is a separate, reclaimable subset of the cache. */
  check("mem-progs-bounded",
        st->mem_proc_bytes > 0 && st->mem_proc_bytes <= st->mem_used_bytes);
  check("mem-blk-cache-bounded",
        st->mem_blk_cache_bytes > 0 &&
        st->mem_blk_cache_bytes <= (uint64_t)st->mem_cached_kib * 1024ULL);
  print_val("num_cpus", (long)st->num_cpus);
  print_val("mem_total_mb", (long)(st->mem_total_bytes >> 20));
  print_val("mem_used_mb", (long)(st->mem_used_bytes >> 20));
  print_val("mem_progs_mb", (long)(st->mem_proc_bytes >> 20));
  print_val("mem_blk_cache_mb", (long)(st->mem_blk_cache_bytes >> 20));

  int my_pid = getpid();
  const struct sys_proc_stat *me = find_pid(st, my_pid);
  check("self-present", me != NULL);
  if (me) {
    print_console("    self exe_path=");
    print_console(me->exe_path);
    print_console("\n");
    check("self-exe-path", strcmp(me->exe_path, "/SYSTAT_T.BIN") == 0);
    check("self-threads-1", me->thread_count == 1);
    check("self-mem-nonzero", me->mem_bytes > 0);
  }

  /* 3. Per-process memory accuracy (+4 MiB mmap touch & munmap) */
  uint64_t mem0 = me ? me->mem_bytes : 0;
  uint64_t progs0 = st->mem_proc_bytes;
  const size_t alloc_sz = 4u * 1024u * 1024u;
  uint8_t *buf = (uint8_t *)mmap(NULL, alloc_sz, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check("mmap-4mb", buf != MAP_FAILED);
  if (buf != MAP_FAILED) {
    for (size_t off = 0; off < alloc_sz; off += 4096)
      buf[off] = (uint8_t)(off >> 12);
    rc = sysstat(st, sizeof(*st));
    me = find_pid(st, my_pid);
    uint64_t mem1 = (rc == 0 && me) ? me->mem_bytes : 0;
    int64_t delta_kb = (int64_t)(mem1 - mem0) / 1024;
    print_val("mem_delta_kb", (long)delta_kb);
    check("mem-grew-4mb",
          mem1 >= mem0 + (3584ULL * 1024ULL) &&
          mem1 <= mem0 + (5120ULL * 1024ULL));

    /* The category total must track the same growth as the process entry. */
    uint64_t progs1 = st->mem_proc_bytes;
    print_val("progs_delta_kb", (long)((int64_t)(progs1 - progs0) / 1024));
    check("mem-progs-grew-4mb",
          progs1 >= progs0 + (3584ULL * 1024ULL) &&
          progs1 <= progs0 + (5120ULL * 1024ULL));

    munmap(buf, alloc_sz);
    rc = sysstat(st, sizeof(*st));
    me = find_pid(st, my_pid);
    uint64_t mem2 = (rc == 0 && me) ? me->mem_bytes : 0;
    print_val("mem_after_unmap_kb", (long)(mem2 / 1024));
    check("mem-dropped-after-unmap", mem2 <= mem0 + (256ULL * 1024ULL));
    check("mem-progs-dropped-after-unmap",
          st->mem_proc_bytes <= progs0 + (256ULL * 1024ULL));
  }

  /* 4. 1-core ~100% workload over a full completed 1s window */
  rc = sysstat(st, sizeof(*st));
  uint64_t seq0 = st->sample_seq;
  uint64_t t_start = now_ms();
  volatile uint64_t sink = 0;
  while (st->sample_seq < seq0 + 2 && now_ms() - t_start < 4500) {
    for (int i = 0; i < 65536; i++)
      sink += (uint64_t)i;
    (void)sysstat(st, sizeof(*st));
  }
  me = find_pid(st, my_pid);
  uint32_t cpu_100 = me ? me->cpu_pct_x10 : 0;
  print_val("cpu_1core_100_x10", (long)cpu_100);
  print_val("sys_1core_100_x10", (long)st->total_cpu_pct_x10);
  check("cpu-1core-100pct",
        st->cpu_window_valid == 1 &&
        cpu_100 >= 750 && cpu_100 <= 1050 &&
        st->total_cpu_pct_x10 >= cpu_100);

  /* 5. 1-core ~50% duty-cycle workload (20ms busy / 20ms sleep) */
  uint64_t seq1 = st->sample_seq;
  t_start = now_ms();
  while (st->sample_seq < seq1 + 2 && now_ms() - t_start < 4500) {
    uint64_t b0 = now_ms();
    while (now_ms() - b0 < 20) {
      for (int i = 0; i < 1024; i++)
        sink += (uint64_t)i;
    }
    usleep(20000);
    (void)sysstat(st, sizeof(*st));
  }
  me = find_pid(st, my_pid);
  uint32_t cpu_50 = me ? me->cpu_pct_x10 : 0;
  print_val("cpu_1core_50_x10", (long)cpu_50);
  check("cpu-1core-50pct", cpu_50 >= 250 && cpu_50 <= 750);

  /* 6. 2-thread parallel ~200% workload over a full completed 1s window */
  pthread_t th;
  __atomic_store_n(&g_worker_ready, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&g_spin_run, 1, __ATOMIC_RELEASE);
  int trc = pthread_create(&th, NULL, spin_worker, NULL);
  check("pthread-create", trc == 0);
  if (trc == 0) {
    t_start = now_ms();
    while (!__atomic_load_n(&g_worker_ready, __ATOMIC_ACQUIRE) &&
           now_ms() - t_start < 1000) {
      yield();
    }
    (void)sysstat(st, sizeof(*st));
    uint64_t seq2 = st->sample_seq;
    t_start = now_ms();
    while (st->sample_seq < seq2 + 2 && now_ms() - t_start < 4500) {
      for (int i = 0; i < 65536; i++)
        sink += (uint64_t)i;
      (void)sysstat(st, sizeof(*st));
    }
    me = find_pid(st, my_pid);
    uint32_t cpu_200 = me ? me->cpu_pct_x10 : 0;
    uint32_t tcnt_200 = me ? me->thread_count : 0;
    uint32_t sys_200 = st->total_cpu_pct_x10;
    __atomic_store_n(&g_spin_run, 0, __ATOMIC_RELEASE);
    pthread_join(th, NULL);
    print_val("cpu_2core_200_x10", (long)cpu_200);
    print_val("sys_2core_200_x10", (long)sys_200);
    print_val("threads_2core", (long)tcnt_200);
    check("cpu-2core-200pct",
          tcnt_200 == 2 &&
          cpu_200 >= 1500 && cpu_200 <= 2100 &&
          sys_200 >= 1500);
  }

  /* 7. kill() termination + kernel thread protection */
  int cpid = fork();
  if (cpid == 0) {
    for (;;)
      usleep(100000);
  }
  check("fork-child", cpid > 0);
  if (cpid > 0) {
    (void)sysstat(st, sizeof(*st));
    const struct sys_proc_stat *ce = find_pid(st, cpid);
    check("child-in-sysstat",
          ce != NULL && strcmp(ce->exe_path, "/SYSTAT_T.BIN") == 0);
    int kr = kill(cpid, 9);
    int wst = 0;
    int wr = waitpid(cpid, &wst, 0);
    check("kill-and-reap-child", kr == 0 && wr == cpid && (wst & 0x7f) == 9);
    (void)sysstat(st, sizeof(*st));
    check("child-gone-from-sysstat", find_pid(st, cpid) == NULL);
  }

  /* Reject killing any kernel thread with EPERM (if one is present). */
  (void)sysstat(st, sizeof(*st));
  int kpid = -1;
  for (uint32_t i = 0; i < st->proc_count; i++) {
    if (st->procs[i].flags & SYSSTAT_PF_KERNEL) {
      kpid = st->procs[i].pid;
      break;
    }
  }
  if (kpid > 0) {
    errno = 0;
    int kr = kill(kpid, 9);
    check("kill-kernel-eperm", kr == -1 && errno == EPERM);
  }

  /* 8. System memory recovery on child normal exit & SIGKILL (8 MiB touch) */
  for (int mode = 0; mode < 2; mode++) {
    int pfd[2];
    int ack_fd[2];
    int prc = pipe(pfd);
    int arc = pipe(ack_fd);
    check(mode == 0 ? "memrec-exit-pipes" : "memrec-kill-pipes",
          prc == 0 && arc == 0);
    if (prc == 0 && arc == 0) {
      (void)sysstat(st, sizeof(*st));
      uint64_t base_used = st->mem_used_bytes;
      int mpid = fork();
      if (mpid == 0) {
        close(pfd[0]);
        close(ack_fd[1]);
        const size_t sz = 8u * 1024u * 1024u;
        uint8_t *mb = (uint8_t *)mmap(NULL, sz, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mb != MAP_FAILED) {
          for (size_t off = 0; off < sz; off += 4096)
            mb[off] = (uint8_t)(off >> 12);
        }
        char sigb = (mb != MAP_FAILED) ? '1' : '0';
        (void)write(pfd[1], &sigb, 1);
        close(pfd[1]);
        char go = 0;
        (void)read(ack_fd[0], &go, 1);
        close(ack_fd[0]);
        if (mode == 0)
          exit(0);
        for (;;)
          usleep(100000);
      }
      close(pfd[1]);
      close(ack_fd[0]);
      char okb = 0;
      (void)read(pfd[0], &okb, 1);
      close(pfd[0]);
      (void)sysstat(st, sizeof(*st));
      uint64_t peak_used = st->mem_used_bytes;
      check(mode == 0 ? "memrec-exit-grew" : "memrec-kill-grew",
            okb == '1' && peak_used >= base_used + (6ULL * 1024ULL * 1024ULL));
      if (mode == 0) {
        char go = 'g';
        (void)write(ack_fd[1], &go, 1);
      } else {
        (void)kill(mpid, 9);
      }
      close(ack_fd[1]);
      int mw = 0;
      (void)waitpid(mpid, &mw, 0);
      (void)sysstat(st, sizeof(*st));
      uint64_t after_used = st->mem_used_bytes;
      print_val(mode == 0 ? "mem_recover_exit_delta_kb"
                          : "mem_recover_kill_delta_kb",
                (long)((int64_t)(after_used - base_used) / 1024));
      check(mode == 0 ? "memrec-exit-recovered" : "memrec-kill-recovered",
            after_used <= base_used + (1024ULL * 1024ULL));
    }
  }

  free(st);
  if (g_fails == 0) {
    print_console("[SYSTAT_T] ALL TESTS PASSED SUCCESSFULLY!\n");
    return 0;
  }
  print_console("[SYSTAT_T] FAILED count=");
  print_dec(g_fails);
  print_console("\n");
  return 1;
}
