/*
 * src/kernel/linux_compat_timers.c — the Linux timer family as real kernel
 * state: setitimer/getitimer/alarm, POSIX timer_create..timer_delete, and
 * timerfd.
 *
 * WHY THIS FILE (docs/rimworld-launch-log.md §35-§36)
 * ---------------------------------------------------
 * The guest had NO implementation of any of these: getitimer(36) was in no
 * syscall table and setitimer(38), alarm(37), timer_create(222..226) and
 * timerfd(283/286/287) were not even named in linux_syscall.h, so every one of
 * them answered ENOSYS.  A managed runtime that builds a Task continuation or
 * a System.Threading.Timer on a timer would hang with its thread pool idle —
 * exactly the shape of the RimWorld loader stall — so "the timer is never
 * armed because the syscall does not exist" had to be excluded by measurement
 * (src/user/linux_probe_timers.c) instead of by reasoning.
 *
 * DESIGN
 * ------
 * One small fixed table, one 100 Hz tick (arch/x64/timer.c's timer_reload,
 * CPU0 only), and no per-timer thread: an expiry either
 *   - raises the configured real-time signal on the owning process group
 *     (ITIMER_REAL / POSIX SIGEV_SIGNAL), through the same process_signal()
 *     that kill(2) uses, or
 *   - bumps a timerfd's expiration counter, which makes the fd readable for
 *     read(2)/poll(2)/select(2).
 * A timerfd read returns the accumulated u64 count and resets it, as Linux
 * does; a disarmed timerfd blocks until it is armed (a timed park: the reader
 * is woken at the timer's next expiry, and re-checks).
 *
 * WHAT IS DELIBERATELY NOT HERE
 * -----------------------------
 * ITIMER_VIRTUAL/ITIMER_PROF (CPU-time timers: this kernel has no per-process
 * CPU-time accounting to charge them against), SIGEV_THREAD (needs a thread
 * created by the kernel on the caller's behalf), and timer overrun accounting
 * beyond "how many expiries have not been consumed".  Each answers -EINVAL /
 * reports 0 honestly rather than pretending.
 */

#include "linux_compat.h"

#include <stdint.h>

#include "arch/trap.h"
#include "epoll_et.h"
#include "errno.h"
#include "fs.h"
#include "linux_layout.h"
#include "kline.h"
#include "linux_syscall.h"
#include "process.h"
#include "frame.h" /* C1-k5: epoll entry arrays */
#include "kmem.h"

/* Multi-tab Chrome runs 3-5 timerfd/MessagePumpEpoll threads per process
 * across 15-30 processes (1024 * 56 B = ~56 KiB BSS). */
#define LT_MAX 1024

/* Same contract as every other l_tab_* handler: write the result and say
   "answered" (linux_compat_fd.c/linux_compat_mem.c each carry this three-line
   helper privately). */
static int l_ret(struct trap_frame *tf, int64_t v) {
  tf->regs[0] = (uint64_t)v;
  return 1;
}

/* SIGALRM is Linux 14; process.h names only the signals the native engine
   uses, so the number lives here (it is the Linux ABI's, not ours). */
#define L_SIGALRM 14

#define LT_ITIMER 0
#define LT_POSIX 1
#define LT_TFD 2

struct l_tmr {
  int used;
  int kind;
  int pid;      /* owning process group (leader pid) */
  int sig;      /* signal to raise, 0 = none */
  int slot;     /* timerfd: which fd-slot record this is (unused: kind identity) */
  uint64_t next;      /* absolute monotonic us (timer_get_us), 0 = disarmed */
  uint64_t interval;  /* us, 0 = one-shot (C1-k6: was ms) */
  uint64_t expir;     /* expirations not yet consumed (timerfd) */
  uint32_t rx_gen;    /* Gate C2: monotonic expiry generation (EPOLLET) */
  int32_t clockid;
};

static struct l_tmr lt[LT_MAX];
static spinlock_t lt_lock;

/* kb_timespec / kb_timeval in the guest's layout. */
struct lt_timespec {
  int64_t sec;
  int64_t nsec;
};
struct lt_itimerspec {
  struct lt_timespec interval;
  struct lt_timespec value;
};
struct lt_timeval {
  int64_t sec;
  int64_t usec;
};
struct lt_itimerval {
  struct lt_timeval interval;
  struct lt_timeval value;
};

/* C1-k6: the table is in microseconds.  A value rounds UP to the next
   microsecond (a timer never fires early); a huge tv_sec saturates. */
static int64_t ts_to_us(const struct lt_timespec *ts) {
  if (ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000LL) return -1;
  int64_t sec = ts->sec > 9000000000000LL ? 9000000000000LL : ts->sec;
  return sec * 1000000 + (ts->nsec + 999) / 1000;
}

static int64_t tv_to_us(const struct lt_timeval *tv) {
  if (tv->sec < 0 || tv->usec < 0 || tv->usec >= 1000000LL) return -1;
  int64_t sec = tv->sec > 9000000000000LL ? 9000000000000LL : tv->sec;
  return sec * 1000000 + tv->usec;
}

static void us_to_timespec(uint64_t us, struct lt_timespec *ts) {
  ts->sec = (int64_t)(us / 1000000);
  ts->nsec = (int64_t)(us % 1000000) * 1000;
}

static void us_to_timeval(uint64_t us, struct lt_timeval *tv) {
  tv->sec = (int64_t)(us / 1000000);
  tv->usec = (int64_t)(us % 1000000);
}

/* C1-k6: an absolute it_value on clock `clockid` -> the table's monotonic
   microseconds.  The realtime clocks (0, 5, 8, 11) are shifted by the
   current realtime-monotonic offset; the rest are the monotonic base. */
static uint64_t lt_abs_to_mono(int clockid, uint64_t v) {
  extern uint64_t timer_get_us(void);
  extern uint64_t hb_clock_realtime_us(void);
  if (clockid == 0 || clockid == 5 || clockid == 8 || clockid == 11) {
    uint64_t rt = hb_clock_realtime_us(), mono = timer_get_us();
    return v > rt ? mono + (v - rt) : mono; /* already past: due now */
  }
  return v ? v : 1;
}

/* C1-k6: an armed timer gets a one-shot covering its next expiry, so it
   fires on time instead of at the next 10 ms tick (process.c). */
extern void sched_hrt_cover_ext(uint64_t deadline_us);

static int lt_alloc(int kind, int pid, int sig) {
  uint64_t f = spinlock_acquire_irqsave(&lt_lock);
  int i;
  for (i = 0; i < LT_MAX; i++)
    if (!lt[i].used) break;
  if (i == LT_MAX) {
    spinlock_release_irqrestore(&lt_lock, f);
    return -1;
  }
  lt[i].used = 1;
  lt[i].kind = kind;
  lt[i].pid = pid;
  lt[i].sig = sig;
  lt[i].next = 0;
  lt[i].interval = 0;
  lt[i].expir = 0;
  lt[i].rx_gen = 0;
  lt[i].clockid = 1; /* CLOCK_MONOTONIC until the caller says otherwise */
  spinlock_release_irqrestore(&lt_lock, f);
  return i;
}

static void lt_free(int i) {
  if (i < 0 || i >= LT_MAX) return;
  uint64_t f = spinlock_acquire_irqsave(&lt_lock);
  lt[i].used = 0;
  lt[i].next = 0;
  spinlock_release_irqrestore(&lt_lock, f);
}

static void lt_arm(int i, uint64_t next_us, uint64_t interval_us) {
  uint64_t f = spinlock_acquire_irqsave(&lt_lock);
  lt[i].next = next_us;
  lt[i].interval = interval_us;
  spinlock_release_irqrestore(&lt_lock, f);
  if (next_us) sched_hrt_cover_ext(next_us);
}

/* C1-k6: count the expiries due by `now` and advance `next` past it.
   Caller holds lt_lock.  Returns the number of expiries added. */
static uint64_t lt_catch_up_locked(int i, uint64_t now) {
  uint64_t next = lt[i].next;
  if (!next || now < next) return 0;
  uint64_t n = 1;
  if (lt[i].interval) {
    n += (now - next) / lt[i].interval;
    lt[i].next = next + n * lt[i].interval;
  } else {
    lt[i].next = 0;
  }
  lt[i].expir += n;
  lt[i].rx_gen += (uint32_t)n;
  return n;
}

/* The tick.  Called from the PIT interrupt on CPU 0 (arch/x64/timer.c) once
   per 10 ms, and -- C1-k6 -- from any CPU's high-resolution one-shot, with
   interrupts off; everything below is lock-only and allocation-free.  `now`
   is timer_get_us.  The expiry is re-checked under lt_lock, so two CPUs that
   tick at once cannot both fire one expiry. */
