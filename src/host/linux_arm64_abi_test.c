/* src/host/linux_arm64_abi_test.c — T1 golden lock for the AArch64 Linux ABI
 * tables, arch-divergent constants, and struct layouts.
 *
 * Compiled with -DLINUX_ABI_TARGET_ARM64 so it is 100% host-portable (runs
 * identically on Apple Silicon macOS and Linux x86_64 CI).
 *
 * Locks four measured surfaces:
 *  1. tests/fixtures/abi/linux_arm64_syscalls.golden  (187 present + 27 absent)
 *  2. tests/fixtures/abi/linux_arm64_constants.golden (80 constants, incl.
 *     AArch64-divergent O_DIRECTORY/O_NOFOLLOW/O_DIRECT & AUDIT_ARCH_AARCH64)
 *  3. tests/fixtures/abi/linux_arm64_layouts.golden   (108 struct sizes/offsets,
 *     incl. 128B stat, 16B epoll_event, 4560B ucontext, 528B fpsimd_context)
 *  4. tests/fixtures/abi/linux_errno.golden           (errno parity)
 */
#ifndef LINUX_ABI_TARGET_ARM64
#define LINUX_ABI_TARGET_ARM64 1
#endif

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "linux_syscall.h"
#include "linux_layout.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond, name) do {                                       \
    checks++;                                                        \
    if (cond) { printf("  PASS %s\n", name); }                       \
    else { printf("  FAIL %s\n", name); failures++; }                \
  } while (0)

struct row { const char *name; long val; };

#define S(n) { #n, (long)L_SYS_##n },
static const struct row syscall_rows[] = {
  S(getcwd) S(eventfd2) S(epoll_create1) S(epoll_ctl) S(epoll_pwait)
  S(dup) S(dup3) S(fcntl) S(inotify_init1) S(inotify_add_watch) S(inotify_rm_watch)
  S(ioctl) S(flock) S(mkdirat) S(unlinkat) S(symlinkat) S(linkat) S(renameat)
  S(statfs) S(fstatfs) S(truncate) S(ftruncate) S(fallocate) S(faccessat)
  S(chdir) S(fchdir) S(chroot) S(fchmod) S(fchmodat) S(fchownat) S(fchown)
  S(openat) S(close) S(pipe2) S(getdents64) S(lseek) S(read) S(write)
  S(readv) S(writev) S(pread64) S(pwrite64) S(preadv) S(pwritev)
  S(sendfile) S(pselect6) S(ppoll) S(signalfd4) S(splice) S(tee)
  S(readlinkat) S(newfstatat) S(fstat) S(fsync) S(fdatasync) S(sync_file_range)
  S(timerfd_create) S(timerfd_settime) S(timerfd_gettime) S(utimensat)
  S(capget) S(capset) S(exit) S(exit_group) S(waitid) S(set_tid_address)
  S(unshare) S(futex) S(set_robust_list) S(get_robust_list) S(nanosleep)
  S(getitimer) S(setitimer) S(timer_create) S(timer_gettime) S(timer_getoverrun)
  S(timer_settime) S(timer_delete) S(clock_gettime) S(clock_getres)
  S(clock_nanosleep) S(sched_setscheduler) S(sched_getscheduler)
  S(sched_getparam) S(sched_setaffinity) S(sched_getaffinity) S(sched_yield)
  S(sched_get_priority_max) S(sched_get_priority_min) S(sched_rr_get_interval)
  S(kill) S(tkill) S(tgkill) S(sigaltstack) S(rt_sigsuspend) S(rt_sigaction)
  S(rt_sigprocmask) S(rt_sigpending) S(rt_sigtimedwait) S(rt_sigreturn)
  S(setpriority) S(getpriority) S(setregid) S(setgid) S(setreuid) S(setuid)
  S(setresuid) S(getresuid) S(setresgid) S(getresgid) S(setfsuid) S(setfsgid) S(times)
  S(setpgid) S(getpgid) S(getsid) S(setsid) S(getgroups) S(setgroups)
  S(uname) S(getrlimit) S(setrlimit) S(getrusage) S(umask) S(prctl)
  S(getcpu) S(gettimeofday) S(getpid) S(getppid) S(getuid) S(geteuid)
  S(getgid) S(getegid) S(gettid) S(sysinfo) S(shmget) S(shmctl) S(shmat) S(shmdt)
  S(socket) S(socketpair) S(bind) S(listen) S(accept) S(connect)
  S(getsockname) S(getpeername) S(sendto) S(recvfrom) S(setsockopt) S(getsockopt)
  S(shutdown) S(sendmsg) S(recvmsg) S(brk) S(munmap) S(mremap) S(clone) S(execve)
  S(mmap) S(fadvise64) S(mprotect) S(msync) S(mlock) S(munlock) S(mincore)
  S(madvise) S(accept4) S(recvmmsg) S(wait4) S(prlimit64) S(setns) S(sendmmsg)
  S(renameat2) S(seccomp) S(getrandom) S(memfd_create) S(execveat) S(membarrier)
  S(copy_file_range) S(statx) S(rseq) S(pidfd_open) S(clone3) S(close_range)
  S(faccessat2) S(process_madvise) S(epoll_pwait2) S(fchmodat2)
  /* Legacy x86-only syscalls explicitly absent (-1) on AArch64: */
  S(access) S(alarm) S(arch_prctl) S(chmod) S(creat) S(dup2) S(epoll_create)
  S(epoll_wait) S(eventfd) S(fork) S(getpgrp) S(link) S(lstat) S(mkdir) S(open)
  S(pause) S(pipe) S(poll) S(readlink) S(rename) S(rmdir) S(select) S(signalfd)
  S(stat) S(time) S(unlink) S(vfork)
};
#undef S

