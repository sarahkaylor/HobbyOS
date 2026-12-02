/*
 * src/user/linux_probe_arm64_glibc.c — real dynamically linked Debian 13
 * (Trixie) glibc 2.41 AArch64 PIE binary (PT_INTERP=/lib/ld-linux-aarch64.so.1,
 * DT_NEEDED=libc.so.6) validating end-to-end dynamic loader + glibc startup,
 * stdio, 128-byte stat, 16-byte epoll, TLS (TPIDR_EL0), NEON/FP, and exit.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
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
#include <time.h>
#include <unistd.h>

static __thread uint64_t tls_magic = 0xCAFEBABE12345678ULL;
static int fails = 0;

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

  /* 1. uname -> aarch64 */
  struct utsname u;
  memset(&u, 0, sizeof(u));
  check(uname(&u) == 0 && strcmp(u.machine, "aarch64") == 0, "uname_aarch64");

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

  /* 4. clock_gettime + getrandom */
  struct timespec ts = { -1, -1 };
  check(clock_gettime(CLOCK_MONOTONIC, &ts) == 0 && ts.tv_sec >= 0, "clock_gettime");

  uint8_t rbuf[16];
  memset(rbuf, 0, sizeof(rbuf));
  ssize_t gr = getrandom(rbuf, sizeof(rbuf), 0);
  uint8_t acc = 0;
  for (size_t i = 0; i < sizeof(rbuf); i++) acc |= rbuf[i];
  check(gr == 16 && acc != 0, "getrandom");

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

  if (fails == 0) {
    printf("[ARM64-GLIBC] ALL PASS\n");
    fflush(stdout);
    return 0;
  }
  printf("[ARM64-GLIBC] FAILED (%d)\n", fails);
  fflush(stdout);
  return 1;
}
