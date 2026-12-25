/*
 * src/kernel/linux_compat.c — the Linux x86_64 ABI compat dispatcher.
 *
 * The contract lives in src/include/linux_compat.h; docs/linux-abi.md is the
 * ABI reference.  This file owns exactly three things:
 *
 *   1. the dispatcher: Linux syscall number -> handler table (one table per
 *      subsystem file, weak, so lanes land independently);
 *   2. the [LCOMPAT] tracer: one console record per unhandled number, so the
 *      bring-up of a real Linux program is driven by evidence instead of
 *      guesswork ("it died somewhere in libc" is not a diagnosis);
 *   3. the user-memory copy helpers every handler shares.
 *
 * Plus l_tab_core: the handful of numbers that carry no policy at all
 * (identity, sleep, gettimeofday) and that musl's startup path calls before
 * anything else.  They are here rather than in a subsystem lane because every
 * lane needs them and duplicating them would be a silent divergence.
 *
 * Kernel constraints: freestanding, no libc, -mgeneral-regs-only, no FP/SIMD,
 * byte-wise copies only.
 */

#include "linux_compat.h"

#include <stdint.h>

#include "arch/trap.h"
#include "errno.h"
#include "kline.h"
#include "lock.h"
#include "linux_syscall.h"
#include "linux_ia32.h"
#include "linux_exec.h"
#include "linux_uname.h"
#include "linux_compat_ns.h"
#include "linux_compat_seccomp.h"
#include "fat16.h"
#include "fs.h"
#include "net.h"
#include "process.h"
#include "timer.h"
#include "vfs.h"
#include "vm.h"
#include "trapprof.h"

/* Subsystem tables, defined by the lane that owns that file.  A missing file
   leaves the symbol undefined-and-weak: its address reads as 0 and the
   dispatcher skips it, so the tree builds and boots in any landing order. */
extern const struct l_sysent l_tab_fd[] __attribute__((weak));
extern const struct l_sysent l_tab_mem[] __attribute__((weak));
extern const struct l_sysent l_tab_proc[] __attribute__((weak));
extern const struct l_sysent l_tab_misc[] __attribute__((weak));
extern const struct l_sysent l_tab_thr[] __attribute__((weak));
extern const struct l_sysent l_tab_tmr[] __attribute__((weak));
extern const struct l_sysent l_tab_shm[] __attribute__((weak)); /* cp/x3 */
extern const struct l_sysent l_tab_cons[] __attribute__((weak)); /* C0-console probe stress */
extern const struct l_sysent l_tab_cred[] __attribute__((weak)); /* Gate C6a */
extern const struct l_sysent l_tab_ns[] __attribute__((weak));   /* Gate C6b */
extern const struct l_sysent l_tab_seccomp[] __attribute__((weak)); /* Gate C6c */
extern const struct l_sysent l_tab_arm64[] __attribute__((weak)); /* AArch64 core compat shims */
/* cp/ext2 (src/kernel/ext2_compat.c): consulted FIRST, and its handlers may
   DECLINE (return 0) a number another table owns when the path/fd is not on
   the ext2 volume -- the search then continues below as if it were absent. */
extern const struct l_sysent l_tab_ext2[] __attribute__((weak));
/* cp/sys (src/kernel/tmpfs_compat.c): the compat /tmp.  Consulted before
   l_tab_ext2 with the same DECLINE contract: a row answers only for a path
   (or fd) on the tmpfs and returns 0 for everything else. */
extern const struct l_sysent l_tab_tmpfs[] __attribute__((weak));
/* cp/ext2b (src/kernel/vfs_compat.c): the generic setattr and file-lock rows
   (chmod/chown/utimensat families, flock, the fcntl lock commands).  Consulted
   right after l_tab_ext2 with the same decline protocol (return 0 = "not
   mine", e.g. a non-lock fcntl command). */
extern const struct l_sysent l_tab_vfsx[] __attribute__((weak));

/* ---- user-memory helpers ------------------------------------------------ */

int l_user_ok(struct process *p, uint64_t ptr, uint64_t len, int write) {
  if (!p || !p->as) return 0;
  if (len == 0) len = 1;
  return vm_range_ok(p, ptr, len, write) == 0;
}

int l_copy_from_user(struct process *p, void *kdst, uint64_t usrc,
                     uint64_t len) {
  if (len == 0) return 0;
  if (len > (uint64_t)(1 << 20)) return -EINVAL;
  /* C1-k7: mapped and readable already -> no lock, no touch */
  if (vm_copy_fast(p, usrc, kdst, (int)len, 0) == 0) return 0;
  if (!l_user_ok(p, usrc, len, 0)) return -EFAULT;
  return vm_user_read(p, usrc, kdst, (int)len) == 0 ? 0 : -EFAULT;
}

int l_copy_to_user(struct process *p, uint64_t udst, const void *ksrc,
                   uint64_t len) {
  if (len == 0) return 0;
  if (len > (uint64_t)(1 << 20)) return -EINVAL;
  if (vm_copy_fast(p, udst, (void *)ksrc, (int)len, 1) == 0) return 0;
  if (!l_user_ok(p, udst, len, 1)) return -EFAULT;
  return vm_kwrite(p, udst, ksrc, (int)len) == 0 ? 0 : -EFAULT;
}

int l_copy_cstr(struct process *p, char *kdst, uint64_t usrc, uint64_t cap) {
  if (cap == 0) return -EINVAL;
  for (uint64_t i = 0; i < cap; i++) {
    char c;
    if (l_copy_from_user(p, &c, usrc + i, 1) != 0) return -EFAULT;
    kdst[i] = c;
    if (c == '\0') return 0;
  }
  kdst[cap - 1] = '\0';
  return -ENAMETOOLONG;
}

int l_resolve_at_path_ex(struct process *p, int dirfd, uint64_t upath,
                         int follow_magic, char *abs, uint64_t cap) {
  if (!upath || !abs || cap == 0) return -EFAULT;
  char kp[VFS_PATH_MAX];
  int r = l_copy_cstr(p, kp, upath, sizeof kp);
  if (r != 0) return r;
  if (kp[0] == '\0') return -ENOENT;
  if (linux_ns_has_chroot(p))
    return linux_ns_resolve_path_ex(p, dirfd, kp, follow_magic, abs, (int)cap);
  {
    char exp[VFS_PATH_MAX];
    int expanded = 0;
    int fr = linux_ns_resolve_fd_subpath_base_ex(p, dirfd, kp, follow_magic,
                                                 exp, sizeof exp, &expanded);
    if (fr != 0) return fr;
    if (expanded > 0)
      return vfs_abs_path(exp, abs, (int)cap) == 0 ? 0 : -ENAMETOOLONG;
  }
  if (kp[0] == '/' || dirfd == L_AT_FDCWD)
    return vfs_abs_path(kp, abs, (int)cap) == 0 ? 0 : -ENAMETOOLONG;
  char base[VFS_PATH_MAX];
  int br = file_path_of(p, dirfd, base, sizeof base);
  if (br == -EBADF) return -EBADF;
  if (br != 0) return -ENOTDIR;
  char joined[VFS_PATH_MAX];
  int n = 0;
  for (int i = 0; base[i]; i++) {
    if (n >= VFS_PATH_MAX - 1) return -ENAMETOOLONG;
    joined[n++] = base[i];
  }
  if (n == 0 || joined[n - 1] != '/') {
    if (n >= VFS_PATH_MAX - 1) return -ENAMETOOLONG;
    joined[n++] = '/';
  }
  for (int i = 0; kp[i]; i++) {
    if (n >= VFS_PATH_MAX - 1) return -ENAMETOOLONG;
    joined[n++] = kp[i];
  }
  joined[n] = '\0';
  return vfs_abs_path(joined, abs, (int)cap) == 0 ? 0 : -ENAMETOOLONG;
}

int l_resolve_at_path(struct process *p, int dirfd, uint64_t upath,
                      char *abs, uint64_t cap) {
  return l_resolve_at_path_ex(p, dirfd, upath, 1, abs, cap);
}

int l_timespec_to_ms(struct process *p, uint64_t uts, int64_t *out_ms) {
  int64_t ts[2]; /* tv_sec, tv_nsec */
  if (l_copy_from_user(p, ts, uts, sizeof ts) != 0) return -EFAULT;
  if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000LL) return -EINVAL;
  /* Saturate rather than overflow: a 1e9-second sleep is a bug in the caller,
     not a reason to wrap into a negative delay (which the scheduler would
     treat as "no wait").  L52: the bound must NOT be 1e8 seconds.  An
     ABSOLUTE CLOCK_REALTIME deadline is ~1.79e9 seconds (2026), so a 1e8 s
     bound clamped every realtime futex deadline to 1e8 ms = 1970-01-02;
     subtracting the current realtime then went negative, became 0, and every
     glibc sem_timedwait with a 5..60 s timeout returned ETIMEDOUT at once
     (Mono's pool workers never parked; each request created a new thread and
     paid the 10-thread/s creation cap).  The cap for a *relative* wait lives
     at the callers that turn this into a wake_ms. */
  int64_t ms = ts[0] * 1000 + (ts[1] + 999999) / 1000000;
  if (ms < 0 || ts[0] > 10000000000LL) ms = 100000000LL;
  *out_ms = ms;
  return 0;
}

/* C1-k6: the same contract in microseconds, rounded UP (a deadline is never
   early).  Relative waits saturate at L_US_FOREVER (27.8 h, the old cap). */
#define L_US_FOREVER 100000000000LL
int l_timespec_to_us(struct process *p, uint64_t uts, int64_t *out_us) {
  int64_t ts[2]; /* tv_sec, tv_nsec */
  if (l_copy_from_user(p, ts, uts, sizeof ts) != 0) return -EFAULT;
  if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000LL) return -EINVAL;
  /* An absolute CLOCK_REALTIME value is ~1.8e15 us: well inside int64, so
     only an absurd tv_sec saturates (callers cap relative waits). */
  if (ts[0] > 9000000000000LL) {
    *out_us = 9000000000000000000LL;
    return 0;
  }
  *out_us = ts[0] * 1000000LL + (ts[1] + 999) / 1000;
  return 0;
}

/* ia32 timespec: tv_sec and tv_nsec are 32-bit (8 bytes total).  Reading it
   with the 64-bit l_timespec_to_us above takes tv_nsec<<32 as tv_sec and two
   adjacent words as tv_nsec, so a 100 ms futex/sem timeout became a multi-day
   wait (or EINVAL) on every 32-bit process. */
int l_timespec32_to_us(struct process *p, uint64_t uts, int64_t *out_us) {
  struct { int32_t s; int32_t ns; } ts32;
  if (l_copy_from_user(p, &ts32, uts, sizeof ts32) != 0) return -EFAULT;
  if (ts32.s < 0 || ts32.ns < 0 || ts32.ns >= 1000000000) return -EINVAL;
  if (ts32.s > 9000000000) {
    *out_us = 9000000000000000000LL;
    return 0;
  }
  *out_us = (int64_t)ts32.s * 1000000LL + ((int64_t)ts32.ns + 999) / 1000;
  return 0;
}

/* ---- l_tab_core --------------------------------------------------------- */

/* Linux getpid() is the TGID, not the calling thread's tid.  In this kernel a
 * thread IS a pid slot, so returning p->pid made a worker's getpid() differ
 * from the group leader's.  glibc depends on the equality: its SIGCANCEL
 * handler refuses to cancel unless si_pid == getpid() (nptl/pthread_cancel.c),
 * and user code that tags logs/state with getpid() expects one value per
 * process.  gettid() keeps the per-thread number. */
static int l_core_getpid(struct process *p, struct trap_frame *tf) {
  int pid = p ? linux_ns_getpid(p) : -1;
  tf->regs[0] = (uint64_t)(int64_t)pid;
  return 1;
}

static int l_core_gettid(struct process *p, struct trap_frame *tf) {
  int tid = p ? linux_ns_gettid(p) : -1;
  tf->regs[0] = (uint64_t)(int64_t)tid;
  return 1;
}

static int l_core_getppid(struct process *p, struct trap_frame *tf) {
  tf->regs[0] = p ? (uint64_t)(int64_t)linux_ns_getppid(p) : 0;
  return 1;
}

/* set_tid_address(tidptr): C1-k6 (docs/cp-k6.md §3) -- the address is now
   KEPT as the thread's clear_child_tid, as Linux does, so the thread's exit
   zeroes it and futex-wakes a waiter (process_thread_exit, GB-021).  It was
   only answered.  musl passes &__thread_list_lock for the main thread: a
   main thread that pthread_exit()s holds that lock and relies on the kernel
   to release it, so the remaining threads could never exit or create a
   thread again (linux_probe_killgrp K7: the group was never reaped). */
static int l_core_set_tid(struct process *p, struct trap_frame *tf) {
  if (p) p->clear_child_tid = l_arg(tf, 0);
  tf->regs[0] = p ? (uint64_t)(int64_t)linux_ns_gettid(p) : 0;
  return 1;
}

static int l_core_yield(struct process *p, struct trap_frame *tf) {
  (void)p;
  tf->regs[0] = 0;
  return 1;
}

/* gettimeofday(timeval *tv, void *tz).  struct timeval on x86_64 is 16 bytes:
   tv_sec is a 64-bit long, tv_usec a 64-bit long.  The legacy arm of the switch
   wrote tv_sec as a 32-bit word, which also lands in the low half of tv_sec and
   leaves tv_usec untouched -- a caller that reads usec gets whatever was on its
   stack.  A real Linux program reads this every frame (Doom's I_GetTime), so
   the 64-bit form is the only acceptable one. */