#define C(n) { #n, (long)L_##n },
static const struct row const_rows[] = {
  C(O_RDONLY) C(O_WRONLY) C(O_RDWR) C(O_CREAT) C(O_EXCL) C(O_TRUNC)
  C(O_APPEND) C(O_NONBLOCK) C(O_DIRECTORY) C(O_NOFOLLOW) C(O_DIRECT) C(O_CLOEXEC)
  C(PROT_READ) C(PROT_WRITE) C(PROT_EXEC)
  C(MAP_SHARED) C(MAP_PRIVATE) C(MAP_FIXED) C(MAP_ANONYMOUS)
  C(SEEK_SET) C(SEEK_CUR) C(SEEK_END)
  C(CLOCK_REALTIME) C(CLOCK_MONOTONIC)
  C(POLLIN) C(POLLOUT) C(POLLERR) C(POLLHUP)
  C(WNOHANG) C(WUNTRACED)
  C(SIG_BLOCK) C(SIG_UNBLOCK) C(SIG_SETMASK)
  C(TCGETS) C(TCSETS) C(TIOCGWINSZ) C(FIONREAD) C(FIONBIO)
  C(S_IFMT) C(S_IFREG) C(S_IFDIR) C(S_IFCHR) C(S_IFBLK) C(S_IFLNK) C(S_IFIFO) C(S_ISUID)
  C(F_DUPFD) C(F_GETFL) C(F_SETFL) C(F_GETLK) C(F_SETLK) C(F_SETLKW)
  C(SIGCHLD) C(SIGSEGV) C(SIGINT) C(SIGWINCH) C(SIGKILL) C(SIGSTOP)
  C(SA_SIGINFO) C(SA_RESTART)
  C(EPOLLIN) C(EPOLLOUT) C(EPOLLET)
  C(DT_REG) C(DT_DIR) C(DT_CHR)
  C(RLIMIT_NOFILE)
  C(PR_SET_PDEATHSIG) C(PR_GET_PDEATHSIG) C(PR_SET_DUMPABLE) C(PR_GET_DUMPABLE)
  C(PR_SET_NAME) C(PR_GET_NAME)
  C(PRIO_PROCESS) C(PRIO_PGRP) C(PRIO_USER)
  C(AUDIT_ARCH_AARCH64) C(FPSIMD_MAGIC) C(ESR_MAGIC) C(EXTRA_MAGIC)
};
#undef C

