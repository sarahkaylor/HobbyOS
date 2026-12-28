/*
 * src/user/linux_probe_arm64_glibc.c — real dynamically linked Debian 13
 * (Trixie) glibc 2.41 AArch64 PIE binary (PT_INTERP=/lib/ld-linux-aarch64.so.1,
 * DT_NEEDED=libc.so.6) validating end-to-end dynamic loader + glibc startup,
 * stdio, 128-byte stat, 16-byte epoll, TLS (TPIDR_EL0), NEON/FP, and exit.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static __thread uint64_t tls_magic = 0xCAFEBABE12345678ULL;
static int fails = 0;

static volatile int g_sigusr1_cnt = 0;
static volatile int g_sigusr1_si_sig = 0;
static volatile pid_t g_sigusr1_tid = 0;
static volatile int g_sigusr2_on_alt = 0;
static uint8_t g_alt_stack[32768] __attribute__((aligned(16)));

static void sigusr1_handler(int sig, siginfo_t *si, void *uc) {
  (void)uc;
  /* Clobber FP/NEON registers inside handler to prove rt_sigreturn restores them! */
  volatile double trash = 99999.123456789;
  trash *= 1.5;
  (void)trash;
  __atomic_add_fetch(&g_sigusr1_cnt, 1, __ATOMIC_SEQ_CST);
  g_sigusr1_si_sig = si ? si->si_signo : -1;
  g_sigusr1_tid = (pid_t)syscall(SYS_gettid);
  (void)sig;
}

static void sigusr2_handler(int sig, siginfo_t *si, void *uc) {
  (void)sig; (void)si; (void)uc;
  volatile char local_var = 0;
  uintptr_t sp_approx = (uintptr_t)&local_var;
  uintptr_t lo = (uintptr_t)g_alt_stack;
  uintptr_t hi = lo + sizeof(g_alt_stack);
  if (sp_approx >= lo && sp_approx < hi)
    g_sigusr2_on_alt = 1;
}

struct thr_ctx {
  int idx;
  pid_t main_tid;
  pthread_mutex_t *mu;
  pthread_cond_t *cv;
  int *done_cnt;
  int *ok_arr;
  pid_t tid_out;
};

static void *worker_fn(void *arg) {
  struct thr_ctx *c = (struct thr_ctx *)arg;
  pid_t my_tid = (pid_t)syscall(SYS_gettid);
  c->tid_out = my_tid;
  /* Verify thread-local storage is distinct per pthread (TPIDR_EL0) */
  uint64_t want = 0x1000000000000000ULL + (uint64_t)c->idx * 0x111111ULL;
  tls_magic = want;
  sched_yield();
  struct timespec sl = { 0, 2000000 }; /* 2 ms */
  nanosleep(&sl, NULL);
  int tls_ok = (tls_magic == want && my_tid != c->main_tid && my_tid > 0);
  pthread_mutex_lock(c->mu);
  c->ok_arr[c->idx] = tls_ok;
  (*c->done_cnt)++;
  pthread_cond_signal(c->cv);
  pthread_mutex_unlock(c->mu);
  return (void *)(uintptr_t)(0xA000u + (unsigned)c->idx);
}

static void check(int cond, const char *name) {
  if (cond) {
    printf("[ARM64-GLIBC] PASS %s\n", name);
  } else {
    printf("[ARM64-GLIBC] FAIL %s (errno=%d)\n", name, errno);
    fails++;
  }
  fflush(stdout);
}