static int l_core_gettimeofday(struct process *p, struct trap_frame *tf) {
  uint64_t tv = l_arg(tf, 0);
  if (tv != 0) {
    /* M6/L43: gettimeofday is CLOCK_REALTIME, not uptime.  It used to answer
       timer_get_ms(), which broke every caller that builds an ABSOLUTE
       deadline from it: Mono's mono_os_sem_timedwait() does
       `gettimeofday() + timeout_ms` and passes it to sem_timedwait(), glibc
       turns that into futex(FUTEX_WAIT_BITSET|FUTEX_CLOCK_REALTIME), and the
       kernel compares it against hb_clock_realtime_ms() -- so a 5..60 s
       threadpool park became "56 years in the past" and returned -ETIMEDOUT
       at once.  Measured: sem_mono_deadline elapsed_ms=0 in the guest vs 50
       on the host (tools/gate/t3_linux_probe.sh clock).  time(2) below already
       used the RTC clock; this makes the two agree, as Linux does. */
    extern uint64_t hb_clock_realtime_us(void);
    uint64_t us = hb_clock_realtime_us(); /* C1-k6: microseconds */
    uint64_t out[2];
    out[0] = us / 1000000;
    out[1] = us % 1000000;
    int r = l_copy_to_user(p, tv, out, sizeof out);
    if (r != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
  }
  tf->regs[0] = 0;
  return 1;
}

/* Block the caller until `deadline_us` (timer_get_us base) without spinning
   (the 30-second deadlock law: a compat syscall that blocks must deschedule,
   exactly like SYS_SLEEP does).  tf->regs[0] is written BEFORE the switch:
   schedule(tf,0) saves this frame and never returns here (the process resumes
   through enter_user_space with the saved frame), so a value stored after the
   call is never what the guest sees.  Measured: with the store after the call,
   nanosleep returned rax == 35 (the syscall number) and the probe read it as a
   positive error.  C1-k6: the deadline is in microseconds and a per-CPU
   one-shot meets it (process.c hrt_cover_locked), so nanosleep(1 ms) costs
   ~1 ms, not the next 10 ms tick. */
static void l_block_until_us(struct trap_frame *tf, uint64_t deadline_us, int nr,
                             int rewind) {
  struct process *cur = current_process();
  if (!cur || deadline_us <= timer_get_us()) {
    tf->regs[0] = 0;
    return;
  }
  /* M6/L33: Linux's nanosleep checks signal_pending() before it sleeps and
     answers -EINTR when a signal the thread would take is already pending.
     The handler runs at this syscall's trap exit, before user code sees the
     return. */
  if (linux_compat_sig_deliverable(cur)) {
    tf->regs[0] = (uint64_t)(int64_t)-EINTR;
    return;
  }
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  if (cur->state == PROC_STATE_EXITED || cur->state == PROC_STATE_THREAD_DONE) {
    /* C1-thr: killed while inside the syscall; never re-park the dead. */
    spinlock_release_irqrestore(&proc_lock, flags);
    tf->regs[0] = (uint64_t)(int64_t)-EINTR;
    return;
  }
  proc_set_deadline_us(cur, deadline_us);
  if (rewind) {
    /* A slice of a longer wait (the CPU-time clock): the syscall re-runs on
       wake (rax is still its number) and re-checks its absolute target; a
       signal wake re-runs it too and the entry check above answers -EINTR
       (l_park's contract, kind 2). */
    cur->sig_park_kind = 2;
    cur->sig_park_nr = 0;
  } else {
    tf->regs[0] = 0;
    cur->sig_park_kind = 1; /* not rewound: a signal wake returns -EINTR */
    cur->sig_park_nr = nr;  /* identity for the SA_RESTART restart */
  }
  cur->state = PROC_STATE_BLOCKED;
  spinlock_release_irqrestore(&proc_lock, flags);
  if (rewind) {
#if defined(__x86_64__)
    if ((tf->cs & 3) == 3) tf->elr -= 2;
#else
    tf->elr -= 4;
#endif
    save_context(cur, tf);
  }
  schedule(tf, 0);
}

/* Park the caller until `deadline_us` with the syscall REWOUND, so it
 * re-executes on wake and re-checks whatever condition it was waiting for.
 * This is the one exported blocking primitive for subsystem files that need a
 * bounded retry loop (linux_compat_shm.c's SysV semop is the first user): the
 * scheduler park is real, so a waiter never spins, and a signal wake answers
 * the re-executed syscall with -EINTR through the normal entry check. */
void linux_compat_park_retry(struct trap_frame *tf, uint64_t deadline_us, int nr) {
  l_block_until_us(tf, deadline_us, nr, 1);
}

static int l_core_nanosleep(struct process *p, struct trap_frame *tf) {
  int64_t us = 0;
  int r = l_timespec_to_us(p, l_arg(tf, 0), &us);
  if (r != 0) {
    tf->regs[0] = (uint64_t)(int64_t)r;
    return 1;
  }
  if (us > L_US_FOREVER) us = L_US_FOREVER;
  /* C1-k6 round 2: `rem` is written if a signal ends the sleep */
  p->ns_rem_uptr = l_arg(tf, 1);
  p->ns_rem_deadline = timer_get_us() + (uint64_t)us;
  if (us > 0) l_block_until_us(tf, p->ns_rem_deadline, L_SYS_nanosleep, 0);
  else tf->regs[0] = 0;
  return 1;
}

/* C1-k6 (docs/cp-k6.md §2): clock_nanosleep(clockid, flags, req, rem) for
   every clock Linux sleeps on, relative and TIMER_ABSTIME:
     REALTIME(0), TAI(11), REALTIME_ALARM(8): the realtime clock;
     MONOTONIC(1), BOOTTIME(7), BOOTTIME_ALARM(9): timer_get_us (no suspend);
     PROCESS_CPUTIME_ID(2) and a process CPU clock of this group: the group's
       CPU time, met by parking in slices and re-checking.
   Linux has no nsleep for MONOTONIC_RAW(4), REALTIME_COARSE(5),
   MONOTONIC_COARSE(6) or THREAD_CPUTIME_ID(3): -EOPNOTSUPP (95).  Anything
   else is -EINVAL.  An absolute deadline already past returns 0 at once.  A
   relative REALTIME sleep does not follow clock_settime (there is none). */
#define L_CLK_REALTIME 0
#define L_CLK_MONOTONIC 1
#define L_CLK_PROCESS_CPUTIME 2
#define L_CLK_THREAD_CPUTIME 3
#define L_CLK_MONOTONIC_RAW 4
#define L_CLK_REALTIME_COARSE 5
#define L_CLK_MONOTONIC_COARSE 6
#define L_CLK_BOOTTIME 7
#define L_CLK_REALTIME_ALARM 8
#define L_CLK_BOOTTIME_ALARM 9
#define L_CLK_TAI 11
#define L_CPU_SLICE_US 1000
static int l_core_clock_nanosleep(struct process *p, struct trap_frame *tf) {
  extern uint64_t hb_clock_realtime_us(void);
  int clk = (int)l_argi(tf, 0);
  int64_t flags = l_argi(tf, 1);
  int abstime = (flags & 1) != 0; /* TIMER_ABSTIME; other bits are ignored */
  int kind; /* 0 realtime, 1 monotonic, 2 group CPU time */
  if (clk == L_CLK_REALTIME || clk == L_CLK_TAI || clk == L_CLK_REALTIME_ALARM)
    kind = 0;
  else if (clk == L_CLK_MONOTONIC || clk == L_CLK_BOOTTIME ||
           clk == L_CLK_BOOTTIME_ALARM)
    kind = 1;
  else if (clk == L_CLK_PROCESS_CPUTIME)
    kind = 2;
  else if (clk == L_CLK_THREAD_CPUTIME || clk == L_CLK_MONOTONIC_RAW ||
           clk == L_CLK_REALTIME_COARSE || clk == L_CLK_MONOTONIC_COARSE)
    kind = -95;
  else if (clk < 0) {
    /* A dynamic CPU clock: ~pid << 3 | type, type 0 PROF 1 VIRT 2 SCHED,
       bit 2 per-thread.  Linux: a per-thread clock has no nsleep (EINVAL
       for the caller's own thread, EOPNOTSUPP otherwise -- EINVAL here);
       a process clock sleeps on that process's CPU time.  Only this group
       is supported; another pid is EINVAL. */
    int type = clk & 7;
    int pid = ~(clk >> 3);
    struct process *g = process_group(p);
    if ((type & 3) == 3 || (type & 4)) kind = -22;
    else if (pid != 0 && (!g || pid != g->pid)) kind = -22;
    else kind = 2;
  } else
    kind = -22;
  if (kind < 0) {
    tf->regs[0] = (uint64_t)(int64_t)kind;
    return 1;
  }
  int64_t us = 0;
  int r = l_timespec_to_us(p, l_arg(tf, 2), &us);
  if (r != 0) {
    tf->regs[0] = (uint64_t)(int64_t)r;
    return 1;
  }
  uint64_t mono = timer_get_us();
  if (kind == 2) {
    /* CPU time: the target is absolute in group-CPU microseconds.  A
       relative request is anchored once per call (p->cns_cpu_*), keyed by
       the call site and the req pointer so a restart re-uses it. */
    struct ho_rusage ru;
    process_rusage(p, 0, &ru);
    uint64_t cpu_now = (uint64_t)(ru.ru_utime_sec + ru.ru_stime_sec) * 1000000ULL +
                       (uint64_t)(ru.ru_utime_usec + ru.ru_stime_usec);
    uint64_t target;
    if (abstime) {
      target = (uint64_t)us;
    } else if (p->cns_cpu_pc == p->sys_entry_pc && p->cns_cpu_req == l_arg(tf, 2) &&
               p->cns_cpu_target) {
      target = p->cns_cpu_target;
    } else {
      if (us > L_US_FOREVER) us = L_US_FOREVER;
      target = cpu_now + (uint64_t)us;
      p->cns_cpu_pc = p->sys_entry_pc;
      p->cns_cpu_req = l_arg(tf, 2);
      p->cns_cpu_target = target;
    }
    if (cpu_now >= target) {
      p->cns_cpu_target = 0;
      tf->regs[0] = 0;
      return 1;
    }
    uint64_t left = target - cpu_now;
    if (left > L_CPU_SLICE_US) left = L_CPU_SLICE_US;
    if (linux_compat_sig_deliverable(p)) p->cns_cpu_target = 0;
    l_block_until_us(tf, mono + left, L_SYS_clock_nanosleep, 1);
    return 1;
  }
  uint64_t deadline;
  if (!abstime) {
    if (us > L_US_FOREVER) us = L_US_FOREVER;
    deadline = mono + (uint64_t)us;
    /* C1-k6 round 2: a relative sleep's `rem` is written if a signal ends it */
    p->ns_rem_uptr = l_arg(tf, 3);
    p->ns_rem_deadline = deadline;
  } else if (kind == 1) {
    deadline = (uint64_t)us; /* CLOCK_MONOTONIC is timer_get_us (b8cc46c8) */
  } else {
    uint64_t rt = hb_clock_realtime_us();
    deadline = ((uint64_t)us > rt) ? mono + ((uint64_t)us - rt) : 0;
  }
  if (deadline > mono) {
    if (deadline - mono > (uint64_t)L_US_FOREVER) deadline = mono + L_US_FOREVER;
    l_block_until_us(tf, deadline, L_SYS_clock_nanosleep, 0);
  } else {
    tf->regs[0] = 0;
  }
  return 1;
}

/* time(2): `time_t time(time_t *tloc)` — seconds since the epoch, and the
   same value stored through tloc when it is not NULL.  Source of truth is the
   kernel's boot-anchored RTC clock (hb_clock_realtime_ms), so the answer
   matches gettimeofday's wall clock rather than uptime.  A write fault on
   tloc must still deliver the value (Linux's copy_to_user failure is ignored
   for time(2)?  no: it returns -EFAULT), so report -EFAULT without a value. */
static int l_core_time(struct process *p, struct trap_frame *tf) {
  extern uint64_t hb_clock_realtime_ms(void);
  uint64_t tloc = l_arg(tf, 0);
  uint64_t secs = hb_clock_realtime_ms() / 1000ULL;
  if (tloc != 0) {
    if (l_copy_to_user(p, tloc, &secs, sizeof secs) != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
  }
  tf->regs[0] = secs;
  return 1;
}

/* Gate C1/C2: Linux getrandom(318) — accepts GRND_NONBLOCK(1), GRND_RANDOM(2),
 * GRND_INSECURE(4) (rejecting unknown bits and GRND_RANDOM|GRND_INSECURE with
 * -EINVAL).  Required by Debian 13 Python 3.13 (_Py_HashRandomization_Init
 * passes GRND_NONBLOCK) and unattended-upgrades, while leaving native
 * SYS_GETRANDOM (RANDTST.BIN) untouched. */
static int l_core_getrandom(struct process *p, struct trap_frame *tf) {
  extern int net_get_random_bytes(void *buf, uint32_t len);
  uint64_t ubuf = l_arg(tf, 0);
  uint64_t len = l_arg(tf, 1);
  uint32_t flags = (uint32_t)l_arg(tf, 2);
  if ((flags & ~7u) != 0 || (flags & (2u | 4u)) == (2u | 4u)) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  if (len == 0) {
    tf->regs[0] = 0;
    return 1;
  }
  if (len > (1u << 20)) len = (1u << 20);
  uint8_t kbuf[512];
  uint64_t done = 0;
  while (done < len) {
    uint32_t chunk = (len - done) > sizeof kbuf ? (uint32_t)sizeof kbuf
                                                : (uint32_t)(len - done);
    int n = net_get_random_bytes(kbuf, chunk);
    if (n <= 0) {
      tf->regs[0] = done > 0 ? done : (uint64_t)(int64_t)-EIO;
      return 1;
    }
    if (l_copy_to_user(p, ubuf + done, kbuf, (uint64_t)n) != 0) {
      tf->regs[0] = done > 0 ? done : (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
    done += (uint64_t)n;
  }
  tf->regs[0] = done;
  return 1;
}

#if defined(KERNEL_MODE_TEST) && defined(__x86_64__)
/* C1-k6: private L_SYS_hb_wfi_test (0x4845, test kernels only, far above
   every real x86_64 number): process.c sched_wfi_test_op, for
   linux_probe_wfibound.  Release kernels answer -ENOSYS. */
#define L_SYS_hb_wfi_test 0x4845
static int l_core_wfi_test(struct process *p, struct trap_frame *tf) {
  (void)p;
  extern int64_t sched_wfi_test_op(int op, int64_t a);
  tf->regs[0] = (uint64_t)sched_wfi_test_op((int)l_arg(tf, 0), (int64_t)l_arg(tf, 1));
  return 1;
}
#define L_WFI_TEST_ENT {L_SYS_hb_wfi_test, l_core_wfi_test, "hb_wfi_test"}, L_TRAPPROF_ENT
/* C1-k7: private L_SYS_hb_trapprof (0x4B37, test kernels only): the syscall
   path's cycles per segment, for linux_probe_sysc (arch/x64/trapprof.c). */
#define L_SYS_hb_trapprof 0x4B37
static int l_core_trapprof(struct process *p, struct trap_frame *tf) {
  extern int64_t trap_prof_op(struct process *p, int op, uint64_t a1, uint64_t a2);
  tf->regs[0] = (uint64_t)trap_prof_op(p, (int)l_arg(tf, 0), l_arg(tf, 1), l_arg(tf, 2));
  return 1;
}
#define L_TRAPPROF_ENT {L_SYS_hb_trapprof, l_core_trapprof, "hb_trapprof"},
#else
#define L_WFI_TEST_ENT
#endif

static const struct l_sysent l_tab_core[] = { L_WFI_TEST_ENT {L_SYS_time, l_core_time, "time"}, {L_SYS_gettimeofday, l_core_gettimeofday, "gettimeofday"}, {L_SYS_nanosleep, l_core_nanosleep, "nanosleep"}, {L_SYS_clock_nanosleep, l_core_clock_nanosleep, "clock_nanosleep"}, {L_SYS_getpid, l_core_getpid, "getpid"}, {L_SYS_getppid, l_core_getppid, "getppid"}, {L_SYS_gettid, l_core_gettid, "gettid"}, {L_SYS_set_tid_address, l_core_set_tid, "set_tid_address"}, {L_SYS_sched_yield, l_core_yield, "sched_yield"}, {L_SYS_getrandom, l_core_getrandom, "getrandom"},
  L_SYSENT_END
};

/* ---- dispatcher --------------------------------------------------------- */

/* M6/L36: the generic stack-parity skew detector.
 *
 * A syscall site (the instruction after `syscall`) is a fixed point in code:
 * a compiled function's frame puts RSP at a fixed distance from its entry, and
 * every caller maintains the psABI invariant, so the PARITY of %rsp at that
 * site is constant for the life of the process.  If the same (thread, site)
 * pair is ever seen with the other parity, something moved %rsp by 8 bytes --
 * exactly what Mono's trampoline check (`and $15; cmp $0`) dies on.  This
 * catches the moment of the skew, with no knowledge of any layout. */
#if defined(KERNEL_MODE_TEST) || defined(KERNEL_MODE_UNIT_TEST)
struct l_skw_site {
  uint64_t rip;
  uint32_t pid;
  uint8_t par;
  uint8_t used;
};
static struct l_skw_site l_skw[512];
static int l_skw_rows;

static void l_skw_check(struct process *p, struct trap_frame *tf) {
  uint64_t rip = tf->elr;
  uint64_t usp = l_user_sp(tf);
  uint8_t par = (uint8_t)(usp & 15);
  if (!rip)
    return;
  struct l_skw_site *slot = 0;
  /* C1-k6 round 2 (docs/cp-k6.md §12): a hashed probe of 8 entries, not a
     linear search of all 512 on every Linux-ABI syscall (it was the largest
     fixed cost of a syscall).  A site that finds its 8 entries full is not
     recorded, as a full table never recorded one. */
  uint32_t h = (uint32_t)(((rip >> 1) ^ (rip >> 13) ^ ((uint64_t)p->pid * 0x9E3779B1u)) & 511);
  for (int k = 0; k < 8; k++) {
    int i = (int)((h + (uint32_t)k) & 511);
    if (l_skw[i].used && l_skw[i].pid == (uint32_t)p->pid &&
        l_skw[i].rip == rip) {
      if (l_skw[i].par != par && l_skw_rows < 12) {
        l_skw_rows++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[SKW] pid=");
        kl_i(&kl, p->pid);
        kl_s(&kl, " rip=0x");
        kl_hex(&kl, (unsigned long)rip);
        kl_s(&kl, " was=");
        kl_i(&kl, (int)l_skw[i].par);
        kl_s(&kl, " now=");
        kl_i(&kl, (int)par);
        kl_s(&kl, " rsp=0x");
        kl_hex(&kl, (unsigned long)usp);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
      /* C1-k7: a global table: store only on a change (it is almost never) */
      if (l_skw[i].par != par)
        l_skw[i].par = par;
      return;
    }
    if (!l_skw[i].used && !slot)
      slot = &l_skw[i];
  }
  if (slot) {
    slot->used = 1;
    slot->pid = (uint32_t)p->pid;
    slot->rip = rip;
    slot->par = par;
  }
}
#endif /* KERNEL_MODE_TEST || KERNEL_MODE_UNIT_TEST */

#ifndef __x86_64__
/* ARM64 flat-binary Limine slide adjustment: Limine loads hobbyos.bin at a
   runtime slide (e.g. +0x3FA000000) without relocating .rodata pointer tables.
   Any table/function/string pointer read from static const struct l_sysent
   arrays still carries its 0x40080000-anchored link address when slide != 0. */
static inline uint64_t l_arm_kslide(void) {
  extern char _start[];
  return (uint64_t)(uintptr_t)_start - 0x40080000ULL;
}
static inline const struct l_sysent *l_slide_tab(const struct l_sysent *t) {
  if (!t) return 0;
  uint64_t u = (uint64_t)(uintptr_t)t;
  uint64_t s = l_arm_kslide();
  if (s && u >= 0x40080000ULL && u < 0x46000000ULL)
    return (const struct l_sysent *)(uintptr_t)(u + s);
  return t;
}
static inline l_sys_fn l_slide_fn(l_sys_fn fn) {
  if (!fn) return 0;
  uint64_t u = (uint64_t)(uintptr_t)fn;
  uint64_t s = l_arm_kslide();
  if (s && u >= 0x40080000ULL && u < 0x46000000ULL)
    return (l_sys_fn)(uintptr_t)(u + s);
  return fn;
}
#ifdef RW_TRACE_MEM
static inline const char *l_slide_str(const char *str) {
  if (!str) return 0;
  uint64_t u = (uint64_t)(uintptr_t)str;
  uint64_t s = l_arm_kslide();
  if (s && u >= 0x40080000ULL && u < 0x46000000ULL)
    return (const char *)(uintptr_t)(u + s);
  return str;
}
#endif
#else
static inline const struct l_sysent *l_slide_tab(const struct l_sysent *t) { return t; }
static inline l_sys_fn l_slide_fn(l_sys_fn fn) { return fn; }
#ifdef RW_TRACE_MEM
static inline const char *l_slide_str(const char *str) { return str; }
#endif
#endif

int linux_compat_dispatch(struct process *p, struct trap_frame *tf, uint64_t nr) {
#if defined(KERNEL_MODE_TEST) || defined(KERNEL_MODE_UNIT_TEST)
  if (p && nr != L_SYS_rt_sigreturn && !(p->abi_flags & PROC_FLAG_LINUX_IA32))
    l_skw_check(p, tf);
#endif
  if (p) {
    /* C1-thr: a park's signal bookkeeping belongs to ONE syscall.  It used
       to outlive it: a nanosleep that ended by timeout left sig_park_kind=1
       and sig_park_nr=35, a later read(2) parked through the native -2
       restart, and the next SA_RESTART signal "restarted" that read as a
       nanosleep -- rewinding the already-rewound PC two more bytes into the
       middle of an instruction (measured: linux_probe_thr L-read, SIGSEGV at
       a PC on the thread's stack).  Each park sets its own kind. */
    p->sig_park_kind = 0;
    p->sig_park_nr = 0;
    p->sys_entry_pc = tf->elr;
    p->poll_waiting = 0; /* C1-k4: a poll registration belongs to one syscall */
    if (!p->ns_rem_pending) p->ns_rem_uptr = 0; /* C1-k6 round 2: one sleep's */
  }
#ifdef RW_SC_RING
  /* L85: open a history slot BEFORE the handler runs, so a fault inside the
     handler (or in its copy_to_user/copy_from_user) still names the call and
     the arguments it was given; the return value is filled on the way out. */
  int sh_ix = -1;
  if (p) {
    sh_ix = p->sc_hist_at & (SC_HIST_N - 1);
    p->sc_hist[sh_ix].nr = (uint16_t)nr;
    p->sc_hist[sh_ix].done = 0;
    p->sc_hist[sh_ix].arg[0] = l_arg(tf, 0);
    p->sc_hist[sh_ix].arg[1] = l_arg(tf, 1);
    p->sc_hist[sh_ix].arg[2] = l_arg(tf, 2);
    p->sc_hist[sh_ix].arg[3] = l_arg(tf, 3);
    p->sc_hist[sh_ix].ret = 0;
    p->sc_hist[sh_ix].rip = tf->elr;
    p->sc_hist_at = (uint8_t)((sh_ix + 1) & (SC_HIST_N - 1));
  }
#define L_DISPATCH_RET(v)                                                     \
  do {                                                                        \
    TP_MARK(TP_HANDLER);                                                      \
    if (sh_ix >= 0) {                                                         \
      p->sc_hist[sh_ix].ret = (int64_t)tf->regs[0];                           \
      p->sc_hist[sh_ix].done = 1;                                             \
    }                                                                         \
    /* FAT flushes land here, on the way OUT of a syscall: no filesystem lock */\
    /* is held at this point, so a device write can never run under fat_lock. */\
    fat16_syscall_exit_fast((long)nr);                                        \
    return (v);                                                               \
  } while (0)
#else
#define L_DISPATCH_RET(v) do { TP_MARK(TP_HANDLER); fat16_syscall_exit_fast((long)nr); return (v); } while (0)
#endif
  /* C1-k6 round 2 (docs/cp-k6.md §12): the table walk -- three optional
     decline-capable tables, then the first match in the main tables -- was a
     linear search of every table on every syscall (all of them, for a
     number only the native switch handles, like read or write).  The tables
     are link-time constants, so the walk's result per number is computed
     once and kept: the same handlers, in the same order. */
  struct l_dc_ent {
    uint8_t built;
    const struct l_sysent *pre[3];
    const struct l_sysent *fin;
    const struct l_sysent *fin_tab;
  };
  static struct l_dc_ent l_dc[512];
  const struct l_sysent *const tables[] = {
    l_tab_core,
    (const struct l_sysent *)l_tab_cred,
    (const struct l_sysent *)l_tab_ns,
    (const struct l_sysent *)l_tab_seccomp,
    (const struct l_sysent *)l_tab_fd,
    (const struct l_sysent *)l_tab_mem,
    (const struct l_sysent *)l_tab_proc,
    (const struct l_sysent *)l_tab_misc,
    (const struct l_sysent *)l_tab_thr,
    (const struct l_sysent *)l_tab_tmr,
    (const struct l_sysent *)l_tab_shm,
    (const struct l_sysent *)l_tab_cons,
    (const struct l_sysent *)l_tab_arm64,
  };
  struct l_dc_ent dcl;
  struct l_dc_ent *dc = nr < 512 ? &l_dc[nr] : &dcl;
  if (nr >= 512 || !__atomic_load_n(&dc->built, __ATOMIC_ACQUIRE)) {
    struct l_dc_ent e = {0};
    const struct l_sysent *const pres[3] = {l_tab_tmpfs, l_tab_ext2, l_tab_vfsx};
    for (int k = 0; k < 3; k++) {
      const struct l_sysent *ptab = l_slide_tab(pres[k]);
      if (!ptab) continue;
      for (unsigned i = 0; ptab[i].fn; i++)
        if (ptab[i].nr >= 0 && (uint64_t)(int64_t)ptab[i].nr == nr) {
          e.pre[k] = &ptab[i];
          break;
        }
    }
    for (unsigned t = 0; t < sizeof tables / sizeof tables[0] && !e.fin; t++) {
      const struct l_sysent *tab = l_slide_tab(tables[t]);
      if (!tab) continue;
      for (unsigned i = 0; tab[i].fn; i++)
        if (tab[i].nr >= 0 && (uint64_t)(int64_t)tab[i].nr == nr) {
          e.fin = &tab[i];
          e.fin_tab = tab;
          break;
        }
    }
    if (nr < 512) {
      dc->pre[0] = e.pre[0];
      dc->pre[1] = e.pre[1];
      dc->pre[2] = e.pre[2];
      dc->fin = e.fin;
      dc->fin_tab = e.fin_tab;
      __atomic_store_n(&dc->built, 1, __ATOMIC_RELEASE);
    } else {
      dcl = e;
    }
  }
  TP_MARK(TP_DISP_PRE);
  /* Gate C6c: evaluate seccomp-BPF filter chain BEFORE any compat table or
     legacy trap.c syscall handler runs. */
  if (linux_seccomp_check(p, tf, nr)) L_DISPATCH_RET(1);
  if (linux_ns_check_ro(p, tf, nr)) L_DISPATCH_RET(1);
  for (int k = 0; k < 3; k++) {
    if (!dc->pre[k]) continue;
    int _t = l_slide_fn(dc->pre[k]->fn)(p, tf);
    if (_t) L_DISPATCH_RET(_t);
  }
  if (dc->fin) {
#ifdef RW_TRACE_MEM
    /* The memory table is traced here, not in each handler: every handler
       has several exits and a second exit path would drift.  Arguments are
       read BEFORE the call (the handler writes regs[0]) and the return
       value is what the handler left in regs[0]. */
    if (dc->fin_tab == l_slide_tab((const struct l_sysent *)l_tab_mem)) {
      uint64_t a0 = l_arg(tf, 0), a1 = l_arg(tf, 1), a2 = l_arg(tf, 2);
      uint64_t a3 = l_arg(tf, 3), a4 = l_arg(tf, 4), a5 = l_arg(tf, 5);
      int64_t r = l_slide_fn(dc->fin->fn)(p, tf);
      l_mem_trace(l_slide_str(dc->fin->name), p, a0, a1, a2, a3, a4, a5,
                  (int64_t)tf->regs[0]);
      L_DISPATCH_RET((int)r);
    }
#endif
    int _r = l_slide_fn(dc->fin->fn)(p, tf);
    L_DISPATCH_RET(_r);
  }
  L_DISPATCH_RET(0);
#undef L_DISPATCH_RET
}

/* ---- [LCOMPAT] tracer --------------------------------------------------- */

#define LCOMPAT_SEEN 64
#define LCOMPAT_REPORTS 96
static uint64_t lcompat_seen[LCOMPAT_SEEN];
static int lcompat_reports;

void linux_compat_unhandled(struct process *p, uint64_t nr, uint64_t rip,
                            uint64_t rdi) {
  int slot = (int)(nr % LCOMPAT_SEEN);
  if (lcompat_seen[slot] == nr + 1) return; /* already reported on this boot */
  lcompat_seen[slot] = nr + 1;
  if (lcompat_reports >= LCOMPAT_REPORTS) return;
  lcompat_reports++;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[LCOMPAT] ENOSYS nr=");
  kl_i(&kl, (long)nr);
  kl_s(&kl, " name=");
  kl_s(&kl, p && p->name[0] ? p->name : "?");
  kl_s(&kl, " pid=");
  kl_i(&kl, p ? (long)p->pid : -1);
  kl_s(&kl, " rip=");
  kl_hex(&kl, (unsigned long)rip);
  /* GB-199: the first unhandled syscall of an entered ld.so is the named stop;
     rdi is the argument that says which path/resource it asked for. */
  kl_s(&kl, " rdi=");
  kl_hex(&kl, (unsigned long)rdi);
  kl_s(&kl, "\n");
  kl_emit(&kl);
}

#ifdef __x86_64__
/* =========================================================================
 * Wave 2 IA-32e Section: linux_compat_ia32_dispatch() & 32-bit adapters
 * ========================================================================= */

#define LCOMPAT32_SEEN 64
#define LCOMPAT32_REPORTS 96
static uint64_t lcompat32_seen[LCOMPAT32_SEEN];
static int lcompat32_reports;

static void l_ia32_unhandled(struct process *p, uint64_t nr, uint64_t rip,
                             uint64_t ebx) {
  int slot = (int)(nr % LCOMPAT32_SEEN);
  if (lcompat32_seen[slot] == nr + 1) return;
  lcompat32_seen[slot] = nr + 1;
  if (lcompat32_reports >= LCOMPAT32_REPORTS) return;
  lcompat32_reports++;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[LCOMPAT32] ENOSYS nr=");
  kl_i(&kl, (long)nr);
  kl_s(&kl, " name=");
  kl_s(&kl, p && p->name[0] ? p->name : "?");
  kl_s(&kl, " pid=");
  kl_i(&kl, p ? (long)p->pid : -1);
  kl_s(&kl, " rip=");
  kl_hex(&kl, (unsigned long)rip);
  kl_s(&kl, " ebx=");
  kl_hex(&kl, (unsigned long)ebx);
  kl_s(&kl, "\n");
  kl_emit(&kl);
}

static inline int l_ia32_ret(struct trap_frame *tf, int64_t v) {
  tf->regs[0] = (uint64_t)v;
  return 1;
}

static int l_ia32_park(struct process *p, struct trap_frame *tf) {
  if (p) {
    if (linux_compat_sig_deliverable(p))
      return l_ia32_ret(tf, -EINTR);
    p->sig_park_kind = 2;
    p->sig_park_nr = 0;
  }
  if ((tf->cs & 3u) == 3u) tf->elr -= 2; /* rewind int $0x80 */
  save_context(p, tf);
  schedule(tf, 0);
  return 1;
}

/* Dispatch a 64-bit compat table entry with explicit synthetic args (ONLY for
 * non-blocking / non-rewinding handlers!). */
static int l_ia32_fwd64_args(struct process *p, struct trap_frame *tf,
                             uint64_t nr64, uint64_t a0, uint64_t a1,
                             uint64_t a2, uint64_t a3, uint64_t a4,
                             uint64_t a5) {
  struct trap_frame tf64 = *tf;
  tf64.vector = 0x80u;
  tf64.regs[0] = nr64;
  tf64.regs[5] = a0;
  tf64.regs[4] = a1;
  tf64.regs[3] = a2;
  tf64.regs[9] = a3;
  tf64.regs[7] = a4;
  tf64.regs[8] = a5;
  int hit = linux_compat_dispatch(p, &tf64, nr64);
  if (hit) {
    tf->regs[0] = tf64.regs[0];
    return 1;
  }
  return 0;
}

/* Forward a 64-bit compat table entry whose arguments are 1:1 with IA-32's
 * zero-extended (ebx, ecx, edx, esi, edi, ebp) without modifying tf->regs[1..6]. */
static int l_ia32_fwd_same(struct process *p, struct trap_frame *tf,
                           uint64_t nr64) {
  return linux_compat_dispatch(p, tf, nr64);
}

static int l_ia32_stat_fill(struct process *p, struct trap_frame *tf,
                            const struct k_stat *ks, uint64_t ubuf,
                            int is64) {
  if (is64) {
    struct l_ia32_stat64 s;
    for (unsigned i = 0; i < sizeof s; i++) ((uint8_t *)&s)[i] = 0;
    s.st_dev = (uint64_t)ks->st_dev;
    s.__st_ino = (uint32_t)ks->st_ino;
    s.st_mode = ks->st_mode;
    s.st_nlink = (uint32_t)ks->st_nlink;
    s.st_uid = ks->st_uid;
    s.st_gid = ks->st_gid;
    s.st_rdev = (uint64_t)ks->st_rdev;
    s.st_size = (int64_t)ks->st_size;
    s.st_blksize = ks->st_blksize ? (uint32_t)ks->st_blksize : 4096u;
    s.st_blocks = (uint64_t)ks->st_blocks;
    s.l_st_atime = (uint32_t)ks->st_atime;
    s.l_st_mtime = (uint32_t)ks->st_mtime;
    s.l_st_ctime = (uint32_t)ks->st_ctime;
    s.st_ino = (uint64_t)ks->st_ino;
    return l_copy_to_user(p, ubuf, &s, sizeof s) == 0 ? 0 : -EFAULT;
  }
  struct l_ia32_stat s;
  for (unsigned i = 0; i < sizeof s; i++) ((uint8_t *)&s)[i] = 0;
  s.st_dev = (uint32_t)ks->st_dev;
  s.st_ino = (uint32_t)ks->st_ino;
  s.st_mode = (uint16_t)ks->st_mode;
  s.st_nlink = (uint16_t)ks->st_nlink;
  s.st_uid = (uint16_t)ks->st_uid;
  s.st_gid = (uint16_t)ks->st_gid;
  s.st_rdev = (uint32_t)ks->st_rdev;
  s.st_size = (uint32_t)ks->st_size;
  s.st_blksize = ks->st_blksize ? (uint32_t)ks->st_blksize : 4096u;
  s.st_blocks = (uint32_t)ks->st_blocks;
  s.l_st_atime = (uint32_t)ks->st_atime;
  s.l_st_mtime = (uint32_t)ks->st_mtime;
  s.l_st_ctime = (uint32_t)ks->st_ctime;
  (void)tf;
  return l_copy_to_user(p, ubuf, &s, sizeof s) == 0 ? 0 : -EFAULT;
}

static int l_ia32_stat_at(struct process *p, struct trap_frame *tf, int dirfd,
                          uint64_t upath, uint64_t ubuf, int flags, int is64) {
  extern int file_stat_path_ex(struct process *p, const char *path, int follow,
                               struct k_stat *st, int *errp);
  if (flags & ~(L_AT_SYMLINK_NOFOLLOW | L_AT_EMPTY_PATH | 0x800 /* AT_NO_AUTOMOUNT */))
    return l_ia32_ret(tf, -EINVAL);
  char path[VFS_PATH_MAX];
  int r = l_copy_cstr(p, path, upath, sizeof path);
  if (r != 0) return l_ia32_ret(tf, r);
  struct k_stat ks;
  int err = 0;
  if (path[0] == '\0') {
    if (!(flags & L_AT_EMPTY_PATH)) return l_ia32_ret(tf, -ENOENT);
    if (dirfd == L_AT_FDCWD) {
      struct process *grp = process_group(p);
      if (!grp || !grp->cwd[0]) return l_ia32_ret(tf, -ENOENT);
      if (file_stat_path_ex(p, grp->cwd, 1, &ks, &err) != 0)
        return l_ia32_ret(tf, -(err ? err : ENOENT));
    } else {
      if (file_stat_fd(p, dirfd, &ks, &err) != 0)
        return l_ia32_ret(tf, -(err ? err : EBADF));
    }
    return l_ia32_ret(tf, l_ia32_stat_fill(p, tf, &ks, ubuf, is64));
  }
  char abs[VFS_PATH_MAX];
  int follow = !(flags & L_AT_SYMLINK_NOFOLLOW);
  /* l_resolve_at_path_ex takes the user path pointer directly */
  r = l_resolve_at_path_ex(p, dirfd, upath, follow, abs, sizeof abs);
  if (r != 0) return l_ia32_ret(tf, r);
  if (file_stat_path_ex(p, abs, follow, &ks, &err) != 0)
    return l_ia32_ret(tf, -(err ? err : ENOENT));
  return l_ia32_ret(tf, l_ia32_stat_fill(p, tf, &ks, ubuf, is64));
}

static int l_ia32_statfs_fill(struct process *p, struct trap_frame *tf,
                              const struct vfs_statfs *vs, uint64_t ubuf,
                              uint32_t sz, int is64) {
  if (is64) {
    if (sz != sizeof(struct l_ia32_statfs64))
      return l_ia32_ret(tf, -EINVAL);
    struct l_ia32_statfs64 s;
    for (unsigned i = 0; i < sizeof s; i++) ((uint8_t *)&s)[i] = 0;
    s.f_type = (uint32_t)vs->f_type;
    s.f_bsize = (uint32_t)vs->bsize;
    s.f_blocks = vs->blocks;
    s.f_bfree = vs->bfree;
    s.f_bavail = vs->bavail;
    s.f_files = vs->files;
    s.f_ffree = vs->ffree;
    s.f_fsid[0] = (uint32_t)vs->fsid;
    s.f_fsid[1] = (uint32_t)(vs->fsid >> 32);
    s.f_namelen = (uint32_t)vs->namelen;
    s.f_frsize = (uint32_t)vs->bsize;
    s.f_flags = (uint32_t)vs->flags;
    return l_ia32_ret(tf, l_copy_to_user(p, ubuf, &s, sizeof s) == 0 ? 0 : -EFAULT);
  }
  struct l_ia32_statfs s;
  for (unsigned i = 0; i < sizeof s; i++) ((uint8_t *)&s)[i] = 0;
  s.f_type = (uint32_t)vs->f_type;
  s.f_bsize = (uint32_t)vs->bsize;
  s.f_blocks = (uint32_t)vs->blocks;
  s.f_bfree = (uint32_t)vs->bfree;
  s.f_bavail = (uint32_t)vs->bavail;
  s.f_files = (uint32_t)vs->files;
  s.f_ffree = (uint32_t)vs->ffree;
  s.f_fsid[0] = (uint32_t)vs->fsid;
  s.f_fsid[1] = (uint32_t)(vs->fsid >> 32);
  s.f_namelen = (uint32_t)vs->namelen;
  s.f_frsize = (uint32_t)vs->bsize;
  s.f_flags = (uint32_t)vs->flags;
  return l_ia32_ret(tf, l_copy_to_user(p, ubuf, &s, sizeof s) == 0 ? 0 : -EFAULT);
}

static int l_ia32_clock_gettime(struct process *p, struct trap_frame *tf,
                                int is64) {
  extern uint64_t hb_clock_realtime_us(void);
  int clk = (int)(int32_t)l_arg(tf, 0);
  uint64_t utp = l_arg(tf, 1);
  if (!utp) return l_ia32_ret(tf, -EFAULT);
  uint64_t sec = 0, nsec = 0;
  if (clk == 0 || clk == 5) {
    uint64_t us = hb_clock_realtime_us();
    sec = us / 1000000ULL;
    nsec = (us % 1000000ULL) * 1000ULL;
  } else if (clk == 1 || clk == 4 || clk == 6 || clk == 7) {
    uint64_t ns = timer_get_us() * 1000ULL;
    sec = ns / 1000000000ULL;
    nsec = ns % 1000000000ULL;
  } else if (clk == 2 || clk == 3) {
    struct process *t = (clk == 3) ? p : process_group(p);
    uint64_t us = (clk == 3) ? (t ? t->ru_run_us : 0) : (t ? t->ru_grp_us : 0);
    sec = us / 1000000ULL;
    nsec = (us % 1000000ULL) * 1000ULL;
  } else {
    return l_ia32_ret(tf, -EINVAL);
  }
  if (is64) {
    struct l_ia32_timespec64 ts = {(int64_t)sec, (int64_t)nsec};
    return l_ia32_ret(tf, l_copy_to_user(p, utp, &ts, sizeof ts) == 0 ? 0 : -EFAULT);
  }
  struct l_ia32_timespec32 ts = {(int32_t)sec, (int32_t)nsec};
  return l_ia32_ret(tf, l_copy_to_user(p, utp, &ts, sizeof ts) == 0 ? 0 : -EFAULT);
}

static int l_ia32_clock_getres(struct process *p, struct trap_frame *tf,
                               int is64) {
  int clk = (int)(int32_t)l_arg(tf, 0);
  uint64_t utp = l_arg(tf, 1);
  if (clk < 0 || clk > 7) return l_ia32_ret(tf, -EINVAL);
  if (!utp) return l_ia32_ret(tf, 0);
  if (is64) {
    struct l_ia32_timespec64 ts = {0, 1000};
    return l_ia32_ret(tf, l_copy_to_user(p, utp, &ts, sizeof ts) == 0 ? 0 : -EFAULT);
  }
  struct l_ia32_timespec32 ts = {0, 1000};
  return l_ia32_ret(tf, l_copy_to_user(p, utp, &ts, sizeof ts) == 0 ? 0 : -EFAULT);
}

static int l_ia32_read_ts_us(struct process *p, uint64_t utp, int is64,
                             int64_t *us_out) {
  if (!utp) { *us_out = -1; return 0; }
  int64_t sec = 0, nsec = 0;
  if (is64) {
    struct l_ia32_timespec64 ts;
    if (l_copy_from_user(p, &ts, utp, sizeof ts) != 0) return -EFAULT;
    sec = ts.tv_sec;
    nsec = ts.tv_nsec;
  } else {
    struct l_ia32_timespec32 ts;
    if (l_copy_from_user(p, &ts, utp, sizeof ts) != 0) return -EFAULT;
    sec = (int64_t)ts.tv_sec;
    nsec = (int64_t)ts.tv_nsec;
  }
  if (sec < 0 || nsec < 0 || nsec >= 1000000000LL) return -EINVAL;
  if (sec > 86400000LL) sec = 86400000LL;
  *us_out = sec * 1000000LL + (nsec + 999LL) / 1000LL;
  return 0;
}

static int l_ia32_nanosleep(struct process *p, struct trap_frame *tf,
                            int clk, int flags, uint64_t ureq, int is64) {
  extern uint64_t hb_clock_realtime_us(void);
  int64_t us = 0;
  int r = l_ia32_read_ts_us(p, ureq, is64, &us);
  if (r != 0) return l_ia32_ret(tf, r);
  if (!ureq) return l_ia32_ret(tf, -EFAULT);
  if (us > L_US_FOREVER) us = L_US_FOREVER;
  p->ns_rem_uptr = 0; /* 32-bit rem is 8/16B; avoid 64-bit signal writeback */
  if (clk != 0 && clk != 1) return l_ia32_ret(tf, -EINVAL);
  if (flags == 1 /* TIMER_ABSTIME */) {
    uint64_t now = (clk == 0) ? hb_clock_realtime_us() : timer_get_us();
    if ((uint64_t)us <= now) return l_ia32_ret(tf, 0);
    uint64_t left = (uint64_t)us - now;
    if (left > (uint64_t)L_US_FOREVER) left = (uint64_t)L_US_FOREVER;
    l_block_until_us(tf, timer_get_us() + left, (int)(uint32_t)tf->regs[0], 0);
    return 1;
  }
  l_block_until_us(tf, timer_get_us() + (uint64_t)us, (int)(uint32_t)tf->regs[0], 0);
  return 1;
}

static int l_ia32_utimensat(struct process *p, struct trap_frame *tf, int is64) {
  int dirfd = (int)(int32_t)l_arg(tf, 0);
  uint64_t upath = l_arg(tf, 1);
  uint64_t utimes = l_arg(tf, 2);
  int64_t flags = (int64_t)(int32_t)l_arg(tf, 3);
  struct vfs_setattr sa;
  for (unsigned i = 0; i < sizeof sa; i++) ((uint8_t *)&sa)[i] = 0;
  if (!utimes) {
    sa.valid = VFS_SA_ATIME_NOW | VFS_SA_MTIME_NOW;
  } else {
    int64_t sec[2], nsec[2];
    if (is64) {
      struct l_ia32_timespec64 ts[2];
      if (l_copy_from_user(p, ts, utimes, sizeof ts) != 0)
        return l_ia32_ret(tf, -EFAULT);
      sec[0] = ts[0].tv_sec;
      nsec[0] = ts[0].tv_nsec;
      sec[1] = ts[1].tv_sec;
      nsec[1] = ts[1].tv_nsec;
    } else {
      struct l_ia32_timespec32 ts[2];
      if (l_copy_from_user(p, ts, utimes, sizeof ts) != 0)
        return l_ia32_ret(tf, -EFAULT);
      sec[0] = (int64_t)ts[0].tv_sec;
      nsec[0] = (int64_t)ts[0].tv_nsec;
      sec[1] = (int64_t)ts[1].tv_sec;
      nsec[1] = (int64_t)ts[1].tv_nsec;
    }
    if (nsec[0] == L_IA32_UTIME_OMIT && nsec[1] == L_IA32_UTIME_OMIT)
      return l_ia32_ret(tf, 0);
    for (int i = 0; i < 2; i++) {
      uint32_t setb = (i == 0) ? VFS_SA_ATIME : VFS_SA_MTIME;
      uint32_t nowb = (i == 0) ? VFS_SA_ATIME_NOW : VFS_SA_MTIME_NOW;
      if (nsec[i] == L_IA32_UTIME_OMIT) continue;
      if (nsec[i] == L_IA32_UTIME_NOW) {
        sa.valid |= nowb;
        continue;
      }
      if (nsec[i] < 0 || nsec[i] >= 1000000000LL)
        return l_ia32_ret(tf, -EINVAL);
      sa.valid |= setb;
      if (i == 0) {
        sa.atime_sec = sec[0];
        sa.atime_nsec = (uint32_t)nsec[0];
      } else {
        sa.mtime_sec = sec[1];
        sa.mtime_nsec = (uint32_t)nsec[1];
      }
    }
  }
  if (flags & ~(int64_t)(L_AT_SYMLINK_NOFOLLOW | L_AT_EMPTY_PATH))
    return l_ia32_ret(tf, -EINVAL);
  if (!upath) {
    if (dirfd == L_AT_FDCWD) return l_ia32_ret(tf, -EFAULT);
    if (flags) return l_ia32_ret(tf, -EINVAL);
    return l_ia32_ret(tf, file_setattr_fd(p, dirfd, &sa));
  }
  char kp[VFS_PATH_MAX];
  int r = l_copy_cstr(p, kp, upath, sizeof kp);
  if (r != 0) return l_ia32_ret(tf, r);
  if (kp[0] == '\0') {
    if (!(flags & L_AT_EMPTY_PATH)) return l_ia32_ret(tf, -ENOENT);
    return l_ia32_ret(tf, file_setattr_fd(p, dirfd, &sa));
  }
  char abs[VFS_PATH_MAX];
  r = l_resolve_at_path_ex(p, dirfd, upath, !(flags & L_AT_SYMLINK_NOFOLLOW),
                           abs, sizeof abs);
  if (r != 0) return l_ia32_ret(tf, r);
  return l_ia32_ret(tf,
                    vfs_setattr_path(abs, !(flags & L_AT_SYMLINK_NOFOLLOW), &sa));
}

static int l_ia32_readv_writev(struct process *p, struct trap_frame *tf,
                               int is_write) {
  int fd = (int)(int32_t)l_arg(tf, 0);
  uint64_t uiov = l_arg(tf, 1);
  int cnt = (int)(int32_t)l_arg(tf, 2);
  if (cnt < 0 || cnt > 1024) return l_ia32_ret(tf, -EINVAL);
  if (cnt == 0) return l_ia32_ret(tf, 0);
  struct l_ia32_iovec iov[64];
  int take = cnt > 64 ? 64 : cnt;
  if (l_copy_from_user(p, iov, uiov, (uint64_t)take * sizeof iov[0]) != 0)
    return l_ia32_ret(tf, -EFAULT);
  /* Validate all segments first */
  uint64_t total = 0;
  for (int i = 0; i < cnt; i++) {
    struct l_ia32_iovec seg;
    if (i < take) seg = iov[i];
    else if (l_copy_from_user(p, &seg, uiov + (uint64_t)i * sizeof seg, sizeof seg) != 0)
      return l_ia32_ret(tf, -EFAULT);
    if (seg.iov_len > 0x7ffff000u || total + seg.iov_len > 0x7ffff000u)
      return l_ia32_ret(tf, -EINVAL);
    if (seg.iov_len > 0 && !l_user_ok(p, seg.iov_base, seg.iov_len, is_write ? 0 : 1))
      return l_ia32_ret(tf, -EFAULT);
    total += seg.iov_len;
  }
  uint64_t done = 0;
  for (int i = 0; i < cnt; i++) {
    struct l_ia32_iovec seg;
    if (i < take) seg = iov[i];
    else if (l_copy_from_user(p, &seg, uiov + (uint64_t)i * sizeof seg, sizeof seg) != 0)
      return l_ia32_ret(tf, done ? (int64_t)done : -EFAULT);
    if (seg.iov_len == 0) continue;
    int r = is_write
                ? file_write(p, fd, (const void *)(uintptr_t)seg.iov_base,
                             (int)seg.iov_len, tf)
                : file_read_user(p, fd, (uint64_t)seg.iov_base,
                                 (int64_t)seg.iov_len, tf);
    if (r == -2) {
      if (done > 0) return l_ia32_ret(tf, (int64_t)done);
      return l_ia32_park(p, tf);
    }
    if (r < 0) {
      if (done > 0) return l_ia32_ret(tf, (int64_t)done);
      int err = (r == -1) ? (is_write ? file_fail_errno(p, fd) : EBADF) : -r;
      return l_ia32_ret(tf, -(int64_t)err);
    }
    done += (uint64_t)r;
    if ((uint32_t)r < seg.iov_len) break;
  }
  return l_ia32_ret(tf, (int64_t)done);
}

static int l_ia32_select_pselect(struct process *p, struct trap_frame *tf,
                                 int is_pselect, int is64) {
  int64_t nfds = (int64_t)(int32_t)l_arg(tf, 0);
  uint64_t urd = l_arg(tf, 1), uwr = l_arg(tf, 2), uex = l_arg(tf, 3);
  uint64_t utmo = l_arg(tf, 4);
  if (nfds < 0) return l_ia32_ret(tf, -EINVAL);
  if (nfds > MAX_OPEN_FDS) nfds = MAX_OPEN_FDS;
  int64_t us = -1;
  if (utmo) {
    if (is_pselect) {
      int r = l_ia32_read_ts_us(p, utmo, is64, &us);
      if (r != 0) return l_ia32_ret(tf, r);
    } else {
      struct l_ia32_timeval32 tv;
      if (l_copy_from_user(p, &tv, utmo, sizeof tv) != 0)
        return l_ia32_ret(tf, -EFAULT);
      if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000)
        return l_ia32_ret(tf, -EINVAL);
      int64_t s = tv.tv_sec > 86400000 ? 86400000 : tv.tv_sec;
      us = s * 1000000LL + tv.tv_usec;
    }
  }
  int nw32 = (int)((nfds + 31) / 32);
  uint32_t rd[(MAX_OPEN_FDS + 31) / 32];
  uint32_t wr[(MAX_OPEN_FDS + 31) / 32];
  uint32_t ex[(MAX_OPEN_FDS + 31) / 32];
  uint64_t bytes = (uint64_t)nw32 * 4u;
  uint32_t *prd = 0, *pwr = 0, *pex = 0;
  if (urd && nw32) {
    if (l_copy_from_user(p, rd, urd, bytes) != 0) return l_ia32_ret(tf, -EFAULT);
    prd = rd;
  }
  if (uwr && nw32) {
    if (l_copy_from_user(p, wr, uwr, bytes) != 0) return l_ia32_ret(tf, -EFAULT);
    pwr = wr;
  }
  if (uex && nw32) {
    if (l_copy_from_user(p, ex, uex, bytes) != 0) return l_ia32_ret(tf, -EFAULT);
    pex = ex;
  }
  if (nw32 && (nfds & 31)) {
    uint32_t m = (1u << (nfds & 31)) - 1u;
    if (prd) rd[nw32 - 1] &= m;
    if (pwr) wr[nw32 - 1] &= m;
    if (pex) ex[nw32 - 1] &= m;
  }
  int r = file_select_words_us(p, (int)nfds, prd, pwr, pex, nw32, us);
  if (r == -2) return l_ia32_park(p, tf);
  if (r >= 0) {
    if (prd && l_copy_to_user(p, urd, prd, bytes) != 0) return l_ia32_ret(tf, -EFAULT);
    if (pwr && l_copy_to_user(p, uwr, pwr, bytes) != 0) return l_ia32_ret(tf, -EFAULT);
    if (pex && l_copy_to_user(p, uex, pex, bytes) != 0) return l_ia32_ret(tf, -EFAULT);
  }
  return l_ia32_ret(tf, r);
}

static int l_ia32_sendmsg_recvmsg(struct process *p, struct trap_frame *tf,
                                  int fd, uint64_t umsg, int flags, int is_recv) {
  struct l_ia32_msghdr mh;
  if (!umsg || l_copy_from_user(p, &mh, umsg, sizeof mh) != 0)
    return l_ia32_ret(tf, -EFAULT);
  if (mh.msg_iovlen > 64) return l_ia32_ret(tf, -EINVAL);
  struct l_ia32_iovec iov[64];
  if (mh.msg_iovlen > 0 &&
      l_copy_from_user(p, iov, mh.msg_iov, (uint64_t)mh.msg_iovlen * sizeof iov[0]) != 0)
    return l_ia32_ret(tf, -EFAULT);

  /* AF_UNIX sockets need real SCM_RIGHTS/SCM_CREDENTIALS handling in the
   * i386 cmsg layout (PulseAudio memfd passing); route these through the
   * 32-bit bridge in fs.c instead of the byte-stream fallback below. */
  extern int file_is_unix_socket(struct process *p, int fd);
  extern int file_sendmsg32_unix(struct process *p, int fd, const struct k_iovec *iov,
                                 int iovlen, const uint8_t *ctrl, uint32_t ctrllen,
                                 int flags);
  extern int file_recvmsg32_unix(struct process *p, int fd, const struct k_iovec *iov,
                                 int iovlen, uint8_t *out_ctrl, uint32_t *out_ctrllen,
                                 uint32_t ctrl_cap, int32_t *out_flags, int flags);
  if (file_is_unix_socket(p, fd)) {
    if (mh.msg_iovlen > K_IPC_MAX_IOV) return l_ia32_ret(tf, -EINVAL);
    struct k_iovec kiov[K_IPC_MAX_IOV];
    for (uint32_t i = 0; i < mh.msg_iovlen; i++) {
      kiov[i].base = (uint64_t)iov[i].iov_base;
      kiov[i].len = (uint64_t)iov[i].iov_len;
    }
    if (!is_recv) {
      uint8_t ctrl[K_IPC_CTRL_MAX];
      uint32_t clen = mh.msg_controllen;
      if (clen > 0) {
        if (clen > K_IPC_CTRL_MAX || !mh.msg_control) return l_ia32_ret(tf, -EINVAL);
        if (l_copy_from_user(p, ctrl, mh.msg_control, clen) != 0)
          return l_ia32_ret(tf, -EFAULT);
      }
      int r = file_sendmsg32_unix(p, fd, kiov, (int)mh.msg_iovlen, clen ? ctrl : 0,
                                  clen, flags);
      if (r == -2) return l_ia32_park(p, tf);
      return l_ia32_ret(tf, r);
    }
    uint8_t ctrl[K_IPC_CTRL_MAX];
    uint32_t ctrl_cap = mh.msg_controllen;
    if (ctrl_cap > K_IPC_CTRL_MAX) ctrl_cap = K_IPC_CTRL_MAX;
    uint32_t olen = 0;
    int32_t mflags = 0;
    int r = file_recvmsg32_unix(p, fd, kiov, (int)mh.msg_iovlen, ctrl, &olen,
                                ctrl_cap, &mflags, flags);
    if (r == -2) return l_ia32_park(p, tf);
    if (r >= 0) {
      if (olen > 0 && mh.msg_control) {
        if (l_copy_to_user(p, mh.msg_control, ctrl, olen) != 0)
          return l_ia32_ret(tf, -EFAULT);
      }
      uint32_t cl = olen;
      (void)l_copy_to_user(p, umsg + 20, &cl, 4);
      (void)l_copy_to_user(p, umsg + 24, &mflags, 4);
    }
    return l_ia32_ret(tf, r);
  }

  extern int linux_netlink_is(struct process *p, int fd);
  extern int linux_netlink_send(struct process *p, int fd, const uint8_t *req, int len);
  extern int linux_netlink_name(struct process *p, int fd, int peer, uint8_t *out12);
  if (linux_netlink_is(p, fd)) {
    if (!is_recv) {
      uint8_t nreq[4096];
      int n = 0;
      for (uint32_t i = 0; i < mh.msg_iovlen; i++) {
        uint32_t take = iov[i].iov_len;
        if (take > sizeof nreq - (uint32_t)n) take = (uint32_t)(sizeof nreq - (uint32_t)n);
        if (take && l_copy_from_user(p, nreq + n, iov[i].iov_base, take) != 0)
          return l_ia32_ret(tf, -EFAULT);
        n += (int)take;
      }
      return l_ia32_ret(tf, linux_netlink_send(p, fd, nreq, n));
    }
    if (mh.msg_iovlen == 0) return l_ia32_ret(tf, 0);
    int r = file_read_user(p, fd, (uint64_t)iov[0].iov_base, (int64_t)iov[0].iov_len, tf);
    if (r == -2) return l_ia32_park(p, tf);
    if (r >= 0 && mh.msg_name) {
      uint8_t sa[12];
      linux_netlink_name(p, fd, 0, sa);
      int32_t cp = mh.msg_namelen < 12 ? mh.msg_namelen : 12;
      if (cp > 0) (void)l_copy_to_user(p, mh.msg_name, sa, (uint64_t)cp);
      uint32_t full = 12;
      (void)l_copy_to_user(p, umsg + 4, &full, 4);
    }
    return l_ia32_ret(tf, r);
  }

  /* IPv4/IPv6 or connected Unix stream/dgram payload over iovec32 */
  if (!is_recv) {
    uint64_t done = 0;
    for (uint32_t i = 0; i < mh.msg_iovlen; i++) {
      if (iov[i].iov_len == 0) continue;
      if (!l_user_ok(p, iov[i].iov_base, iov[i].iov_len, 0))
        return l_ia32_ret(tf, -EFAULT);
      int r = file_write(p, fd, (const void *)(uintptr_t)iov[i].iov_base,
                         (int)iov[i].iov_len, tf);
      if (r == -2) {
        if (done) return l_ia32_ret(tf, (int64_t)done);
        return l_ia32_park(p, tf);
      }
      if (r < 0) return l_ia32_ret(tf, done ? (int64_t)done : r);
      done += (uint64_t)r;
      if ((uint32_t)r < iov[i].iov_len) break;
    }
    return l_ia32_ret(tf, (int64_t)done);
  }
  uint64_t done = 0;
  for (uint32_t i = 0; i < mh.msg_iovlen; i++) {
    if (iov[i].iov_len == 0) continue;
    int r = file_read_user(p, fd, (uint64_t)iov[i].iov_base, (int64_t)iov[i].iov_len, tf);
    if (r == -2) {
      if (done) return l_ia32_ret(tf, (int64_t)done);
      return l_ia32_park(p, tf);
    }
    if (r < 0) return l_ia32_ret(tf, done ? (int64_t)done : r);
    done += (uint64_t)r;
    if ((uint32_t)r < iov[i].iov_len) break;
  }
  (void)flags;
  uint32_t zero = 0;
  (void)l_copy_to_user(p, umsg + 20, &zero, 4); /* msg_controllen = 0 */
  (void)l_copy_to_user(p, umsg + 24, &zero, 4); /* msg_flags = 0 */
  return l_ia32_ret(tf, (int64_t)done);
}

static int l_ia32_socketcall(struct process *p, struct trap_frame *tf) {
  int call = (int)(int32_t)l_arg(tf, 0);
  uint64_t uargs = l_arg(tf, 1);
  static const uint8_t nargs[21] = {
    0, 3, 3, 3, 2, 3, 3, 3, 4, 4, 4, 6, 6, 2, 5, 5, 3, 3, 4, 5, 4
  };
  if (call < 1 || call > 20) return l_ia32_ret(tf, -EINVAL);
  uint32_t a[6] = {0, 0, 0, 0, 0, 0};
  if (l_copy_from_user(p, a, uargs, (uint64_t)nargs[call] * 4u) != 0)
    return l_ia32_ret(tf, -EFAULT);

  switch (call) {
  case L_IA32_SC_SOCKET:
    return l_ia32_fwd64_args(p, tf, L_SYS_socket, a[0], a[1], a[2], 0, 0, 0);
  case L_IA32_SC_BIND:
    return l_ia32_fwd64_args(p, tf, L_SYS_bind, a[0], a[1], a[2], 0, 0, 0);
  case L_IA32_SC_LISTEN:
    return l_ia32_fwd64_args(p, tf, L_SYS_listen, a[0], a[1], 0, 0, 0, 0);
  case L_IA32_SC_GETSOCKNAME:
    return l_ia32_fwd64_args(p, tf, L_SYS_getsockname, a[0], a[1], a[2], 0, 0, 0);
  case L_IA32_SC_GETPEERNAME:
    return l_ia32_fwd64_args(p, tf, L_SYS_getpeername, a[0], a[1], a[2], 0, 0, 0);
  case L_IA32_SC_SOCKETPAIR:
    return l_ia32_fwd64_args(p, tf, L_SYS_socketpair, a[0], a[1], a[2], a[3], 0, 0);
  case L_IA32_SC_SHUTDOWN:
    return l_ia32_fwd64_args(p, tf, L_SYS_shutdown, a[0], a[1], 0, 0, 0, 0);
  case L_IA32_SC_SETSOCKOPT:
    return l_ia32_fwd64_args(p, tf, L_SYS_setsockopt, a[0], a[1], a[2], a[3], a[4], 0);
  case L_IA32_SC_GETSOCKOPT:
    return l_ia32_fwd64_args(p, tf, L_SYS_getsockopt, a[0], a[1], a[2], a[3], a[4], 0);
  case L_IA32_SC_SENDTO:
    return l_ia32_fwd64_args(p, tf, L_SYS_sendto, a[0], a[1], a[2], a[3], a[4], a[5]);
  case L_IA32_SC_SEND:
    return l_ia32_fwd64_args(p, tf, L_SYS_sendto, a[0], a[1], a[2], a[3], 0, 0);
  case L_IA32_SC_SENDMSG:
    return l_ia32_sendmsg_recvmsg(p, tf, (int)a[0], a[1], (int)a[2], 0);
  case L_IA32_SC_RECVMSG:
    return l_ia32_sendmsg_recvmsg(p, tf, (int)a[0], a[1], (int)a[2], 1);
  case L_IA32_SC_RECV:
  case L_IA32_SC_RECVFROM:
  case L_IA32_SC_CONNECT:
  case L_IA32_SC_ACCEPT:
  case L_IA32_SC_ACCEPT4: {
    uint64_t nr64 = L_SYS_recvfrom;
    uint64_t b0 = a[0], b1 = a[1], b2 = a[2], b3 = a[3], b4 = a[4], b5 = a[5];
    if (call == L_IA32_SC_RECV) { b4 = 0; b5 = 0; }
    else if (call == L_IA32_SC_CONNECT) { nr64 = L_SYS_connect; }
    else if (call == L_IA32_SC_ACCEPT) { nr64 = L_SYS_accept4; b3 = 0; }
    else if (call == L_IA32_SC_ACCEPT4) { nr64 = L_SYS_accept4; }
    uint64_t saved_r[6];
    for (int i = 0; i < 6; i++) saved_r[i] = tf->regs[1 + i];
    uint64_t orig_elr = tf->elr;
    tf->vector = 0x80u;
    tf->regs[5] = b0; tf->regs[4] = b1; tf->regs[3] = b2;
    tf->regs[9] = b3; tf->regs[7] = b4; tf->regs[8] = b5;
    int hit = linux_compat_dispatch(p, tf, nr64);
    tf->vector = 0x85u;
    if (tf->elr == orig_elr) {
      for (int i = 0; i < 6; i++) tf->regs[1 + i] = saved_r[i];
    } else {
      /* Parked/rewound: keep ebx=saved_r[0], ecx=saved_r[1] intact for restart */
      tf->regs[1] = saved_r[0];
      tf->regs[2] = saved_r[1];
    }
    return hit ? 1 : l_ia32_ret(tf, -ENOSYS);
  }
  default:
    return l_ia32_ret(tf, -ENOSYS);
  }
}

#ifndef L_SYS_getpgrp
#define L_SYS_getpgrp 111
#endif
#ifndef L_SYS_mlock
#define L_SYS_mlock 149
#define L_SYS_munlock 150
#endif
#ifndef L_SYS_signalfd4
#define L_SYS_signalfd4 289
#endif
#ifndef L_SYS_HOS_VFORK_WAIT
#define L_SYS_HOS_VFORK_WAIT 0x7F00
#endif
#ifndef L_SYS_shmget
#define L_SYS_shmget 29
#define L_SYS_shmat  30
#define L_SYS_shmctl 31
#define L_SYS_shmdt  67
#define L_SYS_semget 64
#define L_SYS_semop  65
#define L_SYS_semctl 66
#define L_SYS_semtimedop 220
#endif
#ifndef L_SYS_msgget
#define L_SYS_msgget 68
#define L_SYS_msgsnd 69
#define L_SYS_msgrcv 70
#define L_SYS_msgctl 71
#endif
#ifndef L_SYS_fdatasync
#define L_SYS_fdatasync 75
#endif
#ifndef L_SYS_symlink
#define L_SYS_symlink 88
#define L_SYS_chown   92
#define L_SYS_lchown  94
#define L_SYS_mknod   133
#define L_SYS_mlockall   151
#define L_SYS_munlockall 152
#define L_SYS_sync    162
#define L_SYS_mount   165
#define L_SYS_umount2 166
#define L_SYS_sethostname 170
#define L_SYS_inotify_init 253
#define L_SYS_inotify_add_watch 254
#define L_SYS_inotify_rm_watch 255
#define L_SYS_mknodat 259
#define L_SYS_fchownat 260
#define L_SYS_linkat  265
#define L_SYS_symlinkat 266
#define L_SYS_flock   73
#define L_SYS_syncfs  306
#define L_SYS_setns   308
#define L_SYS_renameat2 316
#define L_SYS_fchmodat2 452
#define L_SYS_pidfd_send_signal 424
#define L_SYS_pidfd_open 434
#define L_SYS_openat2 437
#define L_SYS_pidfd_getfd 438
#define L_SYS_setxattr 188
#define L_SYS_lsetxattr 189
#define L_SYS_fsetxattr 190
#define L_SYS_getxattr 191
#define L_SYS_lgetxattr 192
#define L_SYS_fgetxattr 193
#define L_SYS_listxattr 194
#define L_SYS_llistxattr 195
#define L_SYS_flistxattr 196
#define L_SYS_removexattr 197
#define L_SYS_lremovexattr 198
#define L_SYS_fremovexattr 199
#endif

static int l_ia32_ipc(struct process *p, struct trap_frame *tf) {
  int call = (int)(uint32_t)l_arg(tf, 0) & 0xFFFF;
  uint64_t a1 = l_arg(tf, 1), a2 = l_arg(tf, 2), a3 = l_arg(tf, 3);
  uint64_t ptr = l_arg(tf, 4), a5 = l_arg(tf, 5);
  switch (call) {
  case L_IA32_IPC_SEMGET:
    return l_ia32_fwd64_args(p, tf, L_SYS_semget, a1, a2, a3, 0, 0, 0);
  case L_IA32_IPC_SEMOP:
    return l_ia32_fwd64_args(p, tf, L_SYS_semop, a1, ptr, a2, 0, 0, 0);
  case L_IA32_IPC_SEMCTL: {
    uint32_t arg4 = 0;
    if (ptr && l_copy_from_user(p, &arg4, ptr, 4) != 0)
      return l_ia32_ret(tf, -EFAULT);
    return l_ia32_fwd64_args(p, tf, L_SYS_semctl, a1, a2, a3, arg4, 0, 0);
  }
  case L_IA32_IPC_SHMGET:
    return l_ia32_fwd64_args(p, tf, L_SYS_shmget, a1, a2, a3, 0, 0, 0);
  case L_IA32_IPC_SHMAT: {
    if (!a3) return l_ia32_ret(tf, -EINVAL);
    struct trap_frame tf64 = *tf;
    tf64.vector = 0x80u;
    tf64.regs[5] = a1; tf64.regs[4] = ptr; tf64.regs[3] = a2;
    int hit = linux_compat_dispatch(p, &tf64, L_SYS_shmat);
    if (!hit) return l_ia32_ret(tf, -ENOSYS);
    int64_t rv = (int64_t)tf64.regs[0];
    if (rv < 0) return l_ia32_ret(tf, rv);
    uint32_t addr32 = (uint32_t)(uint64_t)rv;
    if (l_copy_to_user(p, a3, &addr32, 4) != 0) return l_ia32_ret(tf, -EFAULT);
    return l_ia32_ret(tf, 0);
  }
  case L_IA32_IPC_SHMDT:
    return l_ia32_fwd64_args(p, tf, L_SYS_shmdt, ptr, 0, 0, 0, 0, 0);
  case L_IA32_IPC_SHMCTL:
    return l_ia32_fwd64_args(p, tf, L_SYS_shmctl, a1, a2, ptr, 0, 0, 0);
  case L_IA32_IPC_MSGGET:
    return l_ia32_fwd64_args(p, tf, L_SYS_msgget, a1, a2, 0, 0, 0, 0);
  case L_IA32_IPC_MSGSND:
    return l_ia32_fwd64_args(p, tf, L_SYS_msgsnd, a1, ptr, a2, a3, 0, 0);
  case L_IA32_IPC_MSGRCV: {
    struct l_ia32_ipc_kludge kl;
    if (!ptr || l_copy_from_user(p, &kl, ptr, sizeof kl) != 0)
      return l_ia32_ret(tf, -EFAULT);
    (void)a5;
    return l_ia32_fwd64_args(p, tf, L_SYS_msgrcv, a1, kl.msgp, a2,
                             (uint64_t)(int64_t)kl.msgtyp, a3, 0);
  }
  case L_IA32_IPC_MSGCTL:
    return l_ia32_fwd64_args(p, tf, L_SYS_msgctl, a1, a2, ptr, 0, 0, 0);
  default:
    return l_ia32_ret(tf, -ENOSYS);
  }
}

/* Main IA-32 (int $0x80 / vector 0x85) compat dispatcher. */
void linux_compat_ia32_dispatch(struct process *cur, struct trap_frame *tf) {
  if (!cur || !tf) return;
  uint32_t nr = (uint32_t)tf->regs[0];

  /* Synthetic kernel vfork park/wait restart sentinel */
  if (nr == L_SYS_HOS_VFORK_WAIT) {
    (void)linux_compat_dispatch(cur, tf, L_SYS_HOS_VFORK_WAIT);
    return;
  }

  extern int linux_compat_ia32_set_thread_area(struct process *p, struct trap_frame *tf);
  extern int linux_compat_ia32_get_thread_area(struct process *p, struct trap_frame *tf);
  extern int linux_compat_ia32_clone(struct process *p, struct trap_frame *tf);
  extern int linux_compat_ia32_clone3(struct process *p, struct trap_frame *tf);
  extern int linux_compat_ia32_set_tid_address(struct process *p, struct trap_frame *tf);
  extern int linux_compat_ia32_set_robust_list(struct process *p, struct trap_frame *tf);
  extern int linux_compat_ia32_get_robust_list(struct process *p, struct trap_frame *tf);
  extern int linux_compat_ia32_futex(struct process *p, struct trap_frame *tf);
  extern int linux_compat_ia32_sigaction(struct process *p, struct trap_frame *tf, int is_rt);
  extern int linux_compat_ia32_sigreturn(struct process *p, struct trap_frame *tf, int is_rt);

  /* Fast-map scalar/path syscalls handled by l_tab_* with identical 32/64 args */
  uint64_t direct_nr64 = (uint64_t)-1;
  switch (nr) {
  case L_IA32_SYS_exit: direct_nr64 = L_SYS_exit; break;
  case L_IA32_SYS_open: direct_nr64 = L_SYS_open; break;
  case L_IA32_SYS_creat: direct_nr64 = L_SYS_creat; break;
  case L_IA32_SYS_link: direct_nr64 = L_SYS_link; break;
  case L_IA32_SYS_mknod: direct_nr64 = L_SYS_mknod; break;
  case L_IA32_SYS_chmod: direct_nr64 = L_SYS_chmod; break;
  case L_IA32_SYS_lchown:
  case L_IA32_SYS_lchown32: direct_nr64 = L_SYS_lchown; break;
  case L_IA32_SYS_mount: direct_nr64 = L_SYS_mount; break;
  case L_IA32_SYS_umount2: direct_nr64 = L_SYS_umount2; break;
  case L_IA32_SYS_setuid:
  case L_IA32_SYS_setuid32: direct_nr64 = L_SYS_setuid; break;
  case L_IA32_SYS_getuid:
  case L_IA32_SYS_getuid32: direct_nr64 = L_SYS_getuid; break;
  case L_IA32_SYS_pause: direct_nr64 = L_SYS_pause; break;
  case L_IA32_SYS_access: direct_nr64 = L_SYS_access; break;
  case L_IA32_SYS_sync: direct_nr64 = L_SYS_sync; break;
  case L_IA32_SYS_rename: direct_nr64 = L_SYS_rename; break;
  case L_IA32_SYS_rmdir: direct_nr64 = L_SYS_rmdir; break;
  case L_IA32_SYS_brk: direct_nr64 = L_SYS_brk; break;
  case L_IA32_SYS_setgid:
  case L_IA32_SYS_setgid32: direct_nr64 = L_SYS_setgid; break;
  case L_IA32_SYS_getgid:
  case L_IA32_SYS_getgid32: direct_nr64 = L_SYS_getgid; break;
  case L_IA32_SYS_geteuid:
  case L_IA32_SYS_geteuid32: direct_nr64 = L_SYS_geteuid; break;
  case L_IA32_SYS_getegid:
  case L_IA32_SYS_getegid32: direct_nr64 = L_SYS_getegid; break;
  case L_IA32_SYS_ioctl: direct_nr64 = L_SYS_ioctl; break;
  case L_IA32_SYS_setpgid: direct_nr64 = L_SYS_setpgid; break;
  case L_IA32_SYS_umask: direct_nr64 = L_SYS_umask; break;
  case L_IA32_SYS_chroot: direct_nr64 = L_SYS_chroot; break;
  case L_IA32_SYS_getppid: direct_nr64 = L_SYS_getppid; break;
  case L_IA32_SYS_getpgrp: direct_nr64 = L_SYS_getpgrp; break;
  case L_IA32_SYS_setsid: direct_nr64 = L_SYS_setsid; break;
  case L_IA32_SYS_setreuid:
  case L_IA32_SYS_setreuid32: direct_nr64 = L_SYS_setreuid; break;
  case L_IA32_SYS_setregid:
  case L_IA32_SYS_setregid32: direct_nr64 = L_SYS_setregid; break;
  case L_IA32_SYS_sethostname: direct_nr64 = L_SYS_sethostname; break;
  case L_IA32_SYS_getgroups:
  case L_IA32_SYS_getgroups32: direct_nr64 = L_SYS_getgroups; break;
  case L_IA32_SYS_setgroups:
  case L_IA32_SYS_setgroups32: direct_nr64 = L_SYS_setgroups; break;
  case L_IA32_SYS_symlink: direct_nr64 = L_SYS_symlink; break;
  case L_IA32_SYS_readlink: direct_nr64 = L_SYS_readlink; break;
  case L_IA32_SYS_munmap: direct_nr64 = L_SYS_munmap; break;
  case L_IA32_SYS_fchmod: direct_nr64 = L_SYS_fchmod; break;
  case L_IA32_SYS_fchown:
  case L_IA32_SYS_fchown32: direct_nr64 = L_SYS_fchown; break;
  case L_IA32_SYS_getpriority: direct_nr64 = L_SYS_getpriority; break;
  case L_IA32_SYS_setpriority: direct_nr64 = L_SYS_setpriority; break;
  case L_IA32_SYS_fsync: direct_nr64 = L_SYS_fsync; break;
  case L_IA32_SYS_mprotect: direct_nr64 = L_SYS_mprotect; break;
  case L_IA32_SYS_getpgid: direct_nr64 = L_SYS_getpgid; break;
  case L_IA32_SYS_setfsuid:
  case L_IA32_SYS_setfsuid32: direct_nr64 = L_SYS_setfsuid; break;
  case L_IA32_SYS_setfsgid:
  case L_IA32_SYS_setfsgid32: direct_nr64 = L_SYS_setfsgid; break;
  case L_IA32_SYS_flock: direct_nr64 = L_SYS_flock; break;
  case L_IA32_SYS_msync: direct_nr64 = L_SYS_msync; break;
  case L_IA32_SYS_getsid: direct_nr64 = L_SYS_getsid; break;
  case L_IA32_SYS_fdatasync: direct_nr64 = L_SYS_fdatasync; break;
  case L_IA32_SYS_mlock: direct_nr64 = L_SYS_mlock; break;
  case L_IA32_SYS_munlock: direct_nr64 = L_SYS_munlock; break;
  case L_IA32_SYS_mlockall: direct_nr64 = L_SYS_mlockall; break;
  case L_IA32_SYS_munlockall: direct_nr64 = L_SYS_munlockall; break;
  case L_IA32_SYS_sched_getparam: direct_nr64 = L_SYS_sched_getparam; break;
  case L_IA32_SYS_sched_setscheduler: direct_nr64 = L_SYS_sched_setscheduler; break;
  case L_IA32_SYS_sched_getscheduler: direct_nr64 = L_SYS_sched_getscheduler; break;
  case L_IA32_SYS_sched_yield: direct_nr64 = L_SYS_sched_yield; break;
  case L_IA32_SYS_sched_get_priority_max: direct_nr64 = L_SYS_sched_get_priority_max; break;
  case L_IA32_SYS_sched_get_priority_min: direct_nr64 = L_SYS_sched_get_priority_min; break;
  case L_IA32_SYS_mremap: direct_nr64 = L_SYS_mremap; break;
  case L_IA32_SYS_setresuid:
  case L_IA32_SYS_setresuid32: direct_nr64 = L_SYS_setresuid; break;
  case L_IA32_SYS_getresuid:
  case L_IA32_SYS_getresuid32: direct_nr64 = L_SYS_getresuid; break;
  case L_IA32_SYS_setresgid:
  case L_IA32_SYS_setresgid32: direct_nr64 = L_SYS_setresgid; break;
  case L_IA32_SYS_getresgid:
  case L_IA32_SYS_getresgid32: direct_nr64 = L_SYS_getresgid; break;
  case L_IA32_SYS_prctl: direct_nr64 = L_SYS_prctl; break;
  case L_IA32_SYS_rt_sigprocmask: direct_nr64 = L_SYS_rt_sigprocmask; break;
  case L_IA32_SYS_rt_sigpending: direct_nr64 = L_SYS_rt_sigpending; break;
  case L_IA32_SYS_rt_sigsuspend: direct_nr64 = L_SYS_rt_sigsuspend; break;
  case L_IA32_SYS_chown:
  case L_IA32_SYS_chown32: direct_nr64 = L_SYS_chown; break;
  case L_IA32_SYS_vfork: direct_nr64 = L_SYS_vfork; break;
  case L_IA32_SYS_mincore: direct_nr64 = L_SYS_mincore; break;
  case L_IA32_SYS_madvise: direct_nr64 = L_SYS_madvise; break;
  case L_IA32_SYS_gettid: direct_nr64 = L_SYS_gettid; break;
  case L_IA32_SYS_tkill: direct_nr64 = L_SYS_tkill; break;
  case L_IA32_SYS_epoll_create: direct_nr64 = L_SYS_epoll_create; break;
  case L_IA32_SYS_epoll_ctl: direct_nr64 = L_SYS_epoll_ctl; break;
  case L_IA32_SYS_epoll_wait: direct_nr64 = L_SYS_epoll_wait; break;
  case L_IA32_SYS_epoll_pwait: direct_nr64 = L_SYS_epoll_pwait; break;
  case L_IA32_SYS_epoll_create1: direct_nr64 = L_SYS_epoll_create1; break;
  case L_IA32_SYS_tgkill: direct_nr64 = L_SYS_tgkill; break;
  case L_IA32_SYS_inotify_init: direct_nr64 = L_SYS_inotify_init; break;
  case L_IA32_SYS_inotify_init1: direct_nr64 = L_SYS_inotify_init1; break;
  case L_IA32_SYS_inotify_add_watch: direct_nr64 = L_SYS_inotify_add_watch; break;
  case L_IA32_SYS_inotify_rm_watch: direct_nr64 = L_SYS_inotify_rm_watch; break;
  case L_IA32_SYS_openat: direct_nr64 = L_SYS_openat; break;
  case L_IA32_SYS_mkdirat: direct_nr64 = L_SYS_mkdirat; break;
  case L_IA32_SYS_mknodat: direct_nr64 = L_SYS_mknodat; break;
  case L_IA32_SYS_fchownat: direct_nr64 = L_SYS_fchownat; break;
  case L_IA32_SYS_unlinkat: direct_nr64 = L_SYS_unlinkat; break;
  case L_IA32_SYS_renameat: direct_nr64 = L_SYS_renameat; break;
  case L_IA32_SYS_linkat: direct_nr64 = L_SYS_linkat; break;
  case L_IA32_SYS_symlinkat: direct_nr64 = L_SYS_symlinkat; break;
  case L_IA32_SYS_readlinkat: direct_nr64 = L_SYS_readlinkat; break;
  case L_IA32_SYS_fchmodat: direct_nr64 = L_SYS_fchmodat; break;
  case L_IA32_SYS_faccessat: direct_nr64 = L_SYS_faccessat; break;
  case L_IA32_SYS_unshare: direct_nr64 = L_SYS_unshare; break;
  case L_IA32_SYS_eventfd: direct_nr64 = L_SYS_eventfd; break;
  case L_IA32_SYS_eventfd2: direct_nr64 = L_SYS_eventfd2; break;
  case L_IA32_SYS_dup3: direct_nr64 = L_SYS_dup3; break;
  case L_IA32_SYS_pipe2: direct_nr64 = L_SYS_pipe2; break;
  case L_IA32_SYS_prlimit64: direct_nr64 = L_SYS_prlimit64; break;
  case L_IA32_SYS_syncfs: direct_nr64 = L_SYS_syncfs; break;
  case L_IA32_SYS_setns: direct_nr64 = L_SYS_setns; break;
  case L_IA32_SYS_renameat2: direct_nr64 = L_SYS_renameat2; break;
  case L_IA32_SYS_seccomp: direct_nr64 = L_SYS_seccomp; break;
  case L_IA32_SYS_getrandom: direct_nr64 = L_SYS_getrandom; break;
  case L_IA32_SYS_memfd_create: direct_nr64 = L_SYS_memfd_create; break;
  case L_IA32_SYS_socket: direct_nr64 = L_SYS_socket; break;
  case L_IA32_SYS_socketpair: direct_nr64 = L_SYS_socketpair; break;
  case L_IA32_SYS_bind: direct_nr64 = L_SYS_bind; break;
  case L_IA32_SYS_connect: direct_nr64 = L_SYS_connect; break;
  case L_IA32_SYS_listen: direct_nr64 = L_SYS_listen; break;
  case L_IA32_SYS_accept4: direct_nr64 = L_SYS_accept4; break;
  case L_IA32_SYS_getsockopt: direct_nr64 = L_SYS_getsockopt; break;
  case L_IA32_SYS_setsockopt: direct_nr64 = L_SYS_setsockopt; break;
  case L_IA32_SYS_getsockname: direct_nr64 = L_SYS_getsockname; break;
  case L_IA32_SYS_getpeername: direct_nr64 = L_SYS_getpeername; break;
  case L_IA32_SYS_sendto: direct_nr64 = L_SYS_sendto; break;
  case L_IA32_SYS_recvfrom: direct_nr64 = L_SYS_recvfrom; break;
  case L_IA32_SYS_shutdown: direct_nr64 = L_SYS_shutdown; break;
  case L_IA32_SYS_statx: direct_nr64 = L_SYS_statx; break;
  case L_IA32_SYS_membarrier: direct_nr64 = L_SYS_membarrier; break;
  case L_IA32_SYS_close_range: direct_nr64 = L_SYS_close_range; break;
  case L_IA32_SYS_openat2: direct_nr64 = L_SYS_openat2; break;
  case L_IA32_SYS_faccessat2: direct_nr64 = L_SYS_faccessat2; break;
  case L_IA32_SYS_fchmodat2: direct_nr64 = L_SYS_fchmodat2; break;
  case L_IA32_SYS_getpid: direct_nr64 = L_SYS_getpid; break;
  case L_IA32_SYS_getcpu: direct_nr64 = L_SYS_getcpu; break;
  case L_IA32_SYS_sched_setaffinity: direct_nr64 = L_SYS_sched_setaffinity; break;
  case L_IA32_SYS_sched_getaffinity: direct_nr64 = L_SYS_sched_getaffinity; break;
  case L_IA32_SYS_timerfd_create: direct_nr64 = L_SYS_timerfd_create; break;
  case L_IA32_SYS_signalfd: direct_nr64 = L_SYS_signalfd; break;
  case L_IA32_SYS_signalfd4: direct_nr64 = L_SYS_signalfd4; break;
  case L_IA32_SYS_pidfd_send_signal: direct_nr64 = L_SYS_pidfd_send_signal; break;
  case L_IA32_SYS_pidfd_open: direct_nr64 = L_SYS_pidfd_open; break;
  case L_IA32_SYS_pidfd_getfd: direct_nr64 = L_SYS_pidfd_getfd; break;
  case L_IA32_SYS_time: direct_nr64 = L_SYS_time; break;
  case L_IA32_SYS_setxattr: direct_nr64 = L_SYS_setxattr; break;
  case L_IA32_SYS_lsetxattr: direct_nr64 = L_SYS_lsetxattr; break;
  case L_IA32_SYS_fsetxattr: direct_nr64 = L_SYS_fsetxattr; break;
  case L_IA32_SYS_getxattr: direct_nr64 = L_SYS_getxattr; break;
  case L_IA32_SYS_lgetxattr: direct_nr64 = L_SYS_lgetxattr; break;
  case L_IA32_SYS_fgetxattr: direct_nr64 = L_SYS_fgetxattr; break;
  case L_IA32_SYS_listxattr: direct_nr64 = L_SYS_listxattr; break;
  case L_IA32_SYS_llistxattr: direct_nr64 = L_SYS_llistxattr; break;
  case L_IA32_SYS_flistxattr: direct_nr64 = L_SYS_flistxattr; break;
  case L_IA32_SYS_removexattr: direct_nr64 = L_SYS_removexattr; break;
  case L_IA32_SYS_lremovexattr: direct_nr64 = L_SYS_lremovexattr; break;
  case L_IA32_SYS_fremovexattr: direct_nr64 = L_SYS_fremovexattr; break;
  default: break;
  }
  if (direct_nr64 != (uint64_t)-1) {
    if (l_ia32_fwd_same(cur, tf, direct_nr64)) return;
  }

  /* Handle IA-32 syscalls not claimed by l_tab_* (legacy trap.c fallbacks +
   * divergent 32-bit structs/ABIs). */
  switch (nr) {
  case L_IA32_SYS_set_thread_area:
    linux_compat_ia32_set_thread_area(cur, tf);
    return;
  case L_IA32_SYS_get_thread_area:
    linux_compat_ia32_get_thread_area(cur, tf);
    return;
  case L_IA32_SYS_clone:
    linux_compat_ia32_clone(cur, tf);
    return;
  case L_IA32_SYS_clone3:
    linux_compat_ia32_clone3(cur, tf);
    return;
  case L_IA32_SYS_set_tid_address:
    linux_compat_ia32_set_tid_address(cur, tf);
    return;
  case L_IA32_SYS_set_robust_list:
    linux_compat_ia32_set_robust_list(cur, tf);
    return;
  case L_IA32_SYS_get_robust_list:
    linux_compat_ia32_get_robust_list(cur, tf);
    return;
  case L_IA32_SYS_futex:
    cur->l_futex_ts64 = 0;
    linux_compat_ia32_futex(cur, tf);
    return;
  case L_IA32_SYS_futex_time64:
    cur->l_futex_ts64 = 1;
    linux_compat_ia32_futex(cur, tf);
    return;
  case L_IA32_SYS_rt_sigaction:
    linux_compat_ia32_sigaction(cur, tf, 1);
    return;
  case L_IA32_SYS_sigaction:
    linux_compat_ia32_sigaction(cur, tf, 0);
    return;
  case L_IA32_SYS_rt_sigreturn:
    linux_compat_ia32_sigreturn(cur, tf, 1);
    return;
  case L_IA32_SYS_sigreturn:
    linux_compat_ia32_sigreturn(cur, tf, 0);
    return;
  case L_IA32_SYS_execve: {
    int rc = linux_execve(cur, tf, L_AT_FDCWD, l_arg(tf, 0), l_arg(tf, 1),
                          l_arg(tf, 2), 0);
    if (rc != LX_EXEC_DONE && rc != LX_EXEC_GONE) l_ia32_ret(tf, rc);
    return;
  }
  case L_IA32_SYS_execveat: {
    int rc = linux_execve(cur, tf, (int)(int32_t)l_arg(tf, 0), l_arg(tf, 1),
                          l_arg(tf, 2), l_arg(tf, 3), (int)(int32_t)l_arg(tf, 4));
    if (rc != LX_EXEC_DONE && rc != LX_EXEC_GONE) l_ia32_ret(tf, rc);
    return;
  }
  case L_IA32_SYS_mmap2:
    l_ia32_fwd64_args(cur, tf, L_SYS_mmap, l_arg(tf, 0),
                      l_arg(tf, 1), l_arg(tf, 2), l_arg(tf, 3), l_arg(tf, 4),
                      l_arg(tf, 5) << 12);
    return;
  case L_IA32_SYS_mmap: { /* old_mmap(struct mmap_arg_struct *arg) */
    struct l_ia32_mmap_arg_struct ma;
    if (l_copy_from_user(cur, &ma, l_arg(tf, 0), sizeof ma) != 0) {
      l_ia32_ret(tf, -EFAULT);
      return;
    }
    l_ia32_fwd64_args(cur, tf, L_SYS_mmap, ma.addr, ma.len, ma.prot, ma.flags,
                      ma.fd, ma.offset);
    return;
  }
  case L_IA32_SYS_read: {
    int fd = (int)(int32_t)l_arg(tf, 0);
    uint64_t ubuf = l_arg(tf, 1);
    int sz = (int)(int32_t)l_arg(tf, 2);
    if (sz < 0) { l_ia32_ret(tf, -EINVAL); return; }
    if (sz > 0 && !l_user_ok(cur, ubuf, (uint64_t)sz, 1)) {
      l_ia32_ret(tf, -EFAULT);
      return;
    }
    int r = file_read_user(cur, fd, ubuf, sz, tf);
    if (r == -2) { l_ia32_park(cur, tf); return; }
    l_ia32_ret(tf, (r == -1) ? -EBADF : r);
    return;
  }
  case L_IA32_SYS_write: {
    int fd = (int)(int32_t)l_arg(tf, 0);
    uint64_t ubuf = l_arg(tf, 1);
    int sz = (int)(int32_t)l_arg(tf, 2);
    if (sz < 0) { l_ia32_ret(tf, -EINVAL); return; }
    if (sz > 0 && !l_user_ok(cur, ubuf, (uint64_t)sz, 0)) {
      l_ia32_ret(tf, -EFAULT);
      return;
    }
    int r = file_write(cur, fd, (const void *)(uintptr_t)ubuf, sz, tf);
    if (r == -2) { l_ia32_park(cur, tf); return; }
    l_ia32_ret(tf, (r == -1) ? -(int64_t)file_fail_errno(cur, fd) : r);
    return;
  }
  case L_IA32_SYS_close: {
    int r = file_close(cur, (int)(int32_t)l_arg(tf, 0));
    l_ia32_ret(tf, r < 0 ? -EBADF : 0);
    return;
  }
  case L_IA32_SYS_lseek: {
    int err = 0;
    extern int64_t file_seek(struct process *p, int fd, int64_t offset,
                             int whence, int *errp);
    int64_t r = file_seek(cur, (int)(int32_t)l_arg(tf, 0),
                          (int64_t)(int32_t)l_arg(tf, 1),
                          (int)(int32_t)l_arg(tf, 2), &err);
    l_ia32_ret(tf, r < 0 ? -(int64_t)err : r);
    return;
  }
  case L_IA32_SYS__llseek: {
    int fd = (int)(int32_t)l_arg(tf, 0);
    uint64_t hi = l_arg(tf, 1), lo = l_arg(tf, 2);
    uint64_t ures = l_arg(tf, 3);
    int whence = (int)(int32_t)l_arg(tf, 4);
    int64_t off = (int64_t)((hi << 32) | (lo & 0xFFFFFFFFULL));
    int err = 0;
    extern int64_t file_seek(struct process *p, int fd, int64_t offset,
                             int whence, int *errp);
    int64_t r = file_seek(cur, fd, off, whence, &err);
    if (r < 0) { l_ia32_ret(tf, -(int64_t)err); return; }
    uint64_t res = (uint64_t)r;
    if (l_copy_to_user(cur, ures, &res, 8) != 0) {
      l_ia32_ret(tf, -EFAULT);
      return;
    }
    l_ia32_ret(tf, 0);
    return;
  }
  case L_IA32_SYS_readv:
    l_ia32_readv_writev(cur, tf, 0);
    return;
  case L_IA32_SYS_writev:
    l_ia32_readv_writev(cur, tf, 1);
    return;
  case L_IA32_SYS_pread64: {
    uint64_t off = l_arg(tf, 3) | (l_arg(tf, 4) << 32);
    if (!l_ia32_fwd64_args(cur, tf, L_SYS_pread64, l_arg(tf, 0), l_arg(tf, 1),
                           l_arg(tf, 2), off, 0, 0))
      l_ia32_ret(tf, -ENOSYS);
    return;
  }
  case L_IA32_SYS_pwrite64: {
    uint64_t off = l_arg(tf, 3) | (l_arg(tf, 4) << 32);
    if (!l_ia32_fwd64_args(cur, tf, L_SYS_pwrite64, l_arg(tf, 0), l_arg(tf, 1),
                           l_arg(tf, 2), off, 0, 0))
      l_ia32_ret(tf, -ENOSYS);
    return;
  }
  case L_IA32_SYS_truncate64: {
    int64_t len = (int64_t)(l_arg(tf, 1) | (l_arg(tf, 2) << 32));
    char abs[VFS_PATH_MAX];
    int r = l_resolve_at_path(cur, L_AT_FDCWD, l_arg(tf, 0), abs, sizeof abs);
    if (r == 0) r = vfs_truncate(abs, len);
    l_ia32_ret(tf, r);
    return;
  }
  case L_IA32_SYS_ftruncate64: {
    int64_t len = (int64_t)(l_arg(tf, 1) | (l_arg(tf, 2) << 32));
    l_ia32_ret(tf, file_ftruncate(cur, (int)(int32_t)l_arg(tf, 0), len));
    return;
  }
  case L_IA32_SYS_truncate: {
    int64_t len = (int64_t)(int32_t)l_arg(tf, 1);
    char abs[VFS_PATH_MAX];
    int r = l_resolve_at_path(cur, L_AT_FDCWD, l_arg(tf, 0), abs, sizeof abs);
    if (r == 0) r = vfs_truncate(abs, len);
    l_ia32_ret(tf, r);
    return;
  }
  case L_IA32_SYS_ftruncate:
    l_ia32_ret(tf, file_ftruncate(cur, (int)(int32_t)l_arg(tf, 0),
                                  (int64_t)(int32_t)l_arg(tf, 1)));
    return;
  case L_IA32_SYS_fallocate: {
    uint64_t off = l_arg(tf, 2) | (l_arg(tf, 3) << 32);
    uint64_t len = l_arg(tf, 4) | (l_arg(tf, 5) << 32);
    if (!l_ia32_fwd64_args(cur, tf, L_SYS_fallocate, l_arg(tf, 0), l_arg(tf, 1),
                           off, len, 0, 0))
      l_ia32_ret(tf, -ENOSYS);
    return;
  }
  case L_IA32_SYS_fadvise64: {
    uint64_t off = l_arg(tf, 1) | (l_arg(tf, 2) << 32);
    l_ia32_fwd64_args(cur, tf, L_SYS_fadvise64, l_arg(tf, 0), off,
                      l_arg(tf, 3), l_arg(tf, 4), 0, 0);
    return;
  }
  case L_IA32_SYS_fadvise64_64: {
    uint64_t off = l_arg(tf, 1) | (l_arg(tf, 2) << 32);
    uint64_t len = l_arg(tf, 3) | (l_arg(tf, 4) << 32);
    l_ia32_fwd64_args(cur, tf, L_SYS_fadvise64, l_arg(tf, 0), off, len,
                      l_arg(tf, 5), 0, 0);
    return;
  }
  case L_IA32_SYS_stat64:
    l_ia32_stat_at(cur, tf, L_AT_FDCWD, l_arg(tf, 0), l_arg(tf, 1), 0, 1);
    return;
  case L_IA32_SYS_lstat64:
    l_ia32_stat_at(cur, tf, L_AT_FDCWD, l_arg(tf, 0), l_arg(tf, 1),
                   L_AT_SYMLINK_NOFOLLOW, 1);
    return;
  case L_IA32_SYS_fstat64: {
    struct k_stat ks;
    int err = 0;
    if (file_stat_fd(cur, (int)(int32_t)l_arg(tf, 0), &ks, &err) != 0) {
      l_ia32_ret(tf, -(err ? err : EBADF));
      return;
    }
    l_ia32_ret(tf, l_ia32_stat_fill(cur, tf, &ks, l_arg(tf, 1), 1));
    return;
  }
  case L_IA32_SYS_fstatat64:
    l_ia32_stat_at(cur, tf, (int)(int32_t)l_arg(tf, 0), l_arg(tf, 1),
                   l_arg(tf, 2), (int)(int32_t)l_arg(tf, 3), 1);
    return;
  case L_IA32_SYS_stat:
    l_ia32_stat_at(cur, tf, L_AT_FDCWD, l_arg(tf, 0), l_arg(tf, 1), 0, 0);
    return;
  case L_IA32_SYS_lstat:
    l_ia32_stat_at(cur, tf, L_AT_FDCWD, l_arg(tf, 0), l_arg(tf, 1),
                   L_AT_SYMLINK_NOFOLLOW, 0);
    return;
  case L_IA32_SYS_fstat: {
    struct k_stat ks;
    int err = 0;
    if (file_stat_fd(cur, (int)(int32_t)l_arg(tf, 0), &ks, &err) != 0) {
      l_ia32_ret(tf, -(err ? err : EBADF));
      return;
    }
    l_ia32_ret(tf, l_ia32_stat_fill(cur, tf, &ks, l_arg(tf, 1), 0));
    return;
  }
  case L_IA32_SYS_statfs:
  case L_IA32_SYS_statfs64: {
    int is64 = (nr == L_IA32_SYS_statfs64);
    char abs[VFS_PATH_MAX];
    int r = l_resolve_at_path(cur, L_AT_FDCWD, l_arg(tf, 0), abs, sizeof abs);
    if (r != 0) { l_ia32_ret(tf, r); return; }
    struct vfs_statfs vs;
    if (vfs_statfs_path(abs, &vs) != 0) { l_ia32_ret(tf, -ENOENT); return; }
    uint32_t sz = is64 ? (uint32_t)l_arg(tf, 1) : 64u;
    uint64_t ubuf = is64 ? l_arg(tf, 2) : l_arg(tf, 1);
    l_ia32_statfs_fill(cur, tf, &vs, ubuf, sz, is64);
    return;
  }
  case L_IA32_SYS_fstatfs:
  case L_IA32_SYS_fstatfs64: {
    int is64 = (nr == L_IA32_SYS_fstatfs64);
    char fpath[VFS_PATH_MAX];
    if (file_path_of(process_group(cur), (int)(int32_t)l_arg(tf, 0), fpath,
                     sizeof fpath) != 0) {
      l_ia32_ret(tf, -EBADF);
      return;
    }
    struct vfs_statfs vs;
    if (vfs_statfs_path(fpath, &vs) != 0) { l_ia32_ret(tf, -ENOSYS); return; }
    uint32_t sz = is64 ? (uint32_t)l_arg(tf, 1) : 64u;
    uint64_t ubuf = is64 ? l_arg(tf, 2) : l_arg(tf, 1);
    l_ia32_statfs_fill(cur, tf, &vs, ubuf, sz, is64);
    return;
  }
  case L_IA32_SYS_fcntl:
  case L_IA32_SYS_fcntl64: {
    int fd = (int)(int32_t)l_arg(tf, 0);
    int cmd = (int)(int32_t)l_arg(tf, 1);
    uint64_t arg = l_arg(tf, 2);
    if (cmd == L_IA32_F_GETLK64 || cmd == L_IA32_F_SETLK64 || cmd == L_IA32_F_SETLKW64) {
      struct l_ia32_flock64 fl32;
      if (!arg || l_copy_from_user(cur, &fl32, arg, sizeof fl32) != 0) {
        l_ia32_ret(tf, -EFAULT);
        return;
      }
      if (cmd == L_IA32_F_GETLK64) {
        fl32.l_type = 2; /* F_UNLCK */
        l_ia32_ret(tf, l_copy_to_user(cur, arg, &fl32, sizeof fl32) == 0 ? 0 : -EFAULT);
      } else {
        l_ia32_ret(tf, 0);
      }
      return;
    }
    if (cmd == 5 /* F_GETLK */ || cmd == 6 /* F_SETLK */ || cmd == 7 /* F_SETLKW */) {
      struct l_ia32_flock fl32;
      if (!arg || l_copy_from_user(cur, &fl32, arg, sizeof fl32) != 0) {
        l_ia32_ret(tf, -EFAULT);
        return;
      }
      if (cmd == 5) {
        fl32.l_type = 2;
        l_ia32_ret(tf, l_copy_to_user(cur, arg, &fl32, sizeof fl32) == 0 ? 0 : -EFAULT);
      } else {
        l_ia32_ret(tf, 0);
      }
      return;
    }
    if (!l_ia32_fwd_same(cur, tf, L_SYS_fcntl))
      l_ia32_ret(tf, (int64_t)file_fcntl(cur, fd, cmd, arg));
    return;
  }
  case L_IA32_SYS_ugetrlimit:
  case L_IA32_SYS_getrlimit:
  case L_IA32_SYS_setrlimit: {
    int res = (int)(int32_t)l_arg(tf, 0);
    uint64_t url = l_arg(tf, 1);
    struct process *grp = process_group(cur);
    if (nr == L_IA32_SYS_setrlimit) {
      struct l_ia32_rlimit32 rl;
      if (!url || l_copy_from_user(cur, &rl, url, sizeof rl) != 0) {
        l_ia32_ret(tf, -EFAULT);
        return;
      }
      if (res == 7 /* RLIMIT_NOFILE */ && grp) {
        if (rl.rlim_cur > rl.rlim_max) { l_ia32_ret(tf, -EINVAL); return; }
        grp->rlim_nofile_cur = rl.rlim_cur == 0xffffffffu ? MAX_OPEN_FDS : rl.rlim_cur;
        grp->rlim_nofile_max = rl.rlim_max == 0xffffffffu ? MAX_OPEN_FDS : rl.rlim_max;
      }
      l_ia32_ret(tf, 0);
      return;
    }
    struct l_ia32_rlimit32 rl = {0xffffffffu, 0xffffffffu};
    if (res == 7 && grp) {
      rl.rlim_cur = grp->rlim_nofile_cur ? grp->rlim_nofile_cur : 1024u;
      rl.rlim_max = grp->rlim_nofile_max ? grp->rlim_nofile_max : 4096u;
    } else if (res == 3 /* RLIMIT_STACK */) {
      rl.rlim_cur = 8u * 1024u * 1024u;
      rl.rlim_max = 0xffffffffu;
    }
    l_ia32_ret(tf, l_copy_to_user(cur, url, &rl, sizeof rl) == 0 ? 0 : -EFAULT);
    return;
  }
  case L_IA32_SYS_getrusage: {
    int who = (int)(int32_t)l_arg(tf, 0);
    uint64_t uru = l_arg(tf, 1);
    if (who != 0 && who != -1 && who != 1) { l_ia32_ret(tf, -EINVAL); return; }
    struct ho_rusage hru;
    process_rusage(cur, who, &hru);
    struct l_ia32_rusage32 r32;
    for (unsigned i = 0; i < sizeof r32; i++) ((uint8_t *)&r32)[i] = 0;
    r32.ru_utime.tv_sec = (int32_t)hru.ru_utime_sec;
    r32.ru_utime.tv_usec = (int32_t)hru.ru_utime_usec;
    r32.ru_stime.tv_sec = (int32_t)hru.ru_stime_sec;
    r32.ru_stime.tv_usec = (int32_t)hru.ru_stime_usec;
    r32.ru_maxrss = (int32_t)hru.ru_maxrss;
    r32.ru_minflt = (int32_t)hru.ru_minflt;
    r32.ru_majflt = (int32_t)hru.ru_majflt;
    r32.ru_nvcsw = (int32_t)hru.ru_nvcsw;
    r32.ru_nivcsw = (int32_t)hru.ru_nivcsw;
    l_ia32_ret(tf, l_copy_to_user(cur, uru, &r32, sizeof r32) == 0 ? 0 : -EFAULT);
    return;
  }
  case L_IA32_SYS_clock_gettime:
    l_ia32_clock_gettime(cur, tf, 0);
    return;
  case L_IA32_SYS_clock_gettime64:
    l_ia32_clock_gettime(cur, tf, 1);
    return;
  case L_IA32_SYS_clock_getres:
    l_ia32_clock_getres(cur, tf, 0);
    return;
  case L_IA32_SYS_clock_getres_time64:
    l_ia32_clock_getres(cur, tf, 1);
    return;
  case L_IA32_SYS_gettimeofday: {
    extern uint64_t hb_clock_realtime_us(void);
    uint64_t utv = l_arg(tf, 0), utz = l_arg(tf, 1);
    if (utv) {
      uint64_t us = hb_clock_realtime_us();
      struct l_ia32_timeval32 tv = {(int32_t)(us / 1000000ULL),
                                    (int32_t)(us % 1000000ULL)};
      if (l_copy_to_user(cur, utv, &tv, sizeof tv) != 0) {
        l_ia32_ret(tf, -EFAULT);
        return;
      }
    }
    if (utz) {
      uint32_t tz[2] = {0, 0};
      if (l_copy_to_user(cur, utz, tz, sizeof tz) != 0) {
        l_ia32_ret(tf, -EFAULT);
        return;
      }
    }
    l_ia32_ret(tf, 0);
    return;
  }
  case L_IA32_SYS_nanosleep:
    l_ia32_nanosleep(cur, tf, 1, 0, l_arg(tf, 0), 0);
    return;
  case L_IA32_SYS_clock_nanosleep:
    l_ia32_nanosleep(cur, tf, (int)(int32_t)l_arg(tf, 0),
                     (int)(int32_t)l_arg(tf, 1), l_arg(tf, 2), 0);
    return;
  case L_IA32_SYS_clock_nanosleep_time64:
    l_ia32_nanosleep(cur, tf, (int)(int32_t)l_arg(tf, 0),
                     (int)(int32_t)l_arg(tf, 1), l_arg(tf, 2), 1);
    return;
  case L_IA32_SYS_utimensat:
    l_ia32_utimensat(cur, tf, 0);
    return;
  case L_IA32_SYS_utimensat_time64:
    l_ia32_utimensat(cur, tf, 1);
    return;
  case L_IA32_SYS_select:
  case L_IA32_SYS__newselect:
    l_ia32_select_pselect(cur, tf, 0, 0);
    return;
  case L_IA32_SYS_pselect6:
    l_ia32_select_pselect(cur, tf, 1, 0);
    return;
  case L_IA32_SYS_pselect6_time64:
    l_ia32_select_pselect(cur, tf, 1, 1);
    return;
  case L_IA32_SYS_poll: {
    uint64_t ufds = l_arg(tf, 0);
    int nfds = (int)(int32_t)l_arg(tf, 1);
    int tmo = (int)(int32_t)l_arg(tf, 2);
    if (nfds < 0 || nfds > K_FD_SETSIZE) { l_ia32_ret(tf, -EINVAL); return; }
    if (nfds > 0 && (!ufds || (ufds & 3u) || !l_user_ok(cur, ufds, (uint64_t)nfds * sizeof(struct k_pollfd), 1))) {
      l_ia32_ret(tf, -EFAULT);
      return;
    }
    int r = file_poll_us(cur, (struct k_pollfd *)(uintptr_t)ufds, nfds,
                         tmo < 0 ? -1 : (int64_t)tmo * 1000LL);
    if (r == -2) { l_ia32_park(cur, tf); return; }
    l_ia32_ret(tf, r);
    return;
  }
  case L_IA32_SYS_ppoll:
  case L_IA32_SYS_ppoll_time64: {
    uint64_t ufds = l_arg(tf, 0);
    int nfds = (int)(int32_t)l_arg(tf, 1);
    int64_t us = -1;
    int err = l_ia32_read_ts_us(cur, l_arg(tf, 2), nr == L_IA32_SYS_ppoll_time64, &us);
    if (err != 0) { l_ia32_ret(tf, err); return; }
    if (nfds < 0 || nfds > K_FD_SETSIZE) { l_ia32_ret(tf, -EINVAL); return; }
    if (nfds > 0 && (!ufds || (ufds & 3u) || !l_user_ok(cur, ufds, (uint64_t)nfds * sizeof(struct k_pollfd), 1))) {
      l_ia32_ret(tf, -EFAULT);
      return;
    }
    int r = file_poll_us(cur, (struct k_pollfd *)(uintptr_t)ufds, nfds, us);
    if (r == -2) { l_ia32_park(cur, tf); return; }
    l_ia32_ret(tf, r);
    return;
  }
  case L_IA32_SYS_epoll_pwait2: {
    int64_t us = -1;
    int err = l_ia32_read_ts_us(cur, l_arg(tf, 3), 1, &us);
    if (err != 0) { l_ia32_ret(tf, err); return; }
    int ms = (us < 0) ? -1 : (int)((us + 999LL) / 1000LL);
    uint64_t saved_r3 = tf->regs[4];
    uint64_t orig_elr = tf->elr;
    tf->regs[4] = saved_r3;
    (void)ms;
    /* Forward epoll_pwait2 via epoll_pwait (ms resolution) when needed */
    if (!l_ia32_fwd64_args(cur, tf, L_SYS_epoll_wait, l_arg(tf, 0),
                           l_arg(tf, 1), l_arg(tf, 2), (uint64_t)(int64_t)ms,
                           0, 0))
      l_ia32_ret(tf, -ENOSYS);
    (void)orig_elr;
    return;
  }
  case L_IA32_SYS_socketcall:
    l_ia32_socketcall(cur, tf);
    return;
  case L_IA32_SYS_sendmsg:
    l_ia32_sendmsg_recvmsg(cur, tf, (int)(int32_t)l_arg(tf, 0), l_arg(tf, 1),
                           (int)(int32_t)l_arg(tf, 2), 0);
    return;
  case L_IA32_SYS_recvmsg:
    l_ia32_sendmsg_recvmsg(cur, tf, (int)(int32_t)l_arg(tf, 0), l_arg(tf, 1),
                           (int)(int32_t)l_arg(tf, 2), 1);
    return;
  case L_IA32_SYS_ipc:
    l_ia32_ipc(cur, tf);
    return;
  case L_IA32_SYS_semget:
    l_ia32_fwd_same(cur, tf, L_SYS_semget);
    return;
  case L_IA32_SYS_semctl:
    l_ia32_fwd_same(cur, tf, L_SYS_semctl);
    return;
  case L_IA32_SYS_shmget:
    l_ia32_fwd_same(cur, tf, L_SYS_shmget);
    return;
  case L_IA32_SYS_shmat:
    l_ia32_fwd_same(cur, tf, L_SYS_shmat);
    return;
  case L_IA32_SYS_shmdt:
    l_ia32_fwd_same(cur, tf, L_SYS_shmdt);
    return;
  case L_IA32_SYS_shmctl:
    l_ia32_fwd_same(cur, tf, L_SYS_shmctl);
    return;
  case L_IA32_SYS_msgget:
    l_ia32_fwd_same(cur, tf, L_SYS_msgget);
    return;
  case L_IA32_SYS_msgsnd:
    l_ia32_fwd_same(cur, tf, L_SYS_msgsnd);
    return;
  case L_IA32_SYS_msgrcv:
    l_ia32_fwd_same(cur, tf, L_SYS_msgrcv);
    return;
  case L_IA32_SYS_msgctl:
    l_ia32_fwd_same(cur, tf, L_SYS_msgctl);
    return;
  case L_IA32_SYS_waitpid:
  case L_IA32_SYS_wait4: {
    int want = (int)(int32_t)l_arg(tf, 0);
    uint64_t ustatus = l_arg(tf, 1);
    int opts = (int)(int32_t)l_arg(tf, 2);
    uint64_t uru = (nr == L_IA32_SYS_wait4) ? l_arg(tf, 3) : 0;
    if (ustatus && !l_user_ok(cur, ustatus, 4, 1)) { l_ia32_ret(tf, -EFAULT); return; }
    if (uru) {
      struct l_ia32_rusage32 rz;
      for (unsigned i = 0; i < sizeof rz; i++) ((uint8_t *)&rz)[i] = 0;
      if (l_copy_to_user(cur, uru, &rz, sizeof rz) != 0) {
        l_ia32_ret(tf, -EFAULT);
        return;
      }
    }
    int r = process_wait_args(tf, want, (int *)(uintptr_t)ustatus, opts, 0);
    if (r > 0 && uru) {
      struct ho_rusage hru;
      process_rusage(cur, -1, &hru);
      struct l_ia32_rusage32 r32;
      for (unsigned i = 0; i < sizeof r32; i++) ((uint8_t *)&r32)[i] = 0;
      r32.ru_utime.tv_sec = (int32_t)hru.ru_utime_sec;
      r32.ru_utime.tv_usec = (int32_t)hru.ru_utime_usec;
      r32.ru_stime.tv_sec = (int32_t)hru.ru_stime_sec;
      r32.ru_stime.tv_usec = (int32_t)hru.ru_stime_usec;
      r32.ru_maxrss = (int32_t)hru.ru_maxrss;
      (void)l_copy_to_user(cur, uru, &r32, sizeof r32);
    }
    l_ia32_ret(tf, r);
    return;
  }
  case L_IA32_SYS_waitid: {
    int which = (int)(int32_t)l_arg(tf, 0);
    int upid = (int)(int32_t)l_arg(tf, 1);
    uint64_t uinfo = l_arg(tf, 2);
    int opts = (int)(int32_t)l_arg(tf, 3);
    int out_pid = 0, out_st = 0;
    int r = process_waitid_try(cur, which, upid, 0u, opts, &out_pid, &out_st, 0);
    if (r > 0 && uinfo) {
      struct l_ia32_siginfo si;
      for (unsigned i = 0; i < sizeof si; i++) ((uint8_t *)&si)[i] = 0;
      si.si_signo = 17; /* SIGCHLD */
      si.si_code = 1;   /* CLD_EXITED */
      si._fields[0] = (uint32_t)out_pid;
      si._fields[1] = 0u;
      si._fields[2] = (uint32_t)((out_st >> 8) & 0xff);
      if (l_copy_to_user(cur, uinfo, &si, sizeof si) != 0) {
        l_ia32_ret(tf, -EFAULT);
        return;
      }
    }
    l_ia32_ret(tf, r >= 0 ? 0 : r);
    return;
  }
  case L_IA32_SYS_getdents64: {
    int fd = (int)(int32_t)l_arg(tf, 0);
    uint64_t ubuf = l_arg(tf, 1);
    int cnt = (int)(int32_t)l_arg(tf, 2);
    if (cnt < 0 || !l_user_ok(cur, ubuf, (uint64_t)cnt, 1)) {
      l_ia32_ret(tf, cnt < 0 ? -EINVAL : -EFAULT);
      return;
    }
    extern int file_getdents64(struct process *p, int fd, void *ubuf, int n);
    l_ia32_ret(tf, file_getdents64(cur, fd, (void *)(uintptr_t)ubuf, cnt));
    return;
  }
  case L_IA32_SYS_getdents: {
    uint64_t ubuf = l_arg(tf, 1);
    int cnt = (int)(int32_t)l_arg(tf, 2);
    if (cnt < 0 || !l_user_ok(cur, ubuf, (uint64_t)cnt, 1)) {
      l_ia32_ret(tf, cnt < 0 ? -EINVAL : -EFAULT);
      return;
    }
    l_ia32_ret(tf, -ENOSYS);
    return;
  }
  case L_IA32_SYS_uname: {
    uint64_t u = l_arg(tf, 0);
    linux_utsname_t uts;
    linux_fill_utsname(&uts);
    l_ia32_ret(tf, l_copy_to_user(cur, u, &uts, sizeof uts) == 0 ? 0 : -EFAULT);
    return;
  }
  case L_IA32_SYS_sysinfo: {
    uint64_t u = l_arg(tf, 0);
    struct l_ia32_sysinfo si;
    for (unsigned i = 0; i < sizeof si; i++) ((uint8_t *)&si)[i] = 0;
    si.uptime = (int32_t)(timer_get_ms() / 1000ULL);
    si.totalram = 0x40000000u; /* 1 GiB unit-1 reported safely in u32 */
    si.freeram = 0x20000000u;
    si.procs = 8;
    si.mem_unit = 1;
    l_ia32_ret(tf, l_copy_to_user(cur, u, &si, sizeof si) == 0 ? 0 : -EFAULT);
    return;
  }
  case L_IA32_SYS_pipe: {
    uint64_t ufds = l_arg(tf, 0);
    int kfds[2];
    if (!ufds || !l_user_ok(cur, ufds, 8, 1)) { l_ia32_ret(tf, -EFAULT); return; }
    if (file_pipe(cur, kfds) != 0) { l_ia32_ret(tf, -EMFILE); return; }
    if (l_copy_to_user(cur, ufds, kfds, 8) != 0) {
      file_close(cur, kfds[0]); file_close(cur, kfds[1]);
      l_ia32_ret(tf, -EFAULT);
      return;
    }
    l_ia32_ret(tf, 0);
    return;
  }
  case L_IA32_SYS_dup:
    l_ia32_ret(tf, file_dup(cur, (int)(int32_t)l_arg(tf, 0)));
    return;
  case L_IA32_SYS_dup2: {
    int r = file_dup2(cur, (int)(int32_t)l_arg(tf, 0), (int)(int32_t)l_arg(tf, 1));
    l_ia32_ret(tf, r < 0 ? -EBADF : r);
    return;
  }
  case L_IA32_SYS_fork: {
    int pid = process_fork(tf);
    l_ia32_ret(tf, pid < 0 ? -EAGAIN : pid);
    return;
  }
  case L_IA32_SYS_exit_group:
    tf->regs[0] = (uint64_t)(int64_t)(int32_t)l_arg(tf, 0);
    process_exit(tf);
    return;
  case L_IA32_SYS_kill: {
    int pid = (int)(int32_t)l_arg(tf, 0);
    int sig = (int)(int32_t)l_arg(tf, 1);
    if (sig == 0) {
      l_ia32_ret(tf, process_pid_alive(pid) ? 0 : -ESRCH);
      return;
    }
    int r = process_signal(pid, sig);
    l_ia32_ret(tf, r);
    if (process_group(cur)->state == PROC_STATE_EXITED) schedule(tf, 0);
    return;
  }
  case L_IA32_SYS_getcwd: {
    uint64_t ubuf = l_arg(tf, 0);
    int size = (int)(int32_t)l_arg(tf, 1);
    struct process *grp = process_group(cur);
    if (!grp || size <= 0) { l_ia32_ret(tf, -EINVAL); return; }
    int len = 0;
    while (grp->cwd[len]) len++;
    if (len + 1 > size) { l_ia32_ret(tf, -ERANGE); return; }
    if (l_copy_to_user(cur, ubuf, grp->cwd, (uint64_t)len + 1u) != 0) {
      l_ia32_ret(tf, -EFAULT);
      return;
    }
    l_ia32_ret(tf, len + 1);
    return;
  }
  case L_IA32_SYS_chdir: {
    char abs[VFS_PATH_MAX], new_cwd[128];
    int r = l_resolve_at_path(cur, L_AT_FDCWD, l_arg(tf, 0), abs, sizeof abs);
    if (r != 0) { l_ia32_ret(tf, r); return; }
    extern int vfs_chdir(const char *path, char *out_new_cwd, int cap);
    if (vfs_chdir(abs, new_cwd, sizeof new_cwd) != 0) {
      l_ia32_ret(tf, -ENOENT);
      return;
    }
    struct process *grp = process_group(cur);
    if (grp) {
      int k = 0;
      while (new_cwd[k] && k < 127) { grp->cwd[k] = new_cwd[k]; k++; }
      grp->cwd[k] = '\0';
    }
    l_ia32_ret(tf, 0);
    return;
  }
  case L_IA32_SYS_fchdir: {
    char fpath[VFS_PATH_MAX], new_cwd[128];
    if (file_path_of(process_group(cur), (int)(int32_t)l_arg(tf, 0), fpath,
                     sizeof fpath) != 0) {
      l_ia32_ret(tf, -EBADF);
      return;
    }
    extern int vfs_chdir(const char *path, char *out_new_cwd, int cap);
    if (vfs_chdir(fpath, new_cwd, sizeof new_cwd) != 0) {
      l_ia32_ret(tf, -ENOTDIR);
      return;
    }
    struct process *grp = process_group(cur);
    if (grp) {
      int k = 0;
      while (new_cwd[k] && k < 127) { grp->cwd[k] = new_cwd[k]; k++; }
      grp->cwd[k] = '\0';
    }
    l_ia32_ret(tf, 0);
    return;
  }
  case L_IA32_SYS_mkdir: {
    char abs[VFS_PATH_MAX];
    int r = l_resolve_at_path(cur, L_AT_FDCWD, l_arg(tf, 0), abs, sizeof abs);
    if (r != 0) { l_ia32_ret(tf, r); return; }
    extern int file_mkdir(struct process *cur, const char *path);
    int mr = file_mkdir(cur, abs);
    l_ia32_ret(tf, mr < 0 ? -EEXIST : mr);
    return;
  }
  case L_IA32_SYS_unlink: {
    char abs[VFS_PATH_MAX];
    int r = l_resolve_at_path_ex(cur, L_AT_FDCWD, l_arg(tf, 0), 0, abs,
                                 sizeof abs);
    if (r != 0) { l_ia32_ret(tf, r); return; }
    int ur = vfs_unlink(abs);
    l_ia32_ret(tf, ur < 0 ? -ENOENT : ur);
    return;
  }
  case L_IA32_SYS_sigaltstack: {
    extern int linux_compat_ia32_sigaltstack(struct process *p, struct trap_frame *tf);
    linux_compat_ia32_sigaltstack(cur, tf);
    return;
  }
  case L_IA32_SYS_rseq:
    l_ia32_ret(tf, -ENOSYS);
    return;
  default:
    l_ia32_unhandled(cur, nr, tf->elr, l_arg(tf, 0));
    l_ia32_ret(tf, -ENOSYS);
    return;
  }
}
#endif
