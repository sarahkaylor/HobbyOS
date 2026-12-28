/*
 * src/user/linux_probe_arm64_static.c — freestanding static-PIE AArch64 Linux
 * ELF probe exercising the ARM64 Linux-ABI syscall surface via raw `svc #0`.
 *
 * Build:
 *   clang --target=aarch64-linux-gnu -O2 -nostdlib -ffreestanding -fPIE \
 *         -fuse-ld=lld -Wl,-pie,-e,_start,-z,max-page-size=4096 \
 *         src/user/linux_probe_arm64_static.c -o arm64_static.elf
 */
#include <stdint.h>

/* Measured Linux AArch64 asm-generic syscall numbers */
#define NR_epoll_create1 20
#define NR_epoll_ctl     21
#define NR_openat        56
#define NR_close         57
#define NR_pipe2         59
#define NR_read          63
#define NR_write         64
#define NR_fstat         80
#define NR_exit_group    94
#define NR_nanosleep     101
#define NR_clock_gettime 113
#define NR_sched_yield   124
#define NR_uname         160
#define NR_getpid        172
#define NR_getuid        174
#define NR_gettid        178
#define NR_brk           214
#define NR_munmap        215
#define NR_mmap          222
#define NR_mprotect      226
#define NR_getrandom     278
#define NR_rseq          293

static inline int64_t sc6(int64_t nr, int64_t a0, int64_t a1, int64_t a2,
                          int64_t a3, int64_t a4, int64_t a5) {
  register int64_t x0 __asm__("x0") = a0;
  register int64_t x1 __asm__("x1") = a1;
  register int64_t x2 __asm__("x2") = a2;
  register int64_t x3 __asm__("x3") = a3;
  register int64_t x4 __asm__("x4") = a4;
  register int64_t x5 __asm__("x5") = a5;
  register int64_t x8 __asm__("x8") = nr;
  __asm__ volatile("svc #0"
                   : "+r"(x0)
                   : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
                   : "memory");
  return x0;
}

static void puts_fd(const char *s) {
  int64_t n = 0;
  while (s[n]) n++;
  (void)sc6(NR_write, 1, (int64_t)(uintptr_t)s, n, 0, 0, 0);
}

static int fails = 0;
static void check(int cond, const char *name) {
  if (cond) {
    puts_fd("[ARM64-STATIC] PASS ");
    puts_fd(name);
    puts_fd("\n");
  } else {
    puts_fd("[ARM64-STATIC] FAIL ");
    puts_fd(name);
    puts_fd("\n");
    fails++;
  }
}

/* AArch64 128-byte asm-generic struct stat */
struct a64_stat {
  uint64_t st_dev;
  uint64_t st_ino;
  uint32_t st_mode;
  uint32_t st_nlink;
  uint32_t st_uid;
  uint32_t st_gid;
  uint64_t st_rdev;
  uint64_t __pad1;
  int64_t  st_size;
  int32_t  st_blksize;
  int32_t  __pad2;
  int64_t  st_blocks;
  int64_t  atim_s, atim_ns;
  int64_t  mtim_s, mtim_ns;
  int64_t  ctim_s, ctim_ns;
  uint32_t __unused_pad[2];
};

/* AArch64 16-byte unpacked struct epoll_event */
struct a64_epoll_event {
  uint32_t events;
  uint32_t __pad;
  uint64_t data;
};

struct a64_utsname {
  char sysname[65], nodename[65], release[65], version[65], machine[65], domain[65];
};