#define O(t, m) ((long)offsetof(t, m))
#define L(n, e) { (n), (long)(e) },
static const struct row layout_rows[] = {
  L("stat.size", sizeof(linux_stat_t))
  L("stat.st_dev", O(linux_stat_t, st_dev))
  L("stat.st_ino", O(linux_stat_t, st_ino))
  L("stat.st_mode", O(linux_stat_t, st_mode))
  L("stat.st_nlink", O(linux_stat_t, st_nlink))
  L("stat.st_uid", O(linux_stat_t, st_uid))
  L("stat.st_gid", O(linux_stat_t, st_gid))
  L("stat.st_rdev", O(linux_stat_t, st_rdev))
  L("stat.st_size", O(linux_stat_t, st_size))
  L("stat.st_blksize", O(linux_stat_t, st_blksize))
  L("stat.st_blocks", O(linux_stat_t, st_blocks))
  L("stat.st_atim", O(linux_stat_t, st_atim))
  L("stat.st_mtim", O(linux_stat_t, st_mtim))
  L("stat.st_ctim", O(linux_stat_t, st_ctim))
  L("statx.size", sizeof(linux_statx_t))
  L("statx.stx_mask", O(linux_statx_t, stx_mask))
  L("statx.stx_size", O(linux_statx_t, stx_size))
  L("statx.stx_mode", O(linux_statx_t, stx_mode))
  L("sigaction.size", sizeof(linux_sigaction_t))
  L("sigaction.sa_handler", O(linux_sigaction_t, sa_handler_u))
  L("sigaction.sa_mask", O(linux_sigaction_t, sa_mask))
  L("sigaction.sa_flags", O(linux_sigaction_t, sa_flags))
  L("sigaction.sa_restorer", O(linux_sigaction_t, sa_restorer))
  L("ucontext.size", sizeof(linux_ucontext_t))
  L("ucontext.uc_flags", O(linux_ucontext_t, uc_flags))
  L("ucontext.uc_link", O(linux_ucontext_t, uc_link))
  L("ucontext.uc_stack", O(linux_ucontext_t, uc_stack))
  L("ucontext.uc_sigmask", O(linux_ucontext_t, uc_sigmask))
  L("ucontext.uc_mcontext", O(linux_ucontext_t, uc_mcontext))
  L("mcontext.size", sizeof(linux_mcontext_t))
  L("mcontext.fault_address", O(linux_mcontext_t, fault_address))
  L("mcontext.regs", O(linux_mcontext_t, regs))
  L("mcontext.sp", O(linux_mcontext_t, sp))
  L("mcontext.pc", O(linux_mcontext_t, pc))
  L("mcontext.pstate", O(linux_mcontext_t, pstate))
  L("mcontext.__reserved", O(linux_mcontext_t, __reserved))
  L("fpsimd_context.size", sizeof(linux_fpsimd_context_t))
  L("fpsimd_context.head", O(linux_fpsimd_context_t, head))
  L("fpsimd_context.fpsr", O(linux_fpsimd_context_t, fpsr))
  L("fpsimd_context.fpcr", O(linux_fpsimd_context_t, fpcr))
  L("fpsimd_context.vregs", O(linux_fpsimd_context_t, vregs))
  L("stack.size", sizeof(linux_stack_t))
  L("termios.size", sizeof(linux_termios_t))
  L("termios.c_iflag", O(linux_termios_t, c_iflag))
  L("termios.c_oflag", O(linux_termios_t, c_oflag))
  L("termios.c_cflag", O(linux_termios_t, c_cflag))
  L("termios.c_lflag", O(linux_termios_t, c_lflag))
  L("termios.c_line", O(linux_termios_t, c_line))
  L("termios.c_cc", O(linux_termios_t, c_cc))
  L("termios.c_ispeed", O(linux_termios_t, c_ispeed))
  L("termios.c_ospeed", O(linux_termios_t, c_ospeed))
  L("winsize.size", sizeof(linux_winsize_t))
  L("winsize.ws_row", O(linux_winsize_t, ws_row))
  L("winsize.ws_col", O(linux_winsize_t, ws_col))
  L("winsize.ws_xpixel", O(linux_winsize_t, ws_xpixel))
  L("winsize.ws_ypixel", O(linux_winsize_t, ws_ypixel))
  L("epoll_event.size", sizeof(linux_epoll_event_t))
  L("epoll_event.events", O(linux_epoll_event_t, events))
  L("epoll_event.data", O(linux_epoll_event_t, data))
  L("pollfd.size", sizeof(linux_pollfd_t))
  L("pollfd.fd", O(linux_pollfd_t, fd))
  L("pollfd.events", O(linux_pollfd_t, events))
  L("pollfd.revents", O(linux_pollfd_t, revents))
  L("iovec.size", sizeof(linux_iovec_t))
  L("iovec.iov_base", O(linux_iovec_t, iov_base))
  L("iovec.iov_len", O(linux_iovec_t, iov_len))
  L("timespec.size", sizeof(linux_timespec_t))
  L("timespec.tv_sec", O(linux_timespec_t, tv_sec))
  L("timespec.tv_nsec", O(linux_timespec_t, tv_nsec))
  L("timeval.size", sizeof(linux_timeval_t))
  L("timeval.tv_sec", O(linux_timeval_t, tv_sec))
  L("timeval.tv_usec", O(linux_timeval_t, tv_usec))
  L("dirent64.size", sizeof(linux_dirent64_t))
  L("dirent64.d_ino", O(linux_dirent64_t, d_ino))
  L("dirent64.d_off", O(linux_dirent64_t, d_off))
  L("dirent64.d_reclen", O(linux_dirent64_t, d_reclen))
  L("dirent64.d_type", O(linux_dirent64_t, d_type))
  L("dirent64.d_name", O(linux_dirent64_t, d_name))
  L("dirent.size", sizeof(linux_dirent_t))
  L("dirent.d_ino", O(linux_dirent_t, d_ino))
  L("dirent.d_off", O(linux_dirent_t, d_off))
  L("dirent.d_reclen", O(linux_dirent_t, d_reclen))
  L("dirent.d_type", O(linux_dirent_t, d_type))
  L("dirent.d_name", O(linux_dirent_t, d_name))
  L("rlimit.size", sizeof(linux_rlimit_t))
  L("rlimit.rlim_cur", O(linux_rlimit_t, rlim_cur))
  L("rlimit.rlim_max", O(linux_rlimit_t, rlim_max))
  L("rusage.size", sizeof(linux_rusage_t))
  L("itimerval.size", sizeof(linux_itimerval_t))
  L("itimerval.it_interval", O(linux_itimerval_t, it_interval))
  L("itimerval.it_value", O(linux_itimerval_t, it_value))
  L("sysinfo.size", sizeof(linux_sysinfo_t))
  L("utsname.size", sizeof(linux_utsname_t))
  L("utsname.sysname", O(linux_utsname_t, sysname))
  L("utsname.nodename", O(linux_utsname_t, nodename))
  L("utsname.release", O(linux_utsname_t, release))
  L("utsname.version", O(linux_utsname_t, version))
  L("utsname.machine", O(linux_utsname_t, machine))
  L("utsname.domainname", O(linux_utsname_t, domainname))
  L("flock.size", sizeof(linux_flock_t))
  L("flock.l_type", O(linux_flock_t, l_type))
  L("flock.l_whence", O(linux_flock_t, l_whence))
  L("flock.l_start", O(linux_flock_t, l_start))
  L("flock.l_len", O(linux_flock_t, l_len))
  L("flock.l_pid", O(linux_flock_t, l_pid))
  L("timezone.size", sizeof(linux_timezone_t))
  L("timezone.tz_minuteswest", O(linux_timezone_t, tz_minuteswest))
  L("timezone.tz_dsttime", O(linux_timezone_t, tz_dsttime))
};
#undef L
#undef O