int main(int argc, char **argv) {
  printf("[ARM64-GLIBC] entered argc=%d argv0=%s\n", argc, argc > 0 ? argv[0] : "?");
  fflush(stdout);

  /* 1. uname -> HobbyOS / aarch64 */
  struct utsname u;
  memset(&u, 0, sizeof(u));
  check(uname(&u) == 0 && strcmp(u.sysname, "HobbyOS") == 0 &&
        strcmp(u.machine, "aarch64") == 0, "uname_hobbyos_aarch64");

  /* 2. stat() on 128-byte AArch64 struct stat */
  struct stat st;
  memset(&st, 0, sizeof(st));
  int sr = stat("/SHTEST.TXT", &st);
  check(sr == 0 && S_ISREG(st.st_mode) && st.st_size > 20, "stat_128b");

  /* 3. malloc + checksum + free */
  size_t sz = 65536;
  uint8_t *buf = (uint8_t *)malloc(sz);
  int mem_ok = (buf != NULL);
  if (mem_ok) {
    for (size_t i = 0; i < sz; i++) buf[i] = (uint8_t)(i * 31u + 7u);
    uint64_t sum = 0;
    for (size_t i = 0; i < sz; i++) sum += buf[i];
    mem_ok = (sum > 0);
    free(buf);
  }
  check(mem_ok, "malloc_64k");

  /* 4. clock_gettime + getrandom (0 and GRND_NONBLOCK=1 for Python 3.13) */
  struct timespec ts = { -1, -1 };
  check(clock_gettime(CLOCK_MONOTONIC, &ts) == 0 && ts.tv_sec >= 0, "clock_gettime");

  uint8_t rbuf[16];
  memset(rbuf, 0, sizeof(rbuf));
  ssize_t gr = getrandom(rbuf, sizeof(rbuf), 0);
  ssize_t gr_nb = getrandom(rbuf, sizeof(rbuf), GRND_NONBLOCK);
  uint8_t acc = 0;
  for (size_t i = 0; i < sizeof(rbuf); i++) acc |= rbuf[i];
  check(gr == 16 && gr_nb == 16 && acc != 0, "getrandom_and_nonblock");

  /* 5. epoll_create1 + epoll_ctl + epoll_pwait with AArch64 16-byte epoll_event */
  int pfd[2] = { -1, -1 };
  int ep_ok = (pipe2(pfd, O_CLOEXEC) == 0);
  if (ep_ok) {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev, out;
    memset(&ev, 0, sizeof(ev));
    memset(&out, 0, sizeof(out));
    ev.events = EPOLLIN;
    ev.data.u64 = 0x1122334455667788ULL;
    const char *ping = "hi";
    ep_ok = (ep >= 0 &&
             epoll_ctl(ep, EPOLL_CTL_ADD, pfd[0], &ev) == 0 &&
             write(pfd[1], ping, 2) == 2 &&
             epoll_pwait(ep, &out, 1, 100, NULL) == 1 &&
             (out.events & EPOLLIN) != 0 &&
             out.data.u64 == 0x1122334455667788ULL);
    if (ep >= 0) close(ep);
    close(pfd[0]);
    close(pfd[1]);
  }
  check(ep_ok, "epoll_16b_roundtrip");

  /* 6. TLS (__thread via TPIDR_EL0) + FP/NEON across context switch */
  tls_magic ^= 0x0F0F0F0F0F0F0F0FULL;
  double fpv = 3.141592653589793;
  sched_yield();
  struct timespec sl = { 0, 5000000 }; /* 5 ms */
  nanosleep(&sl, NULL);
  check(tls_magic == (0xCAFEBABE12345678ULL ^ 0x0F0F0F0F0F0F0F0FULL) &&
        (fpv > 3.14 && fpv < 3.15),
        "tls_and_fp_across_sleep");

  /* 7. AArch64 open(2) flag translation (O_DIRECTORY=0x4000, O_DIRECT=0x10000) */
  errno = 0;
  int fd_notdir = open("/SHTEST.TXT", O_RDONLY | O_DIRECTORY);
  int e_notdir = errno;
  int fd_direct = open("/SHTEST.TXT", O_RDONLY | O_DIRECT);
  if (fd_direct >= 0) close(fd_direct);
  int fd_pfd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY);
  check(fd_notdir == -1 && e_notdir == ENOTDIR && fd_direct >= 0 && fd_pfd >= 0,
        "aarch64_open_flags_dir_direct");

  /* 8. Demand-zero untouched mmap pages passed directly to getdents64/write/writev
   *    (must materialize cleanly in kernel without EL1 data abort) + EBADF check. */
  void *dz_dir = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void *dz_wr = mmap(NULL, 8192, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  int dz_ok = (dz_dir != MAP_FAILED && dz_wr != MAP_FAILED && fd_pfd >= 0);
  if (dz_ok) {
    long gd = syscall(SYS_getdents64, fd_pfd, dz_dir, 4096);
    int dp[2] = { -1, -1 };
    int pr = pipe2(dp, O_CLOEXEC);
    ssize_t w1 = (pr == 0) ? write(dp[1], dz_wr, 16) : -1;
    struct iovec iv = { (char *)dz_wr + 4096, 16 };
    ssize_t w2 = (pr == 0) ? writev(dp[1], &iv, 1) : -1;
    char zbuf[32];
    ssize_t rr = (pr == 0) ? read(dp[0], zbuf, 32) : -1;
    int all_zero = (rr == 32);
    for (int i = 0; i < 32 && all_zero; i++)
      if (zbuf[i] != 0) all_zero = 0;
    errno = 0;
    ssize_t badr = read(-1, zbuf, 4);
    int e_badf = errno;
    if (pr == 0) { close(dp[0]); close(dp[1]); }
    dz_ok = (gd > 0 && w1 == 16 && w2 == 16 && all_zero &&
             badr == -1 && e_badf == EBADF);
  }
  if (fd_pfd >= 0) close(fd_pfd);
  if (dz_dir != MAP_FAILED) munmap(dz_dir, 8192);
  if (dz_wr != MAP_FAILED) munmap(dz_wr, 8192);
  check(dz_ok, "demand_zero_io_and_ebadf");

  /* 9. 48-bit VA compat address space: 20 GiB sparse reservation (exceeds the
   *    18 GiB native MMAP window -> spills top-down into 48-bit L0[255] space!) */
  size_t huge_sz = 20ULL * 1024ULL * 1024ULL * 1024ULL;
  void *huge = mmap(NULL, huge_sz, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  int va48_ok = (huge != MAP_FAILED && (uintptr_t)huge >= 0x10000000000ULL);
  if (va48_ok) {
    volatile uint64_t *first = (volatile uint64_t *)huge;
    volatile uint64_t *last =
        (volatile uint64_t *)((uint8_t *)huge + huge_sz - 4096);
    *first = 0x48B1700000000001ULL;
    *last = 0x48B1700000000002ULL;
    va48_ok = (*first == 0x48B1700000000001ULL &&
               *last == 0x48B1700000000002ULL &&
               munmap(huge, huge_sz) == 0);
  }
  check(va48_ok, "va48_20gib_high_sparse_mmap");

  /* 10. ARM64 rt_sigframe + vDSO __kernel_rt_sigreturn + FP preservation */
  {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sigusr1_handler;
    sa.sa_flags = SA_SIGINFO;
    int sr1 = sigaction(SIGUSR1, &sa, NULL);
    double before_fp = 2.718281828459045;
    int rr1 = (sr1 == 0) ? raise(SIGUSR1) : -1;
    check(sr1 == 0 && rr1 == 0 && g_sigusr1_cnt == 1 &&
          g_sigusr1_si_sig == SIGUSR1 &&
          (before_fp > 2.7182 && before_fp < 2.7183),
          "sigaction_vdso_rt_sigreturn_fp");
  }

  /* 11. sigaltstack + SA_ONSTACK delivery on alternate stack */
  {
    stack_t ss;
    ss.ss_sp = g_alt_stack;
    ss.ss_size = sizeof(g_alt_stack);
    ss.ss_flags = 0;
    int asr = sigaltstack(&ss, NULL);
    struct sigaction sa2;
    memset(&sa2, 0, sizeof(sa2));
    sa2.sa_sigaction = sigusr2_handler;
    sa2.sa_flags = SA_SIGINFO | SA_ONSTACK;
    int sr2 = (asr == 0) ? sigaction(SIGUSR2, &sa2, NULL) : -1;
    int rr2 = (sr2 == 0) ? raise(SIGUSR2) : -1;
    check(asr == 0 && sr2 == 0 && rr2 == 0 && g_sigusr2_on_alt == 1,
          "sigaltstack_sa_onstack");
  }

  /* 12. Multi-threaded glibc 2.41 pthread_create (clone3/clone + CLONE_SETTLS)
   *     + mutex + cond + distinct per-thread TPIDR_EL0 TLS + pthread_join */
  {
    const int NTHR = 4;
    pthread_t th[4];
    struct thr_ctx ctx[4];
    int ok_arr[4] = { 0, 0, 0, 0 };
    int done_cnt = 0;
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    pid_t mtid = (pid_t)syscall(SYS_gettid);
    uint64_t main_tls_before = tls_magic;
    int p_ok = 1;
    for (int i = 0; i < NTHR; i++) {
      ctx[i].idx = i;
      ctx[i].main_tid = mtid;
      ctx[i].mu = &mu;
      ctx[i].cv = &cv;
      ctx[i].done_cnt = &done_cnt;
      ctx[i].ok_arr = ok_arr;
      ctx[i].tid_out = 0;
      if (pthread_create(&th[i], NULL, worker_fn, &ctx[i]) != 0) {
        p_ok = 0;
        break;
      }
    }
    if (p_ok) {
      pthread_mutex_lock(&mu);
      while (done_cnt < NTHR)
        pthread_cond_wait(&cv, &mu);
      pthread_mutex_unlock(&mu);
      for (int i = 0; i < NTHR; i++) {
        void *ret = NULL;
        if (pthread_join(th[i], &ret) != 0 ||
            ret != (void *)(uintptr_t)(0xA000u + (unsigned)i) ||
            !ok_arr[i])
          p_ok = 0;
      }
    }
    p_ok = p_ok && (tls_magic == main_tls_before);
    check(p_ok, "pthread_create_4x_tls_mutex_cond_join");
  }

  /* 13. fork() + inherited live TPIDR_EL0 TLS + pipe IPC + waitpid() */
  {
    int fp[2] = { -1, -1 };
    int f_ok = (pipe2(fp, O_CLOEXEC) == 0);
    uint64_t parent_tls = tls_magic;
    if (f_ok) {
      pid_t cpid = fork();
      if (cpid == 0) {
        close(fp[0]);
        uint8_t ok_byte = (tls_magic == parent_tls) ? 0x5Au : 0xEEu;
        (void)write(fp[1], &ok_byte, 1);
        close(fp[1]);
        _exit(42);
      } else if (cpid > 0) {
        close(fp[1]);
        uint8_t got = 0;
        ssize_t nr = read(fp[0], &got, 1);
        close(fp[0]);
        int wst = 0;
        pid_t wp = waitpid(cpid, &wst, 0);
        f_ok = (nr == 1 && got == 0x5Au && wp == cpid &&
                WIFEXITED(wst) && WEXITSTATUS(wst) == 42);
      } else {
        close(fp[0]); close(fp[1]);
        f_ok = 0;
      }
    }
    check(f_ok, "fork_tls_pipe_waitpid");
  }

  /* 14. pthread_kill (tgkill) + vfork() (CLONE_VM|CLONE_VFORK) + waitpid() */
  {
    g_sigusr1_tid = 0;
    int before_cnt = __atomic_load_n(&g_sigusr1_cnt, __ATOMIC_SEQ_CST);
    pid_t self_tid = (pid_t)syscall(SYS_gettid);
    int pk = pthread_kill(pthread_self(), SIGUSR1);
    int after_cnt = __atomic_load_n(&g_sigusr1_cnt, __ATOMIC_SEQ_CST);
    int vf_ok = 0;
    pid_t vpid = vfork();
    if (vpid == 0) {
      _exit(7);
    } else if (vpid > 0) {
      int wst = 0;
      pid_t wp = waitpid(vpid, &wst, 0);
      vf_ok = (wp == vpid && WIFEXITED(wst) && WEXITSTATUS(wst) == 7);
    }
    check(pk == 0 && after_cnt == before_cnt + 1 &&
          g_sigusr1_tid == self_tid && vf_ok,
          "tgkill_and_vfork_waitpid");
  }

  if (fails == 0) {
    printf("[ARM64-GLIBC] ALL PASS\n");
    fflush(stdout);
    return 0;
  }
  printf("[ARM64-GLIBC] FAILED (%d)\n", fails);
  fflush(stdout);
  return 1;
}