void linux_compat_timer_tick(uint64_t now) {
  for (int i = 0; i < LT_MAX; i++) {
    if (!lt[i].used || !lt[i].next || now < lt[i].next) continue;
    int kind, pid, sig;
    uint64_t n;
    {
      uint64_t f = spinlock_acquire_irqsave(&lt_lock);
      kind = lt[i].kind;
      pid = lt[i].pid;
      sig = lt[i].sig;
      /* Advance BEFORE the signal so a handler that rearms cannot double-fire
         this tick, and so a slow consumer sees real overruns. */
      n = lt[i].used ? lt_catch_up_locked(i, now) : 0;
      spinlock_release_irqrestore(&lt_lock, f);
    }
    if (n) {
      if (kind == LT_TFD) {
        poll_notify_obj(&lt[i]); /* Gate C2: wake timerfd poll/epoll waiters */
      } else if (sig > 0) {
        extern int process_signal(int pid, int sig);
        (void)process_signal(pid, sig);
      }
    }
  }
}

/* C1-k6: the nearest armed expiry of any timer (0 = none), read without the
   lock (aligned 64-bit loads; a stale value costs one empty fire).  Called
   by the one-shot's fire under proc_lock, so it must not take lt_lock. */
uint64_t linux_compat_timer_next_us(void) {
  uint64_t best = 0;
  for (int i = 0; i < LT_MAX; i++) {
    uint64_t n = __atomic_load_n(&lt[i].next, __ATOMIC_RELAXED);
    if (!n || !__atomic_load_n(&lt[i].used, __ATOMIC_RELAXED)) continue;
    if (!best || n < best) best = n;
  }
  return best;
}

/* ---- fd side: a timerfd is a FILE_TYPE_TIMERFD global file ---------------- */

/* fs.c allocates the fd (the fd table and its helpers are private to it);
   this side owns the timer state.  Returns the slot index or -errno. */
int lt_timerfd_new(int clockid, int flags) {
  if (flags & ~(0x80000 /* TFD_CLOEXEC */ | 0x800 /* TFD_NONBLOCK */))
    return -EINVAL;
  struct process *grp = process_group(current_process());
  if (!grp) return -EINVAL;
  int slot = lt_alloc(LT_TFD, grp->pid, 0);
  if (slot < 0) return -ENOMEM;
  lt[slot].clockid = clockid;
  return slot;
}

/* Called by fs.c when the last reference to the file goes away. */
void lt_timerfd_release(int slot) { lt_free(slot); }

int lt_timerfd_settime(int slot, int flags, const struct lt_itimerspec *its) {
  extern uint64_t timer_get_us(void);
  int64_t val = ts_to_us(&its->value);
  int64_t itv = ts_to_us(&its->interval);
  if (val < 0 || itv < 0) return -EINVAL;
  if (slot < 0 || slot >= LT_MAX || !lt[slot].used) return -EBADF;
  uint64_t next = 0;
  if (val > 0) {
    next = (flags & 1 /* TIMER_ABSTIME */)
               ? lt_abs_to_mono(lt[slot].clockid, (uint64_t)val)
               : timer_get_us() + (uint64_t)val;
  }
  uint64_t f = spinlock_acquire_irqsave(&lt_lock);
  lt[slot].next = next;
  lt[slot].interval = (uint64_t)itv;
  lt[slot].expir = 0; /* (re)arming or disarming discards unread expiries, as Linux */
  spinlock_release_irqrestore(&lt_lock, f);
  if (next) sched_hrt_cover_ext(next);
  return 0;
}

int lt_timerfd_gettime(int slot, struct lt_itimerspec *its) {
  extern uint64_t timer_get_us(void);
  if (slot < 0 || slot >= LT_MAX || !lt[slot].used) return -EBADF;
  uint64_t now = timer_get_us();
  uint64_t f = spinlock_acquire_irqsave(&lt_lock);
  (void)lt_catch_up_locked(slot, now);
  uint64_t next = lt[slot].next, itv = lt[slot].interval;
  spinlock_release_irqrestore(&lt_lock, f);
  us_to_timespec(itv, &its->interval);
  us_to_timespec(next && next > now ? next - now : 0, &its->value);
  return 0;
}

/* -EAGAIN when nothing has expired and the fd is non-blocking; the caller
   (file_read) decides how to park.  C1-k6: expiries are counted from the
   clock at read time (lt_catch_up_locked), not only at the tick, so a read
   or poll right after the deadline sees it. */
int lt_timerfd_take(int slot, uint64_t *out) {
  extern uint64_t timer_get_us(void);
  if (slot < 0 || slot >= LT_MAX || !lt[slot].used) return -EBADF;
  uint64_t now = timer_get_us();
  uint64_t f = spinlock_acquire_irqsave(&lt_lock);
  (void)lt_catch_up_locked(slot, now);
  uint64_t n = lt[slot].expir;
  lt[slot].expir = 0;
  spinlock_release_irqrestore(&lt_lock, f);
  *out = n;
  return n ? 0 : -EAGAIN;
}

int lt_timerfd_pending(int slot) {
  extern uint64_t timer_get_us(void);
  if (slot < 0 || slot >= LT_MAX || !lt[slot].used) return 0;
  if (lt[slot].expir != 0) return 1;
  uint64_t nx = lt[slot].next;
  return nx && timer_get_us() >= nx;
}

uint64_t lt_timerfd_next(int slot) {
  if (slot < 0 || slot >= LT_MAX || !lt[slot].used) return 0;
  return lt[slot].next;
}

const void *lt_timerfd_key(int slot) {
  return (slot >= 0 && slot < LT_MAX) ? (const void *)&lt[slot] : 0;
}

uint32_t lt_timerfd_rx_gen(int slot) {
  extern uint64_t timer_get_us(void);
  if (slot < 0 || slot >= LT_MAX || !lt[slot].used) return 0;
  uint64_t nx = __atomic_load_n(&lt[slot].next, __ATOMIC_RELAXED);
  if (nx && timer_get_us() >= nx) {
    uint64_t f = spinlock_acquire_irqsave(&lt_lock);
    if (lt[slot].used) (void)lt_catch_up_locked(slot, timer_get_us());
    uint32_t g = lt[slot].rx_gen;
    spinlock_release_irqrestore(&lt_lock, f);
    return g;
  }
  return __atomic_load_n(&lt[slot].rx_gen, __ATOMIC_ACQUIRE);
}

/* ---- setitimer / getitimer / alarm -------------------------------------- */

#define L_ITIMER_REAL 0

static int lt_itimer_index(struct process *p) {
  /* one ITIMER_REAL per process group, synthesised as a table row whose kind
     is LT_ITIMER and whose pid is the group leader */
  for (int i = 0; i < LT_MAX; i++)
    if (lt[i].used && lt[i].kind == LT_ITIMER && lt[i].pid == p->pid) return i;
  return -1;
}

static int l_tmr_setitimer(struct process *p, struct trap_frame *tf) {
  int which = (int)l_argi(tf, 0);
  uint64_t unew = l_arg(tf, 1);
  uint64_t uold = l_arg(tf, 2);
  if (which != L_ITIMER_REAL) return l_ret(tf, -EINVAL); /* VIRTUAL/PROF: no CPU-time clock */
  struct process *grp = process_group(p);
  if (!grp) return l_ret(tf, -EINVAL);
  struct lt_itimerval nv;
  if (unew && l_copy_from_user(p, &nv, unew, sizeof nv) != 0)
    return l_ret(tf, -EFAULT);
  extern uint64_t timer_get_us(void);
  int i = lt_itimer_index(grp);
  if (uold) {
    struct lt_itimerval ov;
    ov.interval.sec = ov.interval.usec = 0;
    ov.value.sec = ov.value.usec = 0;
    if (i >= 0) {
      uint64_t f = spinlock_acquire_irqsave(&lt_lock);
      uint64_t next = lt[i].next, itv = lt[i].interval;
      spinlock_release_irqrestore(&lt_lock, f);
      uint64_t now = timer_get_us();
      us_to_timeval(itv, &ov.interval);
      us_to_timeval(next && next > now ? next - now : 0, &ov.value);
    }
    if (l_copy_to_user(p, uold, &ov, sizeof ov) != 0)
      return l_ret(tf, -EFAULT);
  }
  if (!unew) return l_ret(tf, 0);
  int64_t val = tv_to_us(&nv.value);
  int64_t itv = tv_to_us(&nv.interval);
  if (val < 0 || itv < 0) return l_ret(tf, -EINVAL);
  if (i < 0 && val > 0) {
    i = lt_alloc(LT_ITIMER, grp->pid, L_SIGALRM);
    if (i < 0) return l_ret(tf, -ENOMEM);
  }
  if (i >= 0) {
    uint64_t next = val > 0 ? timer_get_us() + (uint64_t)val : 0;
    lt_arm(i, next, itv > 0 ? (uint64_t)itv : 0);
  }
  return l_ret(tf, 0);
}