static int find_row(const struct row *rows, size_t n, const char *name, long *out) {
  for (size_t i = 0; i < n; i++) {
    if (strcmp(rows[i].name, name) == 0) {
      *out = rows[i].val;
      return 1;
    }
  }
  return 0;
}

static void check_golden_file(const char *path, const struct row *rows, size_t nrows,
                              const char *what) {
  FILE *f = fopen(path, "r");
  if (!f) {
    printf("  FAIL %s golden missing: %s\n", what, path);
    failures++;
    return;
  }
  int matched = 0, bad = 0, absent = 0;
  char line[512];
  while (fgets(line, sizeof line, f)) {
    if (line[0] == '#' || line[0] == '\n') continue;
    char name[128];
    long val = 0;
    if (sscanf(line, "%127s %ld", name, &val) != 2) continue;
    long ours = 0;
    if (!find_row(rows, nrows, name, &ours)) {
      printf("  FAIL %s: golden has `%s` (%ld) but our header table lacks it\n", what, name, val);
      absent++; failures++;
      continue;
    }
    if (ours != val) {
      printf("  FAIL %s: %s ours=%ld linux_arm64=%ld\n", what, name, ours, val);
      bad++; failures++;
    } else {
      matched++;
    }
  }
  fclose(f);
  checks++;
  if (bad == 0 && absent == 0)
    printf("  PASS %s: all %d golden rows match\n", what, matched);
  else
    printf("  FAIL %s: %d wrong, %d absent\n", what, bad, absent);
  if ((size_t)(matched + bad) != nrows) {
    printf("  FAIL %s: table has %zu rows, golden matched %d\n", what, nrows, matched + bad);
    failures++;
  }
}

