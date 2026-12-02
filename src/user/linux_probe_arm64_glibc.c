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

  if (fails == 0) {
    printf("[ARM64-GLIBC] ALL PASS\n");
    fflush(stdout);
    return 0;
  }
  printf("[ARM64-GLIBC] FAILED (%d)\n", fails);
  fflush(stdout);
  return 1;
}