static int l_tmr_getitimer(struct process *p, struct trap_frame *tf) {
  int which = (int)l_argi(tf, 0);
  uint64_t uold = l_arg(tf, 1);
  if (which != L_ITIMER_REAL) return l_ret(tf, -EINVAL);
  if (!uold) return l_ret(tf, -EFAULT);
  struct process *grp = process_group(p);
  if (!grp) return l_ret(tf, -EINVAL);
  struct lt_itimerval ov;
  ov.interval.sec = ov.interval.usec = 0;
  ov.value.sec = ov.value.usec = 0;
  int i = lt_itimer_index(grp);
  if (i >= 0) {
    extern uint64_t timer_get_us(void);
    uint64_t f = spinlock_acquire_irqsave(&lt_lock);
    uint64_t next = lt[i].next, itv = lt[i].interval;
    spinlock_release_irqrestore(&lt_lock, f);
    uint64_t now = timer_get_us();
    us_to_timeval(itv, &ov.interval);
    us_to_timeval(next && next > now ? next - now : 0, &ov.value);
  }
  if (l_copy_to_user(p, uold, &ov, sizeof ov) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

/* alarm(2) IS setitimer(ITIMER_REAL) on Linux, and glibc builds it that way.
   It matters here beyond tidiness: rule 35's note records that a SIGALRM-based
   diagnostic never ran in this guest because alarm(2) was ENOSYS. */
static int l_tmr_alarm(struct process *p, struct trap_frame *tf) {
  unsigned secs = (unsigned)l_arg(tf, 0);
  struct process *grp = process_group(p);
  if (!grp) return l_ret(tf, -EINVAL);
  extern uint64_t timer_get_us(void);
  unsigned prev = 0;
  int i = lt_itimer_index(grp);
  if (i >= 0) {
    uint64_t f = spinlock_acquire_irqsave(&lt_lock);
    uint64_t next = lt[i].next;
    spinlock_release_irqrestore(&lt_lock, f);
    uint64_t now = timer_get_us();
    /* Linux rounds the remaining time to the NEAREST second, minimum 1. */
    if (next && next > now) {
      prev = (unsigned)((next - now + 500000) / 1000000);
      if (!prev) prev = 1;
    }
  }
  if (i < 0 && secs > 0) {
    i = lt_alloc(LT_ITIMER, grp->pid, L_SIGALRM);
    if (i < 0) return l_ret(tf, -ENOMEM);
  }
  if (i >= 0)
    lt_arm(i, secs ? timer_get_us() + (uint64_t)secs * 1000000 : 0, 0);
  return l_ret(tf, (int64_t)prev);
}

/* pause(2): park until a signal is delivered.  Implemented as an infinite
   timed block that the signal path interrupts (the same -EINTR contract every
   other park honours, rule 57). */
static int l_tmr_pause(struct process *p, struct trap_frame *tf) {
  (void)tf;
  if (!p) return 1;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  if (process_park_ok_locked(p)) { /* C1-k4: never re-park the dead */
    p->wake_ms = 0;
    p->state = PROC_STATE_BLOCKED;
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return -2;
}

/* ---- POSIX timers ------------------------------------------------------- */

#define L_SIGEV_SIGNAL 0
#define L_SIGEV_NONE 1

static int l_tmr_create(struct process *p, struct trap_frame *tf) {
  int clockid = (int)l_argi(tf, 0);
  uint64_t usev = l_arg(tf, 1);
  uint64_t utid = l_arg(tf, 2);
  if (!utid) return l_ret(tf, -EFAULT);
  /* every supported clock shares the monotonic base; the clock id only
     decides how an ABSTIME it_value is read (C1-k6: lt_abs_to_mono) */
  int sig = 0;
  if (usev) {
    struct {
      uint64_t value;
      int32_t signo;
      int32_t notify;
      uint8_t pad[32];
    } sev;
    if (l_copy_from_user(p, &sev, usev, sizeof sev) != 0)
      return l_ret(tf, -EFAULT);
    if (sev.notify == L_SIGEV_SIGNAL)
      sig = sev.signo;
    else if (sev.notify == L_SIGEV_NONE)
      sig = 0;
    else
      return l_ret(tf, -EINVAL); /* SIGEV_THREAD / THREAD_ID: not supported */
    if (sig < 0 || sig >= HO_SIG_MAX) return l_ret(tf, -EINVAL);
  }
  struct process *grp = process_group(p);
  if (!grp) return l_ret(tf, -EINVAL);
  int i = lt_alloc(LT_POSIX, grp->pid, sig);
  if (i < 0) return l_ret(tf, -ENOMEM);
  lt[i].clockid = clockid;
  int32_t handle = i + 1; /* timer_t is an opaque int here; 0 is never valid */
  if (l_copy_to_user(p, utid, &handle, sizeof handle) != 0) {
    lt_free(i);
    return l_ret(tf, -EFAULT);
  }
  return l_ret(tf, 0);
}

static int lt_posix_of(struct process *p, int64_t handle) {
  if (handle <= 0 || handle > LT_MAX) return -1;
  int i = (int)handle - 1;
  if (!lt[i].used || lt[i].kind != LT_POSIX) return -1;
  struct process *grp = process_group(p);
  if (!grp || lt[i].pid != grp->pid) return -1;
  return i;
}

static int l_tmr_settime(struct process *p, struct trap_frame *tf) {
  int64_t handle = l_argi(tf, 0);
  int flags = (int)l_argi(tf, 1);
  uint64_t unew = l_arg(tf, 2);
  uint64_t uold = l_arg(tf, 3);
  int i = lt_posix_of(p, handle);
  if (i < 0) return l_ret(tf, -EINVAL);
  struct lt_itimerspec nv;
  if (unew && l_copy_from_user(p, &nv, unew, sizeof nv) != 0)
    return l_ret(tf, -EFAULT);
  extern uint64_t timer_get_us(void);
  if (uold) {
    struct lt_itimerspec ov;
    uint64_t f = spinlock_acquire_irqsave(&lt_lock);
    uint64_t next = lt[i].next, itv = lt[i].interval;
    spinlock_release_irqrestore(&lt_lock, f);
    uint64_t now = timer_get_us();
    us_to_timespec(itv, &ov.interval);
    us_to_timespec(next && next > now ? next - now : 0, &ov.value);
    if (l_copy_to_user(p, uold, &ov, sizeof ov) != 0) return l_ret(tf, -EFAULT);
  }
  if (!unew) return l_ret(tf, 0);
  int64_t val = ts_to_us(&nv.value);
  int64_t itv = ts_to_us(&nv.interval);
  if (val < 0 || itv < 0) return l_ret(tf, -EINVAL);
  uint64_t next = 0;
  if (val > 0)
    next = (flags & 1) ? lt_abs_to_mono(lt[i].clockid, (uint64_t)val)
                       : timer_get_us() + (uint64_t)val;
  lt_arm(i, next, itv > 0 ? (uint64_t)itv : 0);
  return l_ret(tf, 0);
}

static int l_tmr_gettime(struct process *p, struct trap_frame *tf) {
  int64_t handle = l_argi(tf, 0);
  uint64_t ucur = l_arg(tf, 1);
  int i = lt_posix_of(p, handle);
  if (i < 0) return l_ret(tf, -EINVAL);
  if (!ucur) return l_ret(tf, -EFAULT);
  extern uint64_t timer_get_us(void);
  struct lt_itimerspec cv;
  uint64_t f = spinlock_acquire_irqsave(&lt_lock);
  uint64_t next = lt[i].next, itv = lt[i].interval;
  spinlock_release_irqrestore(&lt_lock, f);
  uint64_t now = timer_get_us();
  us_to_timespec(itv, &cv.interval);
  us_to_timespec(next && next > now ? next - now : 0, &cv.value);
  if (l_copy_to_user(p, ucur, &cv, sizeof cv) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

static int l_tmr_getoverrun(struct process *p, struct trap_frame *tf) {
  int64_t handle = l_argi(tf, 0);
  int i = lt_posix_of(p, handle);
  if (i < 0) return l_ret(tf, -EINVAL);
  uint64_t f = spinlock_acquire_irqsave(&lt_lock);
  uint64_t e = lt[i].expir;
  lt[i].expir = 0;
  spinlock_release_irqrestore(&lt_lock, f);
  return l_ret(tf, e ? (int64_t)(e - 1) : 0);
}

static int l_tmr_delete(struct process *p, struct trap_frame *tf) {
  int64_t handle = l_argi(tf, 0);
  int i = lt_posix_of(p, handle);
  if (i < 0) return l_ret(tf, -EINVAL);
  lt_free(i);
  return l_ret(tf, 0);
}

/* ---- epoll ---------------------------------------------------------------
 *
 * Not a timer, but the same question ("does a wait with a timeout behave")
 * and the same missing-syscall list: epoll_create/create1/ctl/wait/pwait all
 * answered ENOSYS.  This is a LEVEL-TRIGGERED implementation over the one
 * readiness engine the kernel already has (file_poll_fd): every wake re-polls
 * the registered set.  EPOLLET/EPOLLONESHOT are accepted and ignored
 * (level-triggered is the documented fallback of last resort; wineserver
 * asks for neither).
 *
 * C1-k4: the interest list held 32 fds and 8 instances system-wide.
 * wineserver keeps one fd per client thread (its request pipe) plus one per
 * process (its socket) in ONE epoll set; the 33rd add failed with ENOSPC,
 * wineserver perror()s and carries on, and that thread's requests are never
 * read again -- the client sits in read(reply_fd) forever (P2's wineboot
 * hang shape: every client BLOCKED, no futex, no timer, server polling).
 * Now 1024 fds per instance (the game: ~190 threads), 16 instances, and the
 * wait is woken by poll_notify() instead of re-scanning in 10 ms slices.
 */
/* C1-k5 (docs/cp-k5.md §3): one interest list holds up to MAX_OPEN_FDS fds
 * (a set can name every fd its process can open), 64 instances system-wide.
 * The entry array (16 B x 4096 = 64 KiB) is no longer inline: it comes from
 * the frame pool the first time a slot is used and stays with the slot (the
 * static part is ~100 B per instance). */
/* Both x86_64 and ARM64 scale epoll to 512 instances x MAX_OPEN_FDS (4096)
 * for multi-tab Chrome (15-30 processes x 3-5 MessagePumpEpoll threads).
 * Entry, ET-state, and kbit arrays are frame-pool allocated on first use so
 * static BSS actually shrinks vs the prior static le_kbit[64][4096]. */
#define LE_MAX 512
#define LE_FDS MAX_OPEN_FDS
#define LE_ENT_PAGES ((int)((LE_FDS * 16 + 4095) / 4096))
#define LE_KBIT_PAGES ((int)((LE_FDS + 4095) / 4096))
struct le_ent {
  int fd;
  uint32_t events;
  uint64_t data;
};
_Static_assert(sizeof(struct le_ent) == 16, "le_ent is 16 bytes");
struct l_epoll {
  spinlock_t lock;
  int used;
  int pid;
  int n;
  int rot;   /* C1-k4: round-robin start, so a busy fd cannot starve the rest */
  uint32_t busy;      /* C1-k4: consecutive waits answered at once ([EPOLLSPIN]) */
  uint64_t busy_t0;   /* ms of the first of them */
  uint64_t spin_rows; /* [EPOLLSPIN] rows printed */
  int hw;    /* C1-k4: high-water mark of n (one [EPOLLHW] row per new 2^k) */
  struct le_ent *e; /* LE_FDS entries (frame pool, kept with the slot) */
  struct epoll_et_state *st; /* Gate C2: LE_FDS ET/ONESHOT state records */
  uint8_t *kbit; /* LE_FDS keybit cache (frame pool, kept with the slot) */
};
static struct l_epoll le[LE_MAX];

#define LE_MASK_WORDS ((LE_MAX + 63) / 64)
static uint64_t le_used_mask[LE_MASK_WORDS];  /* published active epoll slots */
static uint64_t le_alloc_mask[LE_MASK_WORDS]; /* claimed slots (under le_lock) */

/* C1-k6 round 2 (docs/cp-k6.md §12): event-driven rescans.  Each entry
 * remembers its object's notification key (file_poll_keybit: 0..62, 64 =
 * notifies without a key, 65 = never notifies), refreshed by every full
 * scan.  A keyed poll_notify_obj() ORs its bit into le_pend of each set
 * whose filter has it; the next wait rechecks only the entries that bit
 * names, the keyless and non-notifying entries, and the entries it
 * reported last time (level-triggered: they may still be ready).  A full
 * scan runs after any epoll_ctl, after a keyless notification, when the
 * last wait filled maxevents, every 64th wait, and whenever more than one
 * thread waits on the set.  wineserver rescanned all ~200 of its pipes on
 * every wake (linux_probe_ipclat I3). */
#define LE_RECENT 32
static uint64_t le_interest[LE_MAX];   /* filter of the entries' keys */
static uint64_t le_pend[LE_MAX];       /* keys notified since the last take */
static uint8_t le_full[LE_MAX];        /* the next wait must scan everything */
static uint8_t le_has_other[LE_MAX];   /* entries with key 64/65 exist */
static int le_waiters[LE_MAX];
static uint32_t le_waits[LE_MAX];
static uint16_t le_recent[LE_MAX][LE_RECENT];
static int le_nrecent[LE_MAX];         /* -1: overflowed (full next time) */
static uint64_t le_scans_full, le_scans_part, le_scan_entries;
static int le_wait_on[MAX_PROCESSES]; /* slot+1 the thread is counted on */

void lt_epoll_pend_bits(uint64_t bits) {
  for (int w = 0; w < LE_MASK_WORDS; w++) {
    uint64_t m = __atomic_load_n(&le_used_mask[w], __ATOMIC_ACQUIRE);
    while (m) {
      int b = __builtin_ctzll(m);
      m &= m - 1;
      int i = (w << 6) + b;
      if (bits == ~0ull) {
        __atomic_store_n(&le_full[i], 1, __ATOMIC_SEQ_CST);
        continue;
      }
      if (__atomic_load_n(&le_interest[i], __ATOMIC_RELAXED) & bits)
        __atomic_fetch_or(&le_pend[i], bits, __ATOMIC_SEQ_CST);
    }
  }
}
static spinlock_t le_lock; /* slot allocation/free bitmap only */
static int le_active_count;
/* C1-k4: the deadline belongs to the WAITER (several threads may wait on one
   epoll instance), not to the instance; 0 = none. */
static uint64_t le_deadline[MAX_PROCESSES]; /* C1-k6: timer_get_us */

/* Lock-free per-thread epoll cleanup invoked on thread exit / kill / slot free
 * (process.c), mirroring file_select_forget(): clears any remembered epoll
 * deadline and decrements le_waiters[slot] if the thread died while parked. */
void lt_epoll_forget(int pid) {
  if (pid <= 0 || pid >= MAX_PROCESSES) return;
  __atomic_store_n(&le_deadline[pid], 0, __ATOMIC_RELEASE);
  int prev = __atomic_exchange_n(&le_wait_on[pid], 0, __ATOMIC_ACQ_REL);
  if (prev > 0 && prev <= LE_MAX)
    __atomic_fetch_sub(&le_waiters[prev - 1], 1, __ATOMIC_SEQ_CST);
}

int lt_epoll_new(void) {
  struct process *grp = process_group(current_process());
  if (!grp) return -EINVAL;
  int i = -1;
  uint64_t fl = spinlock_acquire_irqsave(&le_lock);
  for (int w = 0; w < LE_MASK_WORDS; w++) {
    uint64_t avail = ~le_alloc_mask[w];
    if (avail) {
      int b = __builtin_ctzll(avail);
      int cand = (w << 6) + b;
      if (cand < LE_MAX) {
        le_alloc_mask[w] |= 1ull << b;
        i = cand;
        break;
      }
    }
  }
  spinlock_release_irqrestore(&le_lock, fl);
  if (i < 0) return -ENOMEM;

  if (!le[i].e) {
    uint64_t pa = frame_alloc_contig(LE_ENT_PAGES);
    if (!pa) {
      fl = spinlock_acquire_irqsave(&le_lock);
      le_alloc_mask[i >> 6] &= ~(1ull << (i & 63));
      spinlock_release_irqrestore(&le_lock, fl);
      return -ENOMEM;
    }
    le[i].e = (struct le_ent *)phys_to_virt(pa);
  }
  if (!le[i].st) {
    uint64_t pa = frame_alloc_contig(LE_ENT_PAGES);
    if (!pa) {
      fl = spinlock_acquire_irqsave(&le_lock);
      le_alloc_mask[i >> 6] &= ~(1ull << (i & 63));
      spinlock_release_irqrestore(&le_lock, fl);
      return -ENOMEM;
    }
    le[i].st = (struct epoll_et_state *)phys_to_virt(pa);
  }
  if (!le[i].kbit) {
    uint64_t pa = frame_alloc_contig(LE_KBIT_PAGES);
    if (!pa) {
      fl = spinlock_acquire_irqsave(&le_lock);
      le_alloc_mask[i >> 6] &= ~(1ull << (i & 63));
      spinlock_release_irqrestore(&le_lock, fl);
      return -ENOMEM;
    }
    le[i].kbit = (uint8_t *)phys_to_virt(pa);
  }
  /* le[i].lock lives in zero-initialized BSS and is never re-initialized on
   * slot reuse so a racing lt_epoll_on_fd_close() holding it is never clobbered. */
  le_full[i] = 1; /* C1-k6 round 2: a fresh set scans everything */
  le_pend[i] = 0;
  /* Always subscribe to this epoll slot's own key so epoll_ctl() can wake
   * parked waiters via keyed poll_notify_obj(&le[i]) instead of ~0ull. */
  __atomic_store_n(&le_interest[i], 1ull << poll_key_bit(&le[i]), __ATOMIC_RELEASE);
  le_nrecent[i] = 0;
  le_waits[i] = 0;
  le[i].rot = 0;
  le[i].hw = 0;
  le[i].busy = 0;
  le[i].spin_rows = 0;
  fl = spinlock_acquire_irqsave(&le[i].lock);
  le[i].pid = grp->pid;
  le[i].n = 0;
  le[i].used = 1;
  spinlock_release_irqrestore(&le[i].lock, fl);
  __atomic_fetch_or(&le_used_mask[i >> 6], 1ull << (i & 63), __ATOMIC_RELEASE);
  __atomic_fetch_add(&le_active_count, 1, __ATOMIC_ACQ_REL);
  return i;
}

void lt_epoll_release(int slot) {
  if (slot < 0 || slot >= LE_MAX) return;
  int was_used = 0;
  uint64_t fl = spinlock_acquire_irqsave(&le[slot].lock);
  if (le[slot].used) {
    le[slot].used = 0;
    le[slot].n = 0;
    le[slot].pid = 0;
    was_used = 1;
  }
  spinlock_release_irqrestore(&le[slot].lock, fl);
  if (was_used) {
    __atomic_fetch_and(&le_used_mask[slot >> 6], ~(1ull << (slot & 63)),
                       __ATOMIC_RELEASE);
    __atomic_fetch_sub(&le_active_count, 1, __ATOMIC_ACQ_REL);
    fl = spinlock_acquire_irqsave(&le_lock);
    le_alloc_mask[slot >> 6] &= ~(1ull << (slot & 63));
    spinlock_release_irqrestore(&le_lock, fl);
  }
}

/* Gate C2 (epoll(7) Q6): automatically drop a closed (fd, g_fd) entry from
 * every epoll set owned by `p`'s process group.  Matching on g_fd (stored in
 * st[i].tag) ensures a concurrent thread that already reused the numeric fd
 * for a different open file description is never disturbed. */
void lt_epoll_on_fd_close(struct process *p, int fd, int g_fd) {
  if (__atomic_load_n(&le_active_count, __ATOMIC_ACQUIRE) <= 0) return;
  struct process *grp = process_group(p);
  if (!grp) return;
  int gpid = grp->pid;
  for (int w = 0; w < LE_MASK_WORDS; w++) {
    uint64_t m = __atomic_load_n(&le_used_mask[w], __ATOMIC_ACQUIRE);
    while (m) {
      int b = __builtin_ctzll(m);
      m &= m - 1;
      int s = (w << 6) + b;
      if (__atomic_load_n(&le[s].pid, __ATOMIC_RELAXED) != gpid) continue;
      int removed = 0;
      uint64_t fl = spinlock_acquire_irqsave(&le[s].lock);
      if (le[s].used && le[s].pid == gpid && le[s].e && le[s].st) {
        for (int i = 0; i < le[s].n; i++) {
          if (le[s].e[i].fd == fd &&
              (g_fd < 0 || le[s].st[i].tag == (int16_t)g_fd)) {
            int last = --le[s].n;
            le[s].e[i] = le[s].e[last];
            le[s].st[i] = le[s].st[last];
            removed = 1;
            i--;
          }
        }
      }
      spinlock_release_irqrestore(&le[s].lock, fl);
      if (removed) __atomic_store_n(&le_full[s], 1, __ATOMIC_SEQ_CST);
    }
  }
}

static int lt_epoll_of(struct process *p, int fd) {
  extern int file_epoll_slot(struct process *p, int fd);
  return file_epoll_slot(p, fd);
}

#define L_EPOLL_ADD 1
#define L_EPOLL_DEL 2
#define L_EPOLL_MOD 3

static int l_tmr_epoll_create(struct process *p, struct trap_frame *tf) {
  extern int file_epoll_create(struct process *cur, int flags);
  (void)l_argi(tf, 0);
  return l_ret(tf, file_epoll_create(p, 0));
}

static int l_tmr_epoll_create1(struct process *p, struct trap_frame *tf) {
  extern int file_epoll_create(struct process *cur, int flags);
  int flags = (int)l_argi(tf, 0);
  if (flags & ~0x80000 /* EPOLL_CLOEXEC */) return l_ret(tf, -EINVAL);
  return l_ret(tf, file_epoll_create(p, flags));
}

static int lt_epoll_ctl_core(struct process *p, int epfd, int op, int fd,
                             uint32_t events, uint64_t data) {
  extern int file_fd_gfd(struct process *p, int fd);
  int slot = lt_epoll_of(p, epfd);
  if (slot < 0) return (file_fcntl(p, epfd, K_F_GETFL, 0) < 0) ? -EBADF : -EINVAL;
  if (fd == epfd) return -EINVAL;
  struct l_epoll *e = &le[slot];
  __atomic_store_n(&le_full[slot], 1, __ATOMIC_SEQ_CST); /* C1-k6 round 2 */
  if (op == L_EPOLL_DEL) {
    int found = 0;
    uint64_t fl = spinlock_acquire_irqsave(&e->lock);
    for (int i = 0; i < e->n; i++)
      if (e->e[i].fd == fd) {
        int last = --e->n;
        e->e[i] = e->e[last];
        e->st[i] = e->st[last];
        found = 1;
        break;
      }
    spinlock_release_irqrestore(&e->lock, fl);
    if (found) {
      __atomic_store_n(&le_full[slot], 1, __ATOMIC_SEQ_CST);
      return 0;
    }
    return (file_fcntl(p, fd, K_F_GETFL, 0) < 0) ? -EBADF : -ENOENT;
  }
  if (op != L_EPOLL_ADD && op != L_EPOLL_MOD) return -EINVAL;
  int cur_gfd = file_fd_gfd(p, fd);
  if (cur_gfd < 0) return -EBADF;
  int hw_log = 0, full_log = 0, full_n = 0;
  uint64_t fl = spinlock_acquire_irqsave(&e->lock);
  int i;
  for (i = 0; i < e->n; i++)
    if (e->e[i].fd == fd) break;
  if (i < e->n) {
    if (op == L_EPOLL_ADD && e->st[i].tag == (int16_t)cur_gfd) {
      spinlock_release_irqrestore(&e->lock, fl);
      return -EEXIST;
    }
    if (op == L_EPOLL_MOD && e->st[i].tag != (int16_t)cur_gfd) {
      /* Stale entry from a closed fd that raced: not present for new g_fd. */
      int last = --e->n;
      e->e[i] = e->e[last];
      e->st[i] = e->st[last];
      spinlock_release_irqrestore(&e->lock, fl);
      __atomic_store_n(&le_full[slot], 1, __ATOMIC_SEQ_CST);
      return -ENOENT;
    }
  } else {
    if (op == L_EPOLL_MOD) {
      spinlock_release_irqrestore(&e->lock, fl);
      return -ENOENT;
    }
    if (e->n >= LE_FDS) {
      full_log = 1;
      full_n = e->n;
      spinlock_release_irqrestore(&e->lock, fl);
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[EPOLLFULL] pid=");
      kl_i(&kl, p->pid);
      kl_s(&kl, " n=");
      kl_i(&kl, full_n);
      kl_s(&kl, " fd=");
      kl_i(&kl, fd);
      kl_c(&kl, '\n');
      kl_emit(&kl);
      (void)full_log;
      return -ENOSPC;
    }
    e->n++;
    if (e->n > e->hw) {
      e->hw = e->n;
      if (e->hw >= 16 && (e->hw & (e->hw - 1)) == 0) hw_log = e->hw;
    }
  }
  e->e[i].fd = fd;
  e->e[i].events = events;
  e->e[i].data = data;
  epoll_et_arm(&e->st[i]); /* Gate C2: arm ET edge & rearm EPOLLONESHOT */
  e->st[i].tag = (int16_t)cur_gfd;
  spinlock_release_irqrestore(&e->lock, fl);
  __atomic_store_n(&le_full[slot], 1, __ATOMIC_SEQ_CST);
  if (hw_log) {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[EPOLLHW] pid=");
    kl_i(&kl, p->pid);
    kl_s(&kl, " n=");
    kl_i(&kl, hw_log);
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
  /* Keyed wakeup: only waiters parked on this epoll slot rescan. */
  if (__atomic_load_n(&le_waiters[slot], __ATOMIC_SEQ_CST)) poll_notify_obj(e);
  return 0;
}

static int l_tmr_epoll_ctl(struct process *p, struct trap_frame *tf) {
  int epfd = (int)l_argi(tf, 0);
  int op = (int)l_argi(tf, 1);
  int fd = (int)l_argi(tf, 2);
  uint64_t uev = l_arg(tf, 3);
  if (op == L_EPOLL_DEL)
    return l_ret(tf, lt_epoll_ctl_core(p, epfd, op, fd, 0, 0));
  if (op != L_EPOLL_ADD && op != L_EPOLL_MOD) return l_ret(tf, -EINVAL);
  linux_epoll_event_t ev;
  if (!uev) return l_ret(tf, -EFAULT);
  if (l_copy_from_user(p, &ev, uev, sizeof ev) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, lt_epoll_ctl_core(p, epfd, op, fd, ev.events, ev.data));
}

/* C1-k6: timeout_us: -1 forever, 0 poll, else microseconds (epoll_wait's
   int ms * 1000, or epoll_pwait2's timespec).  The deadline is remembered
   per thread across the rewound restarts, in timer_get_us microseconds. */
static int l_tmr_epoll_wait_common(struct process *p, struct trap_frame *tf,
                                   int64_t timeout_us) {
  extern int file_poll_fd(struct process *p, int fd, short events);
  extern int file_fd_notifies(struct process *p, int fd);
  int epfd = (int)l_argi(tf, 0);
  uint64_t uev = l_arg(tf, 1);
  int maxev = (int)l_argi(tf, 2);
  extern uint64_t timer_get_ms(void);
  extern uint64_t timer_get_us(void);
  int slot = lt_epoll_of(p, epfd);
  if (slot < 0) return l_ret(tf, -EINVAL);
  if (maxev <= 0) return l_ret(tf, -EINVAL);
  struct l_epoll *e = &le[slot];
  int me = (p->pid > 0 && p->pid < MAX_PROCESSES) ? p->pid : 0;
  extern int file_poll_keybit(struct process *p, int fd);
  poll_unpark(p);
  /* a waiter counts once across its rewound restarts (le_wait_on) */
  if (__atomic_load_n(&le_wait_on[me], __ATOMIC_ACQUIRE) != slot + 1) {
    int prev = __atomic_exchange_n(&le_wait_on[me], slot + 1, __ATOMIC_ACQ_REL);
    if (prev > 0 && prev <= LE_MAX)
      __atomic_fetch_sub(&le_waiters[prev - 1], 1, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&le_waiters[slot], 1, __ATOMIC_SEQ_CST);
  }
#define LE_DONE()                                                          \
  do {                                                                     \
    int _prev = __atomic_exchange_n(&le_wait_on[me], 0, __ATOMIC_ACQ_REL); \
    if (_prev > 0 && _prev <= LE_MAX)                                      \
      __atomic_fetch_sub(&le_waiters[_prev - 1], 1, __ATOMIC_SEQ_CST);     \
  } while (0)
  for (;;) {
    uint64_t seen = poll_seq_snapshot(); /* C1-k4: before the scan */
    extern void fs_poll_cap_reset(void);
    extern uint64_t fs_poll_cap_get(void);
    fs_poll_cap_reset(); /* C1-k6: an armed timerfd caps the park */
    int all_notify = 1;
    int n = __atomic_load_n(&e->n, __ATOMIC_ACQUIRE);
    int out = 0;
    int start = (n > 0) ? (e->rot % n) : 0;
    /* C1-k6 round 2: full or partial (see le_kbit above) */
    int full = __atomic_exchange_n(&le_full[slot], 0, __ATOMIC_SEQ_CST) ||
               (le_waits[slot]++ & 63) == 0 || le_nrecent[slot] < 0 ||
               __atomic_load_n(&le_waiters[slot], __ATOMIC_RELAXED) > 1;
    uint64_t pend = __atomic_exchange_n(&le_pend[slot], 0, __ATOMIC_SEQ_CST);
    int nrec = full ? 0 : le_nrecent[slot];
    if (full) {
      le_scans_full++;
      uint64_t interest = 1ull << poll_key_bit(e);
      int other = 0;
      for (int base = 0; base < n; base += 64) {
        int batch_fds[64];
        int cnt = 0;
        uint64_t lfl = spinlock_acquire_irqsave(&e->lock);
        int cur_n = e->n;
        if (cur_n < n) n = cur_n;
        for (; cnt < 64 && base + cnt < n; cnt++)
          batch_fds[cnt] = e->e[base + cnt].fd;
        spinlock_release_irqrestore(&e->lock, lfl);
        for (int j = 0; j < cnt; j++) {
          int kfd = batch_fds[j];
          int kb = (kfd >= 0) ? file_poll_keybit(p, kfd) : 64;
          le[slot].kbit[base + j] = (uint8_t)kb;
          if (kb < 63) interest |= 1ull << kb;
          else { interest |= POLL_KEYLESS_BIT; other = 1; }
        }
      }
      __atomic_store_n(&le_interest[slot], interest, __ATOMIC_SEQ_CST);
      le_has_other[slot] = (uint8_t)other;
      if (n > 0 && start >= n) start = e->rot % n;
    } else {
      le_scans_part++;
    }
    int nrecent_new = 0;
    for (int k = 0; k < n && out < maxev; k++) {
      int i = (start + k) % n;
      if (!full) {
        int kb = le[slot].kbit[i];
        int look = kb >= 63 || ((pend >> kb) & 1);
        for (int r = 0; !look && r < nrec; r++)
          if (le_recent[slot][r] == i) look = 1;
        if (!look) {
          if (all_notify && kb == 65) all_notify = 0;
          continue;
        }
      }
      le_scan_entries++;
      struct le_ent ent;
      struct epoll_et_state st;
      {
        uint64_t lfl = spinlock_acquire_irqsave(&e->lock);
        if (i >= e->n) {
          spinlock_release_irqrestore(&e->lock, lfl);
          continue;
        }
        ent = e->e[i];
        st = e->st[i];
        spinlock_release_irqrestore(&e->lock, lfl);
      }
      if (!st.armed) continue; /* EPOLLONESHOT disarmed until MOD */
      short want = 0;
      if (ent.events & L_EPOLLIN) want |= 0x1;       /* EPOLLIN    -> POLLIN    */
      if (ent.events & L_EPOLLPRI) want |= 0x2;      /* EPOLLPRI   -> POLLPRI   */
      if (ent.events & L_EPOLLOUT) want |= 0x4;      /* EPOLLOUT   -> POLLOUT   */
      if (ent.events & L_EPOLLRDHUP) want |= 0x2000; /* EPOLLRDHUP -> POLLRDHUP */
      uint32_t rx_gen = 0, tx_gen = 0;
      int rv = file_poll_fd_ex(p, ent.fd, want, &rx_gen, &tx_gen);
      if (rv & 0x20) continue; /* POLLNVAL: epoll never reports a dead fd */
      if (all_notify && !file_fd_notifies(p, ent.fd)) all_notify = 0;
      uint32_t fire = epoll_et_peek(ent.events, &st, (uint32_t)rv,
                                    rx_gen, tx_gen);
      if (!fire) {
        if (ent.events & L_EPOLLET) {
          uint64_t lfl = spinlock_acquire_irqsave(&e->lock);
          if (i < e->n && e->e[i].fd == ent.fd && e->st[i].tag == st.tag)
            e->st[i] = st;
          spinlock_release_irqrestore(&e->lock, lfl);
        }
        continue;
      }
      /* Gate C2 SMP: atomically claim/disarm EPOLLONESHOT (and commit ET state)
       * under e->lock BEFORE copying to user so two concurrent waiters on the
       * same epoll fd cannot both deliver one EPOLLONESHOT event; roll back on
       * -EFAULT. */
      struct epoll_et_state prev_st = st;
      int claimed = 0;
      {
        uint64_t lfl = spinlock_acquire_irqsave(&e->lock);
        if (i < e->n && e->e[i].fd == ent.fd && e->st[i].tag == st.tag) {
          if (!(ent.events & L_EPOLLONESHOT) || e->st[i].armed) {
            prev_st = e->st[i];
            st = e->st[i];
            epoll_et_commit(ent.events, &st, fire, rx_gen, tx_gen);
            e->st[i] = st;
            claimed = 1;
          }
        }
        spinlock_release_irqrestore(&e->lock, lfl);
      }
      if (!claimed) continue;
      linux_epoll_event_t ev;
      ev.events = fire;
#ifdef LINUX_LAYOUT_ARM64
      ev.__pad = 0;
#endif
      ev.data = ent.data;
      if (l_copy_to_user(p, uev + (uint64_t)out * sizeof ev, &ev, sizeof ev) != 0) {
        uint64_t lfl = spinlock_acquire_irqsave(&e->lock);
        if (i < e->n && e->e[i].fd == ent.fd && e->st[i].tag == prev_st.tag)
          e->st[i] = prev_st;
        spinlock_release_irqrestore(&e->lock, lfl);
        le_deadline[me] = 0;
        LE_DONE();
        return l_ret(tf, -EFAULT);
      }
      /* Only level-triggered entries stay in le_recent; ET/ONESHOT re-trigger
         solely on fresh readiness edges or EPOLL_CTL_MOD. */
      if (!(ent.events & (L_EPOLLET | L_EPOLLONESHOT))) {
        if (nrecent_new < LE_RECENT) le_recent[slot][nrecent_new++] = (uint16_t)i;
        else nrecent_new = LE_RECENT + 1;
      }
      out++;
      e->rot = i + 1;
    }
    /* C1-k6 round 2: what the next partial wait must recheck */
    le_nrecent[slot] = (out >= maxev || nrecent_new > LE_RECENT) ? -1 : nrecent_new;
    if (out > 0) {
      le_deadline[me] = 0;
      /* C1-k4: a level-triggered set that answers every wait at once for
         seconds is an event loop that is not consuming what it is told
         (P2: wineserver st=RUNNING for minutes while every client waits).
         Name the ready entries, at most 6 rows per instance. */
      uint64_t tnow = timer_get_ms();
      if (e->busy++ == 0) e->busy_t0 = tnow;
      if (e->busy >= 20000 && e->spin_rows < 6) {
        e->spin_rows++;
        for (int k = 0; k < n; k++) {
          short want = 0;
          if (e->e[k].events & 0x1) want |= 0x1;
          if (e->e[k].events & 0x4) want |= 0x4;
          int rv = file_poll_fd(p, e->e[k].fd, want);
          if (!rv || (rv & 0x20)) continue;
          struct kline kl;
          kl_init(&kl);
          kl_s(&kl, "[EPOLLSPIN] pid=");
          kl_i(&kl, p->pid);
          kl_s(&kl, " waits=");
          kl_i(&kl, (long)e->busy);
          kl_s(&kl, " ms=");
          kl_i(&kl, (long)(tnow - e->busy_t0));
          kl_s(&kl, " fd=");
          kl_i(&kl, e->e[k].fd);
          kl_s(&kl, " ev=0x");
          kl_hex(&kl, e->e[k].events);
          kl_s(&kl, " rv=0x");
          kl_hex(&kl, (unsigned long)rv);
          kl_s(&kl, " data=0x");
          kl_hex(&kl, (unsigned long)e->e[k].data);
          kl_c(&kl, '\n');
          kl_emit(&kl);
        }
        e->busy = 0;
      }
      LE_DONE();
      return l_ret(tf, out);
    }
    e->busy = 0;
    uint64_t now = timer_get_us();
    if (timeout_us == 0) { le_deadline[me] = 0; LE_DONE(); return l_ret(tf, 0); }
    if (le_deadline[me] == 0 && timeout_us > 0) le_deadline[me] = now + (uint64_t)timeout_us;
    if (le_deadline[me] && now >= le_deadline[me]) { le_deadline[me] = 0; LE_DONE(); return l_ret(tf, 0); }
    uint64_t wake = now + (all_notify ? 250000 : 10000);
    if (le_deadline[me] && le_deadline[me] < wake) wake = le_deadline[me];
    {
      uint64_t cap = fs_poll_cap_get();
      if (cap && cap < wake) wake = cap > now ? cap : now + 1;
    }
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    /* C1-k4: the signal check comes BEFORE the park commits; it used to run
       after BLOCKED was set, so an EINTR return left the thread BLOCKED while
       it ran on in user space. */
    if (linux_compat_sig_deliverable(p)) {
      spinlock_release_irqrestore(&proc_lock, flags);
      le_deadline[me] = 0;
      LE_DONE();
      return l_ret(tf, -EINTR);
    }
    if (process_park_ok_locked(p)) { /* C1-k4: never re-park the dead */
      /* C1-k6 round 2: woken by the keys of this set's entries (and every
         keyless notification, via POLL_KEYLESS_BIT when it has such fds) */
      if (poll_park_bloom_locked(p, seen,
                                 __atomic_load_n(&le_interest[slot], __ATOMIC_RELAXED))) {
        spinlock_release_irqrestore(&proc_lock, flags);
        continue; /* an event raced the scan */
      }
      proc_set_deadline_us(p, wake); /* C1-k6: met by the one-shot */
      p->state = PROC_STATE_BLOCKED;
    } else {
      spinlock_release_irqrestore(&proc_lock, flags);
      le_deadline[me] = 0;
      LE_DONE();
      return l_ret(tf, -EINTR);
    }
    spinlock_release_irqrestore(&proc_lock, flags);
#if defined(__x86_64__)
    if ((tf->cs & 3) == 3) tf->elr -= 2; /* rewind the x64 2-byte syscall */
#else
    tf->elr -= 4; /* rewind the AArch64 4-byte svc #0 */
#endif
    save_context(p, tf);
    schedule(tf, 0);
    return 1;
  }
#undef LE_DONE
}

static int l_tmr_epoll_wait(struct process *p, struct trap_frame *tf) {
  int timeout = (int)l_argi(tf, 3); /* ms; negative = forever */
  return l_tmr_epoll_wait_common(p, tf, timeout < 0 ? -1 : (int64_t)timeout * 1000);
}

/* C1-k6: epoll_pwait2(epfd, events, maxevents, const struct timespec *tmo,
   sigmask, sigsetsize): the nanosecond-timeout form (NULL = forever).  The
   sigmask is not applied, as for epoll_pwait. */
static int l_tmr_epoll_pwait2(struct process *p, struct trap_frame *tf) {
  uint64_t uts = l_arg(tf, 3);
  int64_t us = -1;
  if (uts) {
    int r = l_timespec_to_us(p, uts, &us);
    if (r != 0) return l_ret(tf, r);
    if (us > 100000000000LL) us = 100000000000LL;
  }
  return l_tmr_epoll_wait_common(p, tf, us);
}

/* ---- timerfd syscalls --------------------------------------------------- */

static int l_tmr_tfd_create(struct process *p, struct trap_frame *tf) {
  extern int file_timerfd_create(struct process *cur, int clockid, int flags);
  return l_ret(tf, file_timerfd_create(p, (int)l_argi(tf, 0), (int)l_argi(tf, 1)));
}

static int lt_tfd_of(struct process *p, int fd) {
  extern int file_timerfd_slot(struct process *p, int fd);
  return file_timerfd_slot(p, fd);
}

static int l_tmr_tfd_settime(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  int flags = (int)l_argi(tf, 1);
  uint64_t unew = l_arg(tf, 2);
  uint64_t uold = l_arg(tf, 3);
  int slot = lt_tfd_of(p, fd);
  if (slot < 0) return l_ret(tf, -EINVAL);
  struct lt_itimerspec nv;
  if (unew && l_copy_from_user(p, &nv, unew, sizeof nv) != 0)
    return l_ret(tf, -EFAULT);
  if (uold) {
    struct lt_itimerspec ov;
    if (lt_timerfd_gettime(slot, &ov) == 0 &&
        l_copy_to_user(p, uold, &ov, sizeof ov) != 0)
      return l_ret(tf, -EFAULT);
  }
  if (!unew) return l_ret(tf, 0);
  return l_ret(tf, lt_timerfd_settime(slot, flags, &nv));
}

static int l_tmr_tfd_gettime(struct process *p, struct trap_frame *tf) {
  int fd = (int)l_argi(tf, 0);
  uint64_t ucur = l_arg(tf, 1);
  int slot = lt_tfd_of(p, fd);
  if (slot < 0) return l_ret(tf, -EINVAL);
  if (!ucur) return l_ret(tf, -EFAULT);
  struct lt_itimerspec cv;
  int r = lt_timerfd_gettime(slot, &cv);
  if (r != 0) return l_ret(tf, r);
  if (l_copy_to_user(p, ucur, &cv, sizeof cv) != 0) return l_ret(tf, -EFAULT);
  return l_ret(tf, 0);
}

const struct l_sysent l_tab_tmr[] = {
  {L_SYS_pause, l_tmr_pause, "pause"},
  {L_SYS_alarm, l_tmr_alarm, "alarm"},
  {L_SYS_setitimer, l_tmr_setitimer, "setitimer"},
  {L_SYS_getitimer, l_tmr_getitimer, "getitimer"},
  {L_SYS_timer_create, l_tmr_create, "timer_create"},
  {L_SYS_timer_settime, l_tmr_settime, "timer_settime"},
  {L_SYS_timer_gettime, l_tmr_gettime, "timer_gettime"},
  {L_SYS_timer_getoverrun, l_tmr_getoverrun, "timer_getoverrun"},
  {L_SYS_timer_delete, l_tmr_delete, "timer_delete"},
  {L_SYS_epoll_create, l_tmr_epoll_create, "epoll_create"},
  {L_SYS_epoll_create1, l_tmr_epoll_create1, "epoll_create1"},
  {L_SYS_epoll_ctl, l_tmr_epoll_ctl, "epoll_ctl"},
  {L_SYS_epoll_wait, l_tmr_epoll_wait, "epoll_wait"},
  {L_SYS_epoll_pwait, l_tmr_epoll_wait, "epoll_pwait"},
  {441, l_tmr_epoll_pwait2, "epoll_pwait2"},
  {L_SYS_timerfd_create, l_tmr_tfd_create, "timerfd_create"},
  {L_SYS_timerfd_settime, l_tmr_tfd_settime, "timerfd_settime"},
  {L_SYS_timerfd_gettime, l_tmr_tfd_gettime, "timerfd_gettime"},
  L_SYSENT_END
};

#ifdef KERNEL_MODE_UNIT_TEST
#include "unit_test.h"
#include "linux_compat_inotify.h"
#include "ipc_proto.h"
#include "vfs.h"
extern int process_kill(int pid);
extern int file_epoll_create(struct process *cur, int flags);

struct ut_epoll_ev {
  uint32_t events;
  uint64_t data;
};

/* Non-blocking kernel-space epoll_wait poll pass for unit testing. */
static int lt_epoll_poll_kern(struct process *p, int epfd,
                              struct ut_epoll_ev *out_ev, int maxev) {
  int slot = lt_epoll_of(p, epfd);
  if (slot < 0 || maxev <= 0) return -EINVAL;
  struct l_epoll *e = &le[slot];
  int n = e->n;
  int out = 0;
  int start = (n > 0) ? (e->rot % n) : 0;
  for (int k = 0; k < n && out < maxev; k++) {
    int i = (start + k) % n;
    if (!e->st[i].armed) continue;
    short want = 0;
    if (e->e[i].events & L_EPOLLIN) want |= 0x1;
    if (e->e[i].events & L_EPOLLPRI) want |= 0x2;
    if (e->e[i].events & L_EPOLLOUT) want |= 0x4;
    if (e->e[i].events & L_EPOLLRDHUP) want |= 0x2000;
    uint32_t rx_gen = 0, tx_gen = 0;
    int rv = file_poll_fd_ex(p, e->e[i].fd, want, &rx_gen, &tx_gen);
    if (rv & 0x20) continue;
    uint32_t fire = epoll_et_peek(e->e[i].events, &e->st[i], (uint32_t)rv,
                                  rx_gen, tx_gen);
    if (!fire) continue;
    out_ev[out].events = fire;
    out_ev[out].data = e->e[i].data;
    epoll_et_commit(e->e[i].events, &e->st[i], fire, rx_gen, tx_gen);
    out++;
    e->rot = i + 1;
  }
  return out;
}

void epoll_et_test_suite(void) {
  uart_puts("epoll_et_test_suite:\n");
  uart_puts("  Running test_epoll_et_oneshot_rdhup...\n");
  tests_run++;

  int pid = process_create();
  ASSERT(pid >= 0);
  struct process *cur = process_get_pcb(pid);
  cur->is_kernel_process = 1;
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);

  int ep = file_epoll_create(cur, 0x80000);
  ASSERT(ep >= 0);
  EXPECT_EQ(file_fcntl(cur, ep, K_F_GETFD, 0), K_FD_CLOEXEC);

  /* Error checks: self-add -> -EINVAL; closed fd -> -EBADF. */
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_ADD, ep, L_EPOLLIN, 0), -EINVAL);
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_ADD, 99, L_EPOLLIN, 0), -EBADF);

  /* 1. Pipe EPOLLET: EPOLLOUT non-spinning + EPOLLIN partial-read silence +
   *    new-data re-trigger. */
  int pfd[2];
  EXPECT_EQ(file_pipe(cur, pfd), 0);
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_ADD, pfd[1],
                              L_EPOLLOUT | L_EPOLLET, 101), 0);
  /* Duplicate ADD -> -EEXIST. */
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_ADD, pfd[1],
                              L_EPOLLOUT | L_EPOLLET, 101), -EEXIST);

  struct ut_epoll_ev evs[4];
  /* 1st wait reports initial writable edge; 2nd..10th waits MUST return 0! */
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ(evs[0].events, L_EPOLLOUT);
  EXPECT_EQ((int)evs[0].data, 101);
  for (int spin = 0; spin < 10; spin++) {
    EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 0);
  }
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_DEL, pfd[1], 0, 0), 0);

  /* Watch read end with EPOLLET. */
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_ADD, pfd[0],
                              L_EPOLLIN | L_EPOLLET, 202), 0);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 0);
  EXPECT_EQ(file_write(cur, pfd[1], "01234567", 8, 0), 8);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ(evs[0].events, L_EPOLLIN);
  /* Partial read (4 of 8 bytes): 2nd wait MUST be silent! */
  char rbuf[16];
  EXPECT_EQ(file_read(cur, pfd[0], rbuf, 4, 0), 4);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 0);
  /* New write triggers fresh ET edge even though buffer stayed non-empty! */
  EXPECT_EQ(file_write(cur, pfd[1], "AB", 2, 0), 2);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ(evs[0].events, L_EPOLLIN);
  EXPECT_EQ(file_read(cur, pfd[0], rbuf, 6, 0), 6);

  /* 2. EPOLLONESHOT disarm + EPOLL_CTL_MOD rearm. */
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_MOD, pfd[0],
                              L_EPOLLIN | L_EPOLLONESHOT, 303), 0);
  EXPECT_EQ(file_write(cur, pfd[1], "X", 1, 0), 1);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ((int)evs[0].data, 303);
  /* Disarmed: even with unread data + fresh write, wait MUST return 0! */
  EXPECT_EQ(file_write(cur, pfd[1], "Y", 1, 0), 1);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 0);
  /* Rearm with MOD -> fires once again! */
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_MOD, pfd[0],
                              L_EPOLLIN | L_EPOLLONESHOT, 304), 0);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ((int)evs[0].data, 304);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 0);
  /* Close pfd[0] WITHOUT EPOLL_CTL_DEL: epoll(7) Q6 auto-removal must drop it
   * so ufd[0] reusing the same numeric fd below succeeds (no stale -EEXIST). */
  EXPECT_EQ(file_close(cur, pfd[0]), 0);
  EXPECT_EQ(file_close(cur, pfd[1]), 0);

  /* 3. AF_UNIX EPOLLRDHUP on peer shutdown(SHUT_WR) and close. */
  int ufd[2];
  EXPECT_EQ(file_socketpair(cur, K_AF_UNIX, K_SOCK_STREAM | K_SOCK_NONBLOCK, 0,
                            ufd), 0);
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_ADD, ufd[0],
                              L_EPOLLIN | L_EPOLLRDHUP | L_EPOLLET, 404), 0);
  EXPECT_EQ(file_write(cur, ufd[1], "hi", 2, 0), 2);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ(evs[0].events, L_EPOLLIN); /* no RDHUP yet */
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 0);
  /* Peer calls shutdown(SHUT_WR): triggers EPOLLIN|EPOLLRDHUP (no EPOLLHUP!). */
  EXPECT_EQ(file_shutdown(cur, ufd[1], 1), 0);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ((evs[0].events & (L_EPOLLIN | L_EPOLLRDHUP)),
            (L_EPOLLIN | L_EPOLLRDHUP));
  EXPECT_EQ((evs[0].events & L_EPOLLHUP), 0u);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 0);
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_DEL, ufd[0], 0, 0), 0);
  EXPECT_EQ(file_close(cur, ufd[0]), 0);
  EXPECT_EQ(file_close(cur, ufd[1]), 0);

  /* 4. inotify + EPOLLET integration. */
  (void)vfs_unlink("/tmp/ep_in/f1");
  (void)vfs_unlink("/tmp/ep_in/f2");
  (void)vfs_rmdir("/tmp/ep_in");
  EXPECT_EQ(vfs_mkdir_mode("/tmp/ep_in", 0755), 0);
  int ifd = l_inotify_sys_init1(cur, L_IN_NONBLOCK | L_IN_CLOEXEC);
  ASSERT(ifd >= 0);
  int iwd = l_inotify_sys_add_watch(cur, ifd, "/tmp/ep_in", L_IN_CREATE);
  ASSERT(iwd >= 1);
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_ADD, ifd,
                              L_EPOLLIN | L_EPOLLET, 505), 0);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 0);
  int f1 = file_open(cur, "/tmp/ep_in/f1", 0x40 | 0x2);
  ASSERT(f1 >= 0);
  EXPECT_EQ(file_close(cur, f1), 0);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ((int)evs[0].data, 505);
  /* Without draining inotify, 2nd wait is silent! */
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 0);
  /* Second file creation bumps rx_gen -> fires fresh ET edge! */
  int f2 = file_open(cur, "/tmp/ep_in/f2", 0x40 | 0x2);
  ASSERT(f2 >= 0);
  EXPECT_EQ(file_close(cur, f2), 0);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_DEL, ifd, 0, 0), 0);
  EXPECT_EQ(file_close(cur, ifd), 0);
  EXPECT_EQ(vfs_unlink("/tmp/ep_in/f1"), 0);
  EXPECT_EQ(vfs_unlink("/tmp/ep_in/f2"), 0);
  EXPECT_EQ(vfs_rmdir("/tmp/ep_in"), 0);

  /* 5. eventfd + EPOLLET (non-spin on EPOLLOUT + re-edge on new write). */
  int efd = file_eventfd_create(cur, 0, 0x800);
  ASSERT(efd >= 0);
  EXPECT_EQ(lt_epoll_ctl_core(cur, ep, L_EPOLL_ADD, efd,
                              L_EPOLLIN | L_EPOLLOUT | L_EPOLLET, 606), 0);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ(evs[0].events, L_EPOLLOUT);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 0);
  uint64_t one = 1;
  EXPECT_EQ(file_write(cur, efd, &one, 8, 0), 8);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ(evs[0].events, (L_EPOLLIN | L_EPOLLOUT));
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 0);
  EXPECT_EQ(file_write(cur, efd, &one, 8, 0), 8);
  EXPECT_EQ(lt_epoll_poll_kern(cur, ep, evs, 4), 1);
  EXPECT_EQ(file_close(cur, efd), 0);

  EXPECT_EQ(file_close(cur, ep), 0);
  set_current_process_pid(0, old_pid);
  process_kill(pid);
}
#endif /* KERNEL_MODE_UNIT_TEST */