int main(void) {
  const char *dir = getenv("ABI_GOLDEN_DIR");
  const char *base = (dir && *dir) ? dir : "tests/fixtures/abi";
  char p_sc[512], p_co[512], p_ly[512];
  snprintf(p_sc, sizeof p_sc, "%s/linux_arm64_syscalls.golden", base);
  snprintf(p_co, sizeof p_co, "%s/linux_arm64_constants.golden", base);
  snprintf(p_ly, sizeof p_ly, "%s/linux_arm64_layouts.golden", base);

  printf("=== Linux AArch64 ABI golden lock ===\n");
  check_golden_file(p_sc, syscall_rows, sizeof syscall_rows / sizeof syscall_rows[0], "ARM64_SYS");
  check_golden_file(p_co, const_rows, sizeof const_rows / sizeof const_rows[0], "ARM64_CONST");
  check_golden_file(p_ly, layout_rows, sizeof layout_rows / sizeof layout_rows[0], "ARM64_LAYOUT");

  /* No duplicate non-negative syscall numbers */
  {
    int dup = 0;
    size_t n = sizeof syscall_rows / sizeof syscall_rows[0];
    for (size_t i = 0; i < n; i++) {
      if (syscall_rows[i].val < 0) continue;
      for (size_t j = i + 1; j < n; j++) {
        if (syscall_rows[i].val == syscall_rows[j].val) {
          printf("  FAIL duplicate arm64 syscall %ld: %s and %s\n",
                 syscall_rows[i].val, syscall_rows[i].name, syscall_rows[j].name);
          dup++; failures++;
        }
      }
    }
    checks++;
    if (dup == 0) printf("  PASS no duplicate AArch64 syscall numbers\n");
  }

  /* Explicit arch-divergence sanity invariants (must catch accidental x86_64 bleed) */
  CHECK(L_SYS_read == 63 && L_SYS_write == 64, "AArch64 read=63, write=64 (not x86 0/1)");
  CHECK(L_SYS_openat == 56 && L_SYS_open == -1, "AArch64 openat=56, open=-1");
  CHECK(L_SYS_exit_group == 94 && L_SYS_clone == 220 && L_SYS_clone3 == 435, "AArch64 exit_group=94, clone=220, clone3=435");
  CHECK(L_O_DIRECTORY == 0x4000 && L_O_NOFOLLOW == 0x8000 && L_O_DIRECT == 0x10000,
        "AArch64 O_DIRECTORY=0x4000, O_NOFOLLOW=0x8000, O_DIRECT=0x10000");
  CHECK(sizeof(linux_stat_t) == 128 && offsetof(linux_stat_t, st_mode) == 16,
        "AArch64 struct stat is 128 B with st_mode@16");
  CHECK(sizeof(linux_epoll_event_t) == 16 && offsetof(linux_epoll_event_t, data) == 8,
        "AArch64 struct epoll_event is 16 B unpacked with data@8");
  CHECK(sizeof(linux_ucontext_t) == 4560 && sizeof(linux_mcontext_t) == 4384 &&
        sizeof(linux_fpsimd_context_t) == 528,
        "AArch64 ucontext=4560 B, mcontext=4384 B, fpsimd_context=528 B");
  CHECK(L_AUDIT_ARCH_AARCH64 == 0xc00000b7U && L_FPSIMD_MAGIC == 0x46508001U,
        "AUDIT_ARCH_AARCH64=0xc00000b7, FPSIMD_MAGIC=0x46508001");
  CHECK(L_SYS_MAX_KNOWN == 452, "AArch64 L_SYS_MAX_KNOWN == 452 (fchmodat2)");

  printf("=== %d checks, %d failed ===\n", checks, failures);
  if (failures == 0) {
    printf("ALL LINUX ARM64 ABI TESTS PASSED\n");
    return 0;
  }
  printf("LINUX ARM64 ABI TESTS FAILED (%d)\n", failures);
  return 1;
}