void _start(void) {
  puts_fd("[ARM64-STATIC] entered\n");

  /* 1. Identity syscalls (x8=172, 178, 174) */
  int64_t pid = sc6(NR_getpid, 0, 0, 0, 0, 0, 0);
  int64_t tid = sc6(NR_gettid, 0, 0, 0, 0, 0, 0);
  int64_t uid = sc6(NR_getuid, 0, 0, 0, 0, 0, 0);
  check(pid > 0 && tid == pid && uid == 0, "getpid/gettid/getuid");

  /* 2. uname(160) reports sysname HobbyOS and machine == "aarch64" */
  struct a64_utsname u;
  for (unsigned i = 0; i < sizeof(u); i++) ((uint8_t *)&u)[i] = 0;
  int64_t ur = sc6(NR_uname, (int64_t)(uintptr_t)&u, 0, 0, 0, 0, 0);
  check(ur == 0 && u.sysname[0] == 'H' && u.sysname[1] == 'o' &&
        u.sysname[2] == 'b' && u.sysname[3] == 'b' && u.sysname[4] == 'y' &&
        u.sysname[5] == 'O' && u.sysname[6] == 'S' && u.sysname[7] == 0 &&
        u.machine[0] == 'a' && u.machine[1] == 'a' &&
        u.machine[2] == 'r' && u.machine[3] == 'c' && u.machine[4] == 'h' &&
        u.machine[5] == '6' && u.machine[6] == '4' && u.machine[7] == 0,
        "uname_hobbyos_aarch64");

  /* 3. clock_gettime(113) MONOTONIC + getrandom(278) */
  int64_t ts[2] = { -1, -1 };
  int64_t cr = sc6(NR_clock_gettime, 1, (int64_t)(uintptr_t)ts, 0, 0, 0, 0);
  check(cr == 0 && ts[0] >= 0 && ts[1] >= 0 && ts[1] < 1000000000LL, "clock_gettime");

  uint8_t rnd[16];
  for (int i = 0; i < 16; i++) rnd[i] = 0;
  int64_t rr = sc6(NR_getrandom, (int64_t)(uintptr_t)rnd, 16, 0, 0, 0, 0);
  uint8_t or_all = 0;
  for (int i = 0; i < 16; i++) or_all |= rnd[i];
  check(rr == 16 && or_all != 0, "getrandom");

  /* 4. brk(214) + mmap(222)/mprotect(226)/munmap(215) */
  int64_t b0 = sc6(NR_brk, 0, 0, 0, 0, 0, 0);
  int64_t b1 = sc6(NR_brk, b0 + 8192, 0, 0, 0, 0, 0);
  int brk_ok = (b0 > 0 && b1 >= b0 + 8192);
  if (brk_ok) {
    volatile uint64_t *p = (volatile uint64_t *)(uintptr_t)b0;
    p[0] = 0x1122334455667788ULL;
    brk_ok = (p[0] == 0x1122334455667788ULL);
  }
  check(brk_ok, "brk_rw");

  int64_t m = sc6(NR_mmap, 0, 8192, 3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
  int mmap_ok = (m > 0);
  if (mmap_ok) {
    volatile uint64_t *mp = (volatile uint64_t *)(uintptr_t)m;
    mp[0] = 0xDEADBEEFCAFEBABEULL;
    mp[512] = 0x0123456789ABCDEFULL;
    int64_t pr = sc6(NR_mprotect, m, 8192, 1 /* RO */, 0, 0, 0);
    int64_t ur2 = sc6(NR_munmap, m, 8192, 0, 0, 0, 0);
    mmap_ok = (pr == 0 && ur2 == 0);
  }
  check(mmap_ok, "mmap_mprotect_munmap");

  /* 5. pipe2(59) + read(63)/write(64) + epoll_create1(20)/epoll_ctl(21) (16B!) */
  int fds[2] = {-1, -1};
  int64_t p2r = sc6(NR_pipe2, (int64_t)(uintptr_t)fds, 0, 0, 0, 0, 0);
  int pipe_ok = (p2r == 0 && fds[0] >= 0 && fds[1] >= 0);
  if (pipe_ok) {
    const char msg[4] = {'A', '6', '4', '!'};
    char buf[4] = {0, 0, 0, 0};
    int64_t w = sc6(NR_write, fds[1], (int64_t)(uintptr_t)msg, 4, 0, 0, 0);
    int64_t ep = sc6(NR_epoll_create1, 0, 0, 0, 0, 0, 0);
    struct a64_epoll_event ev;
    ev.events = 1 /* EPOLLIN */;
    ev.__pad = 0;
    ev.data = 0xA640000012345678ULL;
    int64_t ec = (ep >= 0) ? sc6(NR_epoll_ctl, ep, 1 /* ADD */, fds[0],
                                 (int64_t)(uintptr_t)&ev, 0, 0) : -1;
    int64_t r = sc6(NR_read, fds[0], (int64_t)(uintptr_t)buf, 4, 0, 0, 0);
    pipe_ok = (w == 4 && r == 4 && ep >= 0 && ec == 0 &&
               buf[0] == 'A' && buf[1] == '6' && buf[2] == '4' && buf[3] == '!');
    if (ep >= 0) (void)sc6(NR_close, ep, 0, 0, 0, 0, 0);
    (void)sc6(NR_close, fds[0], 0, 0, 0, 0, 0);
    (void)sc6(NR_close, fds[1], 0, 0, 0, 0, 0);
  }
  check(pipe_ok, "pipe2_epoll16");

  /* 6. openat(56) + fstat(80) -> verify 128-byte AArch64 struct stat */
  int64_t fd = sc6(NR_openat, -100 /* AT_FDCWD */, (int64_t)(uintptr_t)"/SHTEST.TXT", 0, 0, 0, 0);
  int stat_ok = 0;
  if (fd >= 0) {
    struct a64_stat st;
    for (unsigned i = 0; i < sizeof(st); i++) ((uint8_t *)&st)[i] = 0;
    int64_t sr = sc6(NR_fstat, fd, (int64_t)(uintptr_t)&st, 0, 0, 0, 0);
    stat_ok = (sr == 0 && st.st_size > 20 && ((st.st_mode & 0170000) == 0100000));
    (void)sc6(NR_close, fd, 0, 0, 0, 0, 0);
  }
  check(stat_ok, "openat_fstat128");

  /* 7. Deliberate -ENOSYS isolation (rseq=293, unknown=999, x86 open=2) */
  check(sc6(NR_rseq, 0, 0, 0, 0, 0, 0) == -38, "rseq_enosys");
  check(sc6(999, 0, 0, 0, 0, 0, 0) == -38, "unknown_enosys");

  /* 8. TPIDR_EL0 user-writable TLS persistence across sched_yield + nanosleep */
  uint64_t sentinel = 0x5A5AA640CAFEBEEFULL;
  __asm__ volatile("msr tpidr_el0, %0" : : "r"(sentinel));
  (void)sc6(NR_sched_yield, 0, 0, 0, 0, 0, 0);
  int64_t req[2] = { 0, 5000000 }; /* 5 ms */
  (void)sc6(NR_nanosleep, (int64_t)(uintptr_t)req, 0, 0, 0, 0, 0);
  uint64_t after = 0;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(after));
  check(after == sentinel, "tpidr_el0_persists");

  if (fails == 0) {
    puts_fd("[ARM64-STATIC] ALL PASS\n");
    sc6(NR_exit_group, 0, 0, 0, 0, 0, 0);
  } else {
    puts_fd("[ARM64-STATIC] FAILED\n");
    sc6(NR_exit_group, 1, 0, 0, 0, 0, 0);
  }
  for (;;) {}
}
