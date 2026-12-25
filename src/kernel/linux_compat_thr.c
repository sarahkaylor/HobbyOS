/*
 * src/kernel/linux_compat_thr.c — Linux-ABI threads, futex and signal frames.
 *
 * WHY A SEPARATE TABLE
 * --------------------
 * Everything in this file is about the ONE thing the compat track could not
 * do before M2: a Linux program with more than one thread of control.  The
 * measured target makes 1,095,446 futex calls in 150 s (69 % of all syscalls,
 * 97 % of syscall time) and runs 106 threads at the menu, so:
 *
 *   - clone(56) must produce a real thread: same address space, copied trap
 *     frame, rax=0, rsp=child_stack, its own FS base.  The native
 *     process_clone() already does exactly that; this file validates the
 *     Linux flag word and refuses what the kernel cannot express.
 *   - futex(202) must be a wait QUEUE keyed by (address space, uaddr), not a
 *     scan of the process table per wake and never a tick poll.
 *   - a fault (SIGSEGV/SIGBUS/SIGILL/SIGFPE) must reach the faulting
 *     THREAD's handler through a real x86-64 rt_sigframe, because glibc's
 *     restorer is `mov $15,%rax; syscall` and the handler reads a Linux
 *     ucontext_t -- the native HOS3 frame is a different ABI.
 *
 * The native dispatch is untouched: this is a l_sysent table like every other
 * compat subsystem, plus four weak hooks that only run for
 * PROC_FLAG_LINUX_ABI processes (process.c asks for them).
 *
 * Concurrency contract: every waiter is a PCB parked in PROC_STATE_FUTEX with
 * p->futex_uaddr set.  That is the same state the native futex uses, which is
 * deliberate -- clear_child_tid wakeups, the tick timeout path in
 * process_check_sleeping() and this queue all agree without a second state
 * machine.  The queue below is an INDEX (so a wake touches only the waiters of
 * one word, and only those whose bitset matches); the authoritative parked
 * state stays in the PCB.
 */
#include "linux_compat.h"

#include <stdint.h>

#include "arch/cpu.h"
#include "arch/trap.h"
#include "errno.h"
#include "futex_trace.h"
#include "sig_trace.h"
#include "kline.h"
#include "linux_sigframe.h"
#include "linux_ia32.h"
#include "linux_syscall.h"
#include "lock.h"
#include "process.h"
#include "ntsync.h" /* C2-ntsync: ntsync_thread_waiting */
#include "timer.h"
#include "vm.h"
#include "linux_compat_ns.h"
#include "linux_compat_seccomp.h"

/*
 * This translation unit is the x86-64 Linux ABI: rt_sigframe layout, MSR/CR2
 * asm and the x86 trap_frame members it reads exist only on that port.  The
 * aarch64 kernel still compiles the file because src/kernel/*.c is one glob;
 * the two weak hooks shared code calls are defined at the bottom instead.
 */
#if defined(__x86_64__)

/* Boot-anchored CLOCK_REALTIME (src/kernel/time.c): the futex timeout
   conversion needs the SAME clock the caller used, and for a realtime
   FUTEX_WAIT_BITSET that is this one, not timer_get_ms(). */
extern uint64_t hb_clock_realtime_ms(void);

/* ---- futex constants (Linux uapi) -------------------------------------- */

#define L_FUTEX_WAIT 0
#define L_FUTEX_WAKE 1
#define L_FUTEX_REQUEUE 3
#define L_FUTEX_CMP_REQUEUE 4
#define L_FUTEX_WAKE_OP 5
#define L_FUTEX_LOCK_PI 6
#define L_FUTEX_UNLOCK_PI 7
#define L_FUTEX_TRYLOCK_PI 8
#define L_FUTEX_WAIT_BITSET 9
#define L_FUTEX_WAKE_BITSET 10
#define L_FUTEX_WAIT_REQUEUE_PI 11
#define L_FUTEX_CMP_REQUEUE_PI 12
#define L_FUTEX_PRIVATE_FLAG 128
#define L_FUTEX_CLOCK_REALTIME 256
#define L_FUTEX_CMD_MASK (~(L_FUTEX_PRIVATE_FLAG | L_FUTEX_CLOCK_REALTIME))
#define L_FUTEX_BITSET_MATCH_ANY 0xffffffffu

/* Futex word bits (Linux: the low 30 bits are the owner TID). */
#define L_FUTEX_TID_MASK 0x3fffffffu
#define L_FUTEX_WAITERS 0x80000000u
#define L_FUTEX_OWNER_DIED 0x40000000u

#define L_ROBUST_LIST_LIMIT 2048

/* Linux x86-64 value; src/include/errno.h carries no EDEADLK (nothing else
   needs it), and a PI self-lock is the first caller. */
#ifndef EDEADLK
#define EDEADLK 35
#endif

/* Defined with the futex handler below; the PI helpers above it read the
   caller's word through this. */
static int l_futex_word(struct process *p, uint64_t uaddr, uint32_t *out);

/* Per-thread compat signal mask (owned by linux_compat_proc.c).  Declared
   here as well because the park-interrupt hook and the deliverable check
   below use it before the frame engine's own declaration. */
extern uint64_t linux_compat_sigmask_get(struct process *p);
extern void linux_compat_sigmask_set(struct process *p, uint64_t mask);

/* Sentinel: l_futex_lock_pi() parked the caller (it resumes in userspace with
   rax = 0 when the lock is handed over), so the switch must not write rax. */
#define L_PI_PARKED 1

/* l_pi_acquire_word(): contended, the caller must park.  Distinct from the
   syscall-level L_PI_PARKED. */
#define L_PI_NEED_WAIT 2

/* ---- per-thread compat state -------------------------------------------
 *
 * Keyed by pid (a Linux thread IS a pid here), so no process.h change is
 * needed.  Slots are allocated lazily by the first call that needs one and
 * released by linux_compat_thread_exit().
 *
 * THE WAIT QUEUE IS THIS TABLE, NOT A HASH CHAIN.  With MAX_PROCESSES == 192
 * a wake costs at most 192 comparisons of (as, uaddr) -- a few hundred ns --
 * while a bucket index over the same slots has to keep a chain consistent
 * across enqueue/dequeue/requeue/timeout/exit.  The first cut did that and the
 * chain went stale (measured: a wake found 0 waiters while a thread was parked
 * on the exact word, i.e. a lost wakeup).  The table cannot go stale: the only
 * queue state is (as, uaddr, bitset) on the slot and futex_uaddr on the PCB,
 * and every match re-validates both against the PCB state under proc_lock.
 * L12 raised the table from 64 to MAX_PROCESSES when the PCB table grew; the
 * scan is still O(MAX_PROCESSES) with no allocation and no chain.
 */
struct l_thr_slot {
  int used;
  struct process *owner;    /* == &proc_table[pid]; identity check */
  struct addr_space *as;    /* futex key half 1 */
  uint64_t uaddr;           /* futex key half 2 (0 when not queued) */
  uint32_t bitset;          /* FUTEX_WAIT_BITSET mask */
  uint64_t robust_head;     /* set_robust_list(head, 24) */
  uint8_t robust32;         /* head is a 32-bit robust_list_head (ia32, 12 B) */
  uint32_t pi;              /* queued as a PI (LOCK_PI) waiter: hand off */
  uint32_t waits;           /* diagnostics: parks / wakes */
  uint32_t wakes;
  uint32_t park_seq;        /* L87: [CWV] sequence of the last park */
  uint16_t fx_b;            /* C1-k7: l_fx_cnt & l_fx_head bucket index */
  uint8_t fx_on;            /*        ... 1 while counted & linked in bucket */
  int16_t fx_prev;          /* intrusive FIFO prev slot in bucket (0 = head) */
  int16_t fx_next;          /* intrusive FIFO next slot in bucket (0 = tail) */
};

static struct l_thr_slot l_thr[MAX_PROCESSES];

/* ---- C1-k7 (docs/cp-k7.md §5): the no-waiter FUTEX_WAKE fast path ------
 *
 * A FUTEX_WAKE took proc_lock and scanned all MAX_PROCESSES slots even when
 * nobody waits on the word -- or when 1-2 waiters exist.  l_fx_cnt[b] counts
 * the slots whose queue key (as, uaddr) hashes to bucket b, plus WAITs between
 * their pre-count and the park.  l_fx_head[b]/l_fx_tail[b] maintain an
 * intrusive FIFO doubly-linked list of every queued slot in bucket b (under
 * proc_lock), so WAKE / REQUEUE / PI handoff walk only the waiters in bucket b
 * instead of scanning all 2,048 slots under IRQ-off proc_lock.  Every write of
 * a slot's uaddr goes through l_fx_key_set (called with proc_lock held). */
#define L_FX_BUCKETS 256
static uint64_t l_fx_fast_wakes; /* diagnostics: WAKEs answered by the fast path */
static volatile uint32_t l_fx_cnt[L_FX_BUCKETS] __attribute__((aligned(64)));
static int16_t l_fx_head[L_FX_BUCKETS];
static int16_t l_fx_tail[L_FX_BUCKETS];
static inline uint32_t l_fx_hash(struct addr_space *as, uint64_t uaddr) {
  uint64_t h = (uaddr >> 2) ^ ((uint64_t)(uintptr_t)as >> 4);
  h *= 0x9E3779B97F4A7C15ULL;
  return (uint32_t)(h >> 56); /* 0..255 */
}
static void l_fx_key_set(struct l_thr_slot *sl, struct addr_space *as, uint64_t uaddr) {
  int16_t idx = (int16_t)(sl - l_thr);
  if (sl->fx_on) {
    uint16_t ob = sl->fx_b;
    int16_t pr = sl->fx_prev;
    int16_t nx = sl->fx_next;
    if (pr > 0) l_thr[pr].fx_next = nx;
    else l_fx_head[ob] = nx;
    if (nx > 0) l_thr[nx].fx_prev = pr;
    else l_fx_tail[ob] = pr;
    sl->fx_prev = 0;
    sl->fx_next = 0;
    __atomic_sub_fetch(&l_fx_cnt[ob], 1u, __ATOMIC_SEQ_CST);
    sl->fx_on = 0;
  }
  sl->as = as;
  sl->uaddr = uaddr;
  if (uaddr && idx > 0 && idx < MAX_PROCESSES) {
    uint16_t nb = (uint16_t)l_fx_hash(as, uaddr);
    sl->fx_b = nb;
    int16_t old_tail = l_fx_tail[nb];
    sl->fx_prev = old_tail;
    sl->fx_next = 0;
    if (old_tail > 0) l_thr[old_tail].fx_next = idx;
    else l_fx_head[nb] = idx;
    l_fx_tail[nb] = idx;
    __atomic_add_fetch(&l_fx_cnt[nb], 1u, __ATOMIC_SEQ_CST);
    sl->fx_on = 1;
  }
}

/* Called by process_expire_slot_locked() under proc_lock when a FUTEX waiter
 * times out so l_fx_cnt[b] and l_fx_head[b] stay clean immediately (keeping
 * future uncontended FUTEX_WAKE calls on the lock-free fast path). */
void linux_compat_futex_timeout_locked(int pid);
void linux_compat_futex_timeout_locked(int pid) {
  if (pid <= 0 || pid >= MAX_PROCESSES) return;
  struct l_thr_slot *s = &l_thr[pid];
  if (s->fx_on) {
    l_fx_key_set(s, s->as, 0);
    s->pi = 0;
  }
}

static int l_thr_slot_of(struct process *p, int create) {
  if (!p || p->pid <= 0 || p->pid >= MAX_PROCESSES)
    return -1;
  int i = p->pid;
  struct l_thr_slot *s = &l_thr[i];
  if (!s->used) {
    if (!create)
      return -1;
    if (s->fx_on) {
      uint64_t f = spinlock_acquire_irqsave(&proc_lock);
      l_fx_key_set(s, 0, 0);
      spinlock_release_irqrestore(&proc_lock, f);
    } else {
      s->as = 0;
      s->uaddr = 0;
      s->fx_prev = 0;
      s->fx_next = 0;
    }
    s->owner = p;
    s->bitset = 0;
    s->robust_head = 0;
    s->robust32 = 0;
    s->pi = 0;
    s->waits = 0;
    s->wakes = 0;
    __atomic_store_n(&s->used, 1, __ATOMIC_RELEASE);
  }
  return i;
}

/* C1-thr: a pid slot starts clean.  l_thr[] is pid-indexed and only
   linux_compat_thread_exit() used to drop its state, so a pid whose last
   occupant died WITHOUT that path (SIGKILL / group teardown, exit_group's
   siblings, exec's terminated siblings) handed its robust_head -- and owner,
   as, uaddr, pi -- to the next thread or process that got the pid: measured,
   linux_probe_thr R3 (both reused pids reported the dead process's head).
   Linux gives every clone child a NULL robust list, and C2-exec's execve
   walks the list of a vfork child that still runs in its PARENT's memory, so
   a stale head would mark OWNER_DIED in the parent.  process.c calls this
   whenever a slot is handed to a new process (create, fork, vfork) or
   thread (clone), before it can run.  Takes proc_lock (the wake/PI scans
   read the table under it); the caller must not hold it. */
void linux_compat_thr_slot_reset(struct process *p);
void linux_compat_thr_slot_reset(struct process *p) {
  if (!p || p->pid <= 0 || p->pid >= MAX_PROCESSES)
    return;
  uint64_t f = spinlock_acquire_irqsave(&proc_lock);
  struct l_thr_slot *s = &l_thr[p->pid];
  s->used = 0;
  s->owner = 0;
  l_fx_key_set(s, 0, 0);
  s->bitset = 0;
  s->robust_head = 0;
  s->robust32 = 0;
  s->pi = 0;
  s->waits = 0;
  s->wakes = 0;
  s->park_seq = 0;
  spinlock_release_irqrestore(&proc_lock, f);
}

/* Is slot `i` parked on (as,uaddr) right now?  Caller holds proc_lock. */
static int l_futex_queued_locked(int i, struct addr_space *as,
                                 uint64_t uaddr) {
  struct l_thr_slot *s = &l_thr[i];
  struct process *p = s->owner;
  return s->used && p && s->uaddr == uaddr && s->as == as &&
         p->state == PROC_STATE_FUTEX && p->futex_uaddr == uaddr;
}

/* ---- [FUTEX] trace (contract: src/include/futex_trace.h) ---------------
 *
 * The recorder is deliberately boring: claim an index, copy the event, and
 * print only the first FUTEX_TRACE_OPS rows.  The interesting output is
 * futex_trace_dump_locked(), which the idle-loop hang report calls: it prints
 * every slot still queued and the last FUTEX_TRACE_RING operations, so the
 * order "main waits on X ... then nothing ever wakes X" is a row, not a
 * theory.
 */

static struct futex_ev l_futex_ring[FUTEX_TRACE_RING];
static unsigned l_futex_ring_at; /* total operations recorded this boot */
#if FUTEX_TRACE_OPS > 0
static unsigned l_futex_printed; /* operations printed to the console */
#endif

static const char *l_futex_opname(int op) {
  switch (op) {
  case FTR_WAIT: return "WAIT";
  case FTR_WAKE: return "WAKE";
  case FTR_REQUEUE: return "REQUEUE";
  case FTR_TIMEOUT: return "TIMEOUT";
  case FTR_SIGNAL: return "SIGNAL";
  case FTR_EXIT: return "EXIT";
  case FTR_WAITBITSET: return "WAITBS";
  default: return "?";
  }
}

/* One bounded record, one uart_puts: see kline.h for why this is not a
   sequence of print_int calls. */
static void l_futex_emit(const struct futex_ev *ev, int idx, char tag) {
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[FUTEX] ");
  if (tag) {
    kl_c(&kl, tag);
    kl_c(&kl, '#');
    kl_i(&kl, idx);
    kl_c(&kl, ' ');
  }
  kl_s(&kl, l_futex_opname(ev->op));
  kl_s(&kl, " pid=");
  kl_i(&kl, ev->pid);
  kl_s(&kl, " as=");
  kl_hex(&kl, (unsigned long)ev->as);
  kl_s(&kl, " key=");
  kl_hex(&kl, (unsigned long)ev->uaddr);
  kl_s(&kl, " rip=");
  kl_hex(&kl, (unsigned long)ev->rip);
  switch (ev->op) {
  case FTR_WAIT:
  case FTR_WAITBITSET:
    kl_s(&kl, " val=");
    kl_hex(&kl, ev->val);
    kl_s(&kl, " bitset=");
    kl_hex(&kl, ev->bitset);
    kl_s(&kl, " to=");
    kl_i(&kl, (long)ev->timeout_ms);
    kl_s(&kl, " res=");
    kl_i(&kl, ev->res);
    if (ev->pend) {
      kl_s(&kl, " pend=");
      kl_hex(&kl, (unsigned long)ev->pend);
    }
    break;
  case FTR_WAKE:
  case FTR_REQUEUE:
    kl_s(&kl, " n=");
    kl_i(&kl, (long)ev->val);
    kl_s(&kl, " bitset=");
    kl_hex(&kl, ev->bitset);
    kl_s(&kl, " woke=");
    kl_i(&kl, ev->woke);
    if (ev->op == FTR_REQUEUE) {
      kl_s(&kl, " moved=");
      kl_i(&kl, ev->res);
      kl_s(&kl, " key2=");
      kl_hex(&kl, (unsigned long)ev->uaddr2);
    }
    kl_s(&kl, " of=");
    if (ev->nwoke == 0) {
      kl_s(&kl, "none");
    } else {
      for (int i = 0; i < ev->nwoke; i++) {
        if (i) kl_c(&kl, ',');
        kl_i(&kl, ev->woke_pids[i]);
      }
      if (ev->woke > ev->nwoke) kl_s(&kl, ",...");
    }
    break;
  default:
    break;
  }
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

/* ---- L76: the handshake's RATE and its key mix, once per window --------
 *
 * The L72 live-proof problem: the ring proves the *shape* of a round but says
 * nothing about how the rate moves over 20 minutes, and a run that ends with
 * the same six ops proves nothing about whether the loop is one round per
 * frame or 20.  This table counts WAIT/WAKE per key and prints one row per
 * window, so "the handshake drains" is a row (`WAIT` only, every `WAKE`
 * finding a waiter) and its rate is a number, not an inference from a ring.
 *
 * Cost: one 16-entry linear scan per futex op and one console row per 2048
 * ops (~18 s at 112 ops/s).  No lock of its own; a torn read prints a wrong
 * count, never a wrong key.
 */
#define L76_KEYS 16
struct l76_keyc {
  uint64_t key;
  unsigned waits, wakes;
};
static struct l76_keyc l76_keyc[L76_KEYS];
static unsigned l76_win_ops, l76_win_ms;

extern void rw_gdc_dump(void); /* fs.c: per-directory getdents census */
extern void rw_rdf_dump(void); /* fs.c: per-file NFS read census */

static void l76_keyc_note(const struct futex_ev *ev) {
  int is_wait = (ev->op == FTR_WAIT || ev->op == FTR_WAITBITSET);
  int is_wake = (ev->op == FTR_WAKE || ev->op == FTR_REQUEUE);
  if (!is_wait && !is_wake)
    return;
  int slot = -1;
  for (int i = 0; i < L76_KEYS; i++) {
    if (l76_keyc[i].key == ev->uaddr) {
      slot = i;
      break;
    }
    if (slot < 0 && l76_keyc[i].key == 0)
      slot = i;
  }
  if (slot < 0)
    return;
  if (l76_keyc[slot].key != ev->uaddr)
    l76_keyc[slot].key = ev->uaddr;
  if (is_wait)
    l76_keyc[slot].waits++;
  else
    l76_keyc[slot].wakes++;
}

static void l76_rate_row(unsigned total) {
  int now = (int)timer_get_ms();
  if (!l76_win_ms) { /* first row: start the window, print nothing */
    l76_win_ms = now;
    l76_win_ops = total;
    return;
  }
  unsigned d = total - l76_win_ops;
  l76_win_ops = total;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[FUTR] t=");
  kl_i(&kl, now / 1000);
  kl_s(&kl, "s ops=");
  kl_i(&kl, (long)total);
  kl_s(&kl, " d=");
  kl_i(&kl, (long)d);
  kl_s(&kl, " rate=");
  int dt = now - l76_win_ms;
  if (dt < 1) dt = 1;
  l76_win_ms = now;
  kl_i(&kl, (long)((d * 1000ull) / (unsigned long long)dt));
  kl_s(&kl, "/s dt=");
  kl_i(&kl, (long)dt);
  kl_s(&kl, "ms keys=");
  int printed = 0;
  for (int i = 0; i < L76_KEYS && printed < 3; i++) {
    if (!l76_keyc[i].key)
      continue;
    if (l76_keyc[i].waits < 4 && l76_keyc[i].wakes < 4) {
      l76_keyc[i].waits = l76_keyc[i].wakes = 0;
      l76_keyc[i].key = 0;
      continue;
    }
    if (printed)
      kl_c(&kl, ',');
    printed++;
    kl_hex(&kl, (unsigned long)l76_keyc[i].key);
    kl_c(&kl, ':');
    kl_i(&kl, (long)l76_keyc[i].waits);
    kl_c(&kl, 'w');
    kl_i(&kl, (long)l76_keyc[i].wakes);
    kl_c(&kl, 'k');
    l76_keyc[i].waits = l76_keyc[i].wakes = 0;
  }
  if (!printed)
    kl_s(&kl, "none");
  kl_c(&kl, '\n');
  kl_emit(&kl);
  /* The heavy tables (per-directory, per-file, cache counters) are 10-40 rows
     each.  They are printed from the futex path, where a caller may hold
     proc_lock, so they get one window in six (~2 min) instead of every row:
     enough to see the plateau, not enough to turn the console into a lock
     held open across dozens of UART writes. */
  static unsigned l76_heavy;
  if ((++l76_heavy % 6) == 0) {
    rw_gdc_dump();
    rw_rdf_dump();
  }
}

void futex_trace_note(struct futex_ev *ev) {
  if (!ev)
    return;
  ev->ms = timer_get_ms();
  unsigned at = __atomic_fetch_add(&l_futex_ring_at, 1u, __ATOMIC_RELAXED);
  l_futex_ring[at % FUTEX_TRACE_RING] = *ev;
#if FUTEX_TRACE_OPS > 0
  /* C1-k7: look before the atomic (a shared line every futex op wrote) */
  if (__atomic_load_n(&l_futex_printed, __ATOMIC_RELAXED) < FUTEX_TRACE_OPS) {
    unsigned pr = __atomic_fetch_add(&l_futex_printed, 1u, __ATOMIC_RELAXED);
    if (pr < FUTEX_TRACE_OPS)
      l_futex_emit(ev, (int)at, '#');
  }
#endif
  l76_keyc_note(ev);
  /* Every 2048 ops, and never twice inside 20 s (a burst must not flood the
     console that also carries the loader rows). */
  if ((at & 2047u) == 2047u) {
    int now = (int)timer_get_ms();
    static int l76_last_ms;
    if (now - l76_last_ms >= 20000) {
      l76_last_ms = now;
      l76_rate_row(at + 1);
    }
  }
}

/* Why a wake that found nobody is still suspicious: a thread parked on the
   SAME word, whose wake failed for a reason the key alone does not show.  A
   wake on a different uaddr is ordinary (two groups, two words); a wake on the
   same uaddr with a disjoint bitset, or a different address space, is the
   lost-wakeup shape.  Printed only when it is true. */
static void l_futex_near_miss(const struct futex_ev *w) {
  int reported = 0;
  for (int i = 1; i < MAX_PROCESSES && reported < 4; i++) {
    struct l_thr_slot *s = &l_thr[i];
    if (!s->used || !s->owner)
      continue;
    struct process *p = s->owner;
    if (p->state != PROC_STATE_FUTEX)
      continue;
    /* L54: a condvar's two group words are 4 bytes apart.  An exact-key match
       is the classic near miss; a d of +-4 is the shape where the waiter and
       the waker disagree about which group of the SAME condvar is being
       signalled.  Both are worth a row; anything beyond 0x40 is another
       object. */
    long d = (long)(s->uaddr - w->uaddr);
    if (!s->uaddr || d < -0x40 || d > 0x40)
      continue;
    const char *why;
    if ((uint64_t)(uintptr_t)s->as != w->as)
      why = "different-address-space";
    else if (d != 0)
      why = "key-offset";
    else if ((s->bitset & w->bitset) == 0)
      why = "disjoint-bitset";
    else
      why = "queued-but-not-woken";
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[FUTEX] near-miss slot=");
    kl_i(&kl, i);
    kl_s(&kl, " pid=");
    kl_i(&kl, p->pid);
    kl_s(&kl, " key=");
    kl_hex(&kl, (unsigned long)s->uaddr);
    kl_s(&kl, " wkey=");
    kl_hex(&kl, (unsigned long)w->uaddr);
    kl_s(&kl, " d=");
    kl_i(&kl, d);
    kl_s(&kl, " wait_bitset=");
    kl_hex(&kl, s->bitset);
    kl_s(&kl, " wake_bitset=");
    kl_hex(&kl, w->bitset);
    kl_s(&kl, " reason=");
    kl_s(&kl, why);
    kl_s(&kl, " ");
    kl_s(&kl, p->name);
    kl_c(&kl, '\n');
    kl_emit(&kl);
    reported++;
  }
}

#ifdef RW_CWV
void cwv_dump_locked(void); /* defined below; called at the end of the dump */
#endif

void futex_trace_dump_locked(void) {
  int used = 0, queued = 0;
  for (int i = 1; i < MAX_PROCESSES; i++) {
    if (!l_thr[i].used)
      continue;
    used++;
    if (l_thr[i].uaddr && l_thr[i].owner &&
        l_thr[i].owner->state == PROC_STATE_FUTEX)
      queued++;
  }
  {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[FUTEX] queue: used=");
    kl_i(&kl, used);
    kl_s(&kl, " parked=");
    kl_i(&kl, queued);
    kl_s(&kl, " ops=");
    kl_i(&kl, (long)l_futex_ring_at);
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct l_thr_slot *s = &l_thr[i];
    if (!s->used || !s->owner)
      continue;
    struct process *p = s->owner;
    if (p->state != PROC_STATE_FUTEX && s->uaddr == 0)
      continue; /* idle slot: the [IDLESTUCK] rows already name it */
    /* One map per process is enough to attribute every key and stack word:
       kind 1=IMG 2=HEAP 3=ANON 4=SHARED 5=STACK 6=FB 7=LIB, so a key in a LIB
       region is a DSO global and one in HEAP is a malloc'd object.  Printed
       once per process (the `maps` flag below), at most 28 regions. */
    static int maps_done_for_pid;
    if (maps_done_for_pid != p->pid && p->as) {
      maps_done_for_pid = p->pid;
      struct kline km;
      kl_init(&km);
      kl_s(&km, "[FUTEX] maps pid=");
      kl_i(&km, p->pid);
      kl_s(&km, " n=");
      kl_i(&km, p->as->nr);
      kl_c(&km, '\n');
      kl_emit(&km);
      for (int r = 0; r < p->as->nr && r < 60; r++) {
        struct vm_region *rg = &p->as->regions[r];
        struct kline kr;
        kl_init(&kr);
        kl_s(&kr, "[FUTEX] map base=");
        kl_hex(&kr, (unsigned long)rg->base);
        kl_s(&kr, " len=");
        kl_hex(&kr, (unsigned long)rg->len);
        kl_s(&kr, " kind=");
        kl_i(&kr, rg->kind);
        kl_s(&kr, " prot=");
        kl_i(&kr, rg->prot);
        kl_c(&kr, '\n');
        kl_emit(&kr);
      }
    }
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[FUTEX] q slot=");
    kl_i(&kl, i);
    kl_s(&kl, " pid=");
    kl_i(&kl, p->pid);
    kl_s(&kl, " st=");
    kl_i(&kl, p->state);
    kl_s(&kl, " as=");
    kl_hex(&kl, (unsigned long)(uintptr_t)s->as);
    kl_s(&kl, " key=");
    kl_hex(&kl, (unsigned long)s->uaddr);
    kl_s(&kl, " bitset=");
    kl_hex(&kl, s->bitset);
    kl_s(&kl, " waits=");
    kl_i(&kl, (long)s->waits);
    kl_s(&kl, " wakes=");
    kl_i(&kl, (long)s->wakes);
    kl_s(&kl, " sigp=");
    kl_hex(&kl, (unsigned long)p->sig_pending);
    {
      struct process *g = process_group(p);
      kl_s(&kl, "/");
      kl_hex(&kl, (unsigned long)(g ? g->sig_pending : 0));
    }
    /* L41: the thread's SIGNAL MASK.  Boehm's stop-the-world signals every
       thread with SIGPWR and waits for its ack; a thread that parked with
       SIGPWR blocked never runs the handler, so GC_suspend_thread's
       sem_wait(&GC_suspend_ack_sem) never returns.  The mask is the only
       field that distinguishes that thread from an identical parked one. */
    {
      extern uint64_t linux_compat_sigmask_get(struct process *);
      kl_s(&kl, " mask=");
      kl_hex(&kl, (unsigned long)linux_compat_sigmask_get(p));
    }
    /* L41: the last syscall this thread ENTERED, from the dispatcher.  A park
       row without it cannot distinguish "waiting in futex" from "the last
       thing it did was write and the park is a different thread's". */
    kl_s(&kl, " sc=");
    kl_i(&kl, (long)p->last_syscall);
    /* L42: IF this key is a Mono/W32 wait-handle condvar (mutex at key-0x28,
       cond at key, signal word at key-0x2C -- measured layout of
       mono_w32handle_set), print the signal word.  status=1 with the waiter
       still parked is a LOST WAKE (the setter stored it and broadcast into the
       void); status=0 is "the setter never ran".  Garbage on a non-handle
       key, so only decode it when it is a small 0/1 value. */
    {
      uint32_t hs = 0xDEADBEEF;
      if (s->uaddr >= 0x40 &&
          l_copy_from_user(p, &hs, s->uaddr - 0x2C, 4) == 0 &&
          hs <= 1) {
        kl_s(&kl, " hs=");
        kl_i(&kl, (long)hs);
      }
    }
    kl_s(&kl, " ");
    kl_s(&kl, p->name);
    kl_c(&kl, '\n');
    kl_emit(&kl);
    /* M6/L72: WHICH REGION OWNS THE KEY?  The map list above is cut at 60
       regions and starts at the lowest base, so a key in the mmap arena
       (0x1100000000, 0x1130000000, ...) never got a row and the park's three
       keys could not be classified.  One row per queued key resolves the key
       itself: kind 3=ANON at offset 0x300 is a thread-control block, kind 5
       near a stack top is a stack local, kind 7 is a DSO global, kind 2 a
       malloc'd object.  Bounded, because a 25-thread park is the normal case. */
    if (p->as) {
      struct vm_region *kr = vm_region_find(p->as, s->uaddr);
      if (kr) {
        struct kline kg;
        kl_init(&kg);
        kl_s(&kg, "[FUTEX] rgn pid=");
        kl_i(&kg, p->pid);
        kl_s(&kg, " key=");
        kl_hex(&kg, (unsigned long)s->uaddr);
        kl_s(&kg, " base=");
        kl_hex(&kg, (unsigned long)kr->base);
        kl_s(&kg, " off=");
        kl_hex(&kg, (unsigned long)(s->uaddr - kr->base));
        kl_s(&kg, " len=");
        kl_hex(&kg, (unsigned long)kr->len);
        kl_s(&kg, " kind=");
        kl_i(&kg, kr->kind);
        kl_s(&kg, " prot=");
        kl_i(&kg, kr->prot);
        kl_c(&kg, '\n');
        kl_emit(&kg);
      }
    }

    /* L54: decode the MonoW32Handle the key belongs to.
     *
     * glibc 2.31's pthread_cond_wait waits on `cond + 0x28 + 4*g`
     * (libpthread f1f5 `lea 0x28(%rbp,%r9,1),%r15`, then futex with rdi=r15),
     * and Mono's MonoW32Handle places the cond at handle+0x38
     * (libmonobdwgc 0x20dec8 `lea 0x38(%rbp),%rdi; add $0x10,%rbp`).  A key
     * from a w32handle event therefore has
     *
     *     handle = key - 0x60 - 4*g
     *
     * and the header must read {int type; u32 ref; int signalled; int in_use}.
     * Printing the HEADER is the identity the earlier key-0x38 word salad
     * could not give: `sig=1` on the real handle means the pulse set exactly
     * the event this thread is parked on.
     */
    if (s->uaddr >= 0x70 && p->as) {
      struct kline kh;
      kl_init(&kh);
      kl_s(&kh, "[FUTEX] h pid=");
      kl_i(&kh, p->pid);
      kl_s(&kh, " key=");
      kl_hex(&kh, (unsigned long)s->uaddr);
      for (int g = 0; g < 2; g++) {
        uint64_t h = s->uaddr - 0x60 - 4 * g;
        if (h & 7)
          continue;
        int32_t type = -1, sig = -1, inuse = -1;
        uint32_t ref = 0;
        int ok = 0;
        if (l_copy_from_user(p, &type, h, 4) == 0 &&
            l_copy_from_user(p, &ref, h + 4, 4) == 0 &&
            l_copy_from_user(p, &sig, h + 8, 4) == 0 &&
            l_copy_from_user(p, &inuse, h + 12, 4) == 0)
          ok = (type >= 1 && type <= 16 && ref > 0 && ref <= 0x100000 &&
                (sig == 0 || sig == 1) && (inuse == 0 || inuse == 1));
        kl_s(&kh, g ? " h1=0x" : " h0=0x");
        kl_hex(&kh, (unsigned long)h);
        kl_s(&kh, " ok=");
        kl_i(&kh, ok);
        kl_s(&kh, " type=");
        kl_i(&kh, type);
        kl_s(&kh, " ref=");
        kl_i(&kh, (long)ref);
        kl_s(&kh, " sig=");
        kl_i(&kh, sig);
        kl_s(&kh, " in_use=");
        kl_i(&kh, inuse);
      }
      kl_c(&kh, '\n');
      kl_emit(&kh);
      /* Raw header + the cond itself, starting at the handle the first
         candidate names.  A w32handle event's cond state (wseq/wrefs/gsig)
         then sits in the same row as its signalled flag. */
      {
        struct kline kr;
        kl_init(&kr);
        kl_s(&kr, "[FUTEX] hr pid=");
        kl_i(&kr, p->pid);
        kl_s(&kr, " at=0x");
        kl_hex(&kr, (unsigned long)(s->uaddr - 0x60));
        for (int w = 0; w < 14; w++) {
          uint64_t v = 0;
          if (l_copy_from_user(p, &v, s->uaddr - 0x60 + (uint64_t)w * 8, 8) != 0)
            break;
          kl_s(&kr, " ");
          kl_hex(&kr, (unsigned long)v);
        }
        kl_c(&kr, '\n');
        kl_emit(&kr);
      }
    }
    /* L42: the syscall path that led to the park.  Printed for the three
       threads of the Unity load pipeline (main, AsyncRead, PreloadManager);
       the numbers are Linux x86-64, converted offline. */
    if (p->pid == 4 || p->pid == 25 || p->pid == 27) {
      struct kline ks;
      kl_init(&ks);
      kl_s(&ks, "[FUTEX] sc pid=");
      kl_i(&ks, p->pid);
      kl_s(&ks, " n=");
      kl_i(&ks, p->sys_ring_at);
      for (int w = 0; w < 32; w++) {
        int idx = (p->sys_ring_at - 32 + w) & 31;
        kl_s(&ks, " ");
        kl_i(&ks, p->sys_ring[idx]);
      }
      kl_c(&ks, '\n');
      kl_emit(&ks);
    }
    /* The user stack is the only place that still knows WHO this thread is
       waiting for: glibc enters every futex through syscall(), so the saved
       rip says nothing (it is the same libc stub in every row).  The return
       address at [rsp] and the frames above it are the callers -- with these
       six words an offline reader can symbolise the Unity/libc function this
       thread is parked in.  p->context[33] is the user RSP saved by
       save_context(). */
    {
      struct kline kl2;
      kl_init(&kl2);
      kl_s(&kl2, "[FUTEX] st pid=");
      kl_i(&kl2, p->pid);
      kl_s(&kl2, " sp=");
      kl_hex(&kl2, (unsigned long)p->context[33]);
      for (int w = 0; w < 6; w++) {
        uint64_t v = 0;
        if (l_copy_from_user(p, &v, p->context[33] + (uint64_t)w * 8, 8) != 0)
          v = 0xDEAD;
        kl_s(&kl2, " ");
        kl_hex(&kl2, (unsigned long)v);
      }
      /* The current word itself: a mutex still reads 2 (locked+waiters) long
         after the park, and a condvar reads 0.  The value is what separates
         "the lock was never released" from "the lock was released but the
         wake was lost".  The region says whether the key is a DSO global, a
         heap object or a thread stack -- the three look identical in hex. */
      {
        uint32_t nowv = 0xFFFFFFFFu;
        if (l_copy_from_user(p, &nowv, s->uaddr, 4) != 0)
          nowv = 0xFFFFFFFFu;
        kl_s(&kl2, " word=");
        kl_hex(&kl2, nowv);
      }
      kl_c(&kl2, '\n');
      kl_emit(&kl2);
      /* L41: glibc's pthread_cond_wait builds its frame with six pushes plus
         `sub $0x98`, so the RETURN ADDRESS INTO ITS CALLER sits at
         rsp + 0xC8 (0x30 + 0x98) -- no frame pointer needed, and no guessing
         from stale stack words.  Print the words around that slot so the
         caller of every condvar park is one row. */
      {
        struct kline kc;
        kl_init(&kc);
        kl_s(&kc, "[FUTEX] ra pid=");
        kl_i(&kc, p->pid);
        for (int off = 0xF8; off <= 0x128; off += 8) {
          uint64_t v = 0;
          if (l_copy_from_user(p, &v, p->context[33] + (uint64_t)off, 8) != 0)
            v = 0xDEAD;
          kl_s(&kc, " ");
          kl_hex(&kc, (unsigned long)v);
        }
        kl_c(&kc, '\n');
        kl_emit(&kc);
      }
      /* The six words in `st` are libc's own frame; the CALLER that is
         waiting is further up the stack.  Walk up to 2 KiB and print only
         values that land in an executable region -- the same
         vm_region_find the [FUTEX] maps row uses.  Without this, every park
         inside pthread_cond_wait looks identical (rip = libpthread+0xf376)
         no matter which Unity/Mono handshake it is: measured on the L40
         park, whether the main thread waited for the render thread, a job
         or the GC could not be told apart from the rip. */
      {
        struct kline kb;
        kl_init(&kb);
        kl_s(&kb, "[FUTEX] bt pid=");
        kl_i(&kb, p->pid);
        int hits = 0;
        int scan_words = (p->pid == 4 || p->pid == 27) ? 1024 : 256;
        int hit_cap = (p->pid == 4 || p->pid == 27) ? 10 : 4;
        for (int w = 0; w < scan_words && hits < hit_cap; w++) {
          uint64_t v = 0;
          if (l_copy_from_user(p, &v, p->context[33] + (uint64_t)w * 8, 8) != 0)
            continue;
          if (v < 0x100000000ULL)
            continue;
          struct vm_region *rg = vm_region_find(p->as, v);
          if (!rg || !(rg->prot & VM_PROT_EXEC))
            continue;
          /* A VALUE in an executable region is not a return address: libmono's
             first LOAD is R+E over code AND rodata, so a data pointer passed
             the old filter (measured: the "frames" were GC malloc return
             sites and rodata).  Require the bytes BEFORE the candidate to be a
             call: E8 (rel32), FF /2 (call r/m64) or FF 15 (call [rip+d32]). */
          {
            uint8_t b[6] = {0};
            int is_call = 0;
            if (l_copy_from_user(p, b, v - 5, 5) == 0 && b[0] == 0xE8)
              is_call = 1;
            if (!is_call && l_copy_from_user(p, b, v - 2, 2) == 0 &&
                b[0] == 0xFF && (b[1] & 0x38) == 0x10)
              is_call = 1;
            if (!is_call && l_copy_from_user(p, b, v - 6, 6) == 0 &&
                b[0] == 0xFF && b[1] == 0x15)
              is_call = 1;
            if (!is_call)
              continue;
          }
          /* The DSO base, not the segment base: a DSO is several contiguous
             LIB regions (r--, r-x, r--, rw-), and an offset from the r-x
             segment cannot be looked up in any file.  Merge the contiguous
             run and print base+offset/span so one row is a module+offset. */
          int idx = (int)(rg - p->as->regions);
          int lo = idx, hi = idx;
          while (lo > 0) {
            struct vm_region *pv = &p->as->regions[lo - 1];
            if (pv->kind != rg->kind ||
                pv->base + pv->len != p->as->regions[lo].base)
              break;
            lo--;
          }
          while (hi + 1 < p->as->nr) {
            struct vm_region *nx = &p->as->regions[hi + 1];
            if (nx->kind != rg->kind ||
                p->as->regions[hi].base + p->as->regions[hi].len != nx->base)
              break;
            hi++;
          }
          uint64_t dbase = p->as->regions[lo].base;
          (void)hi;
          kl_s(&kb, " ");
          kl_hex(&kb, (unsigned long)v);
          kl_s(&kb, "@");
          kl_hex(&kb, (unsigned long)rg->base);
          kl_s(&kb, "+");
          {
            /* short offset: decimal-ish hex without the 0x16-digit padding */
            char ob[24];
            int oi = 0;
            uint64_t off = v - rg->base;
            do { ob[oi++] = "0123456789abcdef"[off & 15]; off >>= 4; } while (off);
            kl_s(&kb, "0x");
            while (oi) { char c[2] = { ob[--oi], 0 }; kl_s(&kb, c); }
          }
          (void)dbase;
          hits++;
        }
        kl_c(&kb, '\n');
        kl_emit(&kb);
      }
      /* M6/L44: the two threads that decide this stall (the process main
         thread and the Unity Loading.Preload worker) get a full raw window:
         32 stack qwords from the parked RSP and 24 qwords of the object that
         owns the futex word.  The bt filter above stops at four hits and at
         the first non-call word, which is exactly the depth where the answer
         lives for a park inside pthread_cond_timedwait (libpthread ->
         mono_os_cond_timedwait -> mono_w32handle_* -> JIT frame).  Reading
         the raw words lets the offline reader symbolise every frame instead
         of accepting the four the heuristic kept. */
      if (p->pid == 4 || p->pid == 27) {
        struct kline kd;
        kl_init(&kd);
        kl_s(&kd, "[FUTEX] dstk pid=");
        kl_i(&kd, p->pid);
        kl_s(&kd, " sp=");
        kl_hex(&kd, (unsigned long)p->context[33]);
        for (int w = 0; w < 32; w++) {
          uint64_t v = 0;
          if (l_copy_from_user(p, &v, p->context[33] + (uint64_t)w * 8, 8) != 0)
            v = 0xDEAD;
          kl_s(&kd, " ");
          kl_hex(&kd, (unsigned long)v);
        }
        kl_c(&kd, '\n');
        kl_emit(&kd);
        struct kline ko;
        kl_init(&ko);
        kl_s(&ko, "[FUTEX] obj pid=");
        kl_i(&ko, p->pid);
        kl_s(&ko, " at=");
        kl_hex(&ko, (unsigned long)(s->uaddr - 0x48));
        for (int w = 0; w < 24; w++) {
          uint64_t v = 0;
          if (l_copy_from_user(p, &v, s->uaddr - 0x48 + (uint64_t)w * 8, 8) != 0)
            break;
          kl_s(&ko, " ");
          kl_hex(&ko, (unsigned long)v);
        }
        kl_c(&ko, '\n');
        kl_emit(&ko);
      }
      /* L41: the frame-pointer chain.  The stack scan above also finds stale
         return addresses (every thread's [sp] held the same UnityPlayer
         trampoline address), so it cannot say WHO called pthread_cond_wait.
         glibc's pthread_cond_wait builds a frame pointer, so [rbp] -> [rbp+8]
         is the precise caller chain; print it as module+offset. */
      {
        struct kline kf;
        kl_init(&kf);
        kl_s(&kf, "[FUTEX] fp pid=");
        kl_i(&kf, p->pid);
        uint64_t rbp = p->context[6]; /* regs[6] == rbp (see the fault dump) */
        int n = 0;
        while (n < 8 && rbp) {
          uint64_t prev = 0, ret = 0;
          if (l_copy_from_user(p, &prev, rbp, 8) != 0) break;
          if (l_copy_from_user(p, &ret, rbp + 8, 8) != 0) break;
          if (!ret) break;
          kl_s(&kf, " ");
          kl_hex(&kf, (unsigned long)ret);
          struct vm_region *rg = vm_region_find(p->as, ret);
          if (rg && (rg->prot & VM_PROT_EXEC)) {
            int idx = (int)(rg - p->as->regions);
            int lo = idx, hi = idx;
            while (lo > 0 && p->as->regions[lo - 1].kind == rg->kind &&
                   p->as->regions[lo - 1].base + p->as->regions[lo - 1].len ==
                       p->as->regions[lo].base)
              lo--;
            while (hi + 1 < p->as->nr && p->as->regions[hi + 1].kind == rg->kind &&
                   p->as->regions[hi].base + p->as->regions[hi].len ==
                       p->as->regions[hi + 1].base)
              hi++;
            uint64_t dbase = p->as->regions[lo].base;
            kl_s(&kf, "@+");
            kl_hex(&kf, (unsigned long)(ret - dbase));
          }
          if (prev <= rbp || prev - rbp > 0x200000ULL) break;
          rbp = prev;
          n++;
        }
        kl_c(&kf, '\n');
        kl_emit(&kf);
      }
      /* A glibc pthread_mutex_t is 40 bytes: __lock(4) __count(4) __owner(4)
         __nusers(4) __kind(4) ...  __owner is only meaningful for
         ERRORCHECK/RECURSIVE mutexes, but when it is set it NAMES THE OWNER
         tid outright -- the one thing the futex word cannot tell us.  Dump the
         five words for every mutex-shaped park (word 1 or 2). */
      {
        uint32_t w0 = 0;
        if (l_copy_from_user(p, &w0, s->uaddr, 4) == 0 && (w0 == 1 || w0 == 2)) {
          struct kline kmx;
          kl_init(&kmx);
          kl_s(&kmx, "[FUTEX] mutex pid=");
          kl_i(&kmx, p->pid);
          kl_s(&kmx, " key=");
          kl_hex(&kmx, (unsigned long)s->uaddr);
          for (int mw = 0; mw < 5; mw++) {
            uint32_t v32 = 0xDEADBEEFu;
            if (l_copy_from_user(p, &v32, s->uaddr + (uint64_t)mw * 4, 4) != 0)
              v32 = 0xDEADBEEFu;
            kl_s(&kmx, " ");
            kl_hex(&kmx, v32);
          }
          kl_c(&kmx, '\n');
          kl_emit(&kmx);
        }
      }
      /* The instruction bytes at the saved RIP identify WHICH futex wrapper
         issued the wait: every glibc futex in this run shows the same libc
         syscall() return address, so a different rip is a different (in-DSO)
         syscall stub.  Searching the staged DSOs for these bytes offline names
         the library and the file offset, which is how a stripped binary still
         gets a call site. */
      {
        struct kline kc;
        kl_init(&kc);
        kl_s(&kc, "[FUTEX] code pid=");
        kl_i(&kc, p->pid);
        kl_s(&kc, " rip=");
        kl_hex(&kc, (unsigned long)p->context[31]);
        for (int b = 0; b < 16; b++) {
          uint8_t byte = 0;
          if (l_copy_from_user(p, &byte, p->context[31] + (uint64_t)b, 1) != 0)
            break;
          kl_c(&kc, ' ');
          kl_c(&kc, "0123456789abcdef"[byte >> 4]);
          kl_c(&kc, "0123456789abcdef"[byte & 0xF]);
        }
        kl_c(&kc, '\n');
        kl_emit(&kc);
      }
    }
    if (p->as) {
      struct vm_region *rg = vm_region_find(p->as, s->uaddr);
      struct kline kl3;
      kl_init(&kl3);
      kl_s(&kl3, "[FUTEX] rgn pid=");
      kl_i(&kl3, p->pid);
      kl_s(&kl3, " key=");
      kl_hex(&kl3, (unsigned long)s->uaddr);
      if (rg) {
        kl_s(&kl3, " base=");
        kl_hex(&kl3, (unsigned long)rg->base);
        kl_s(&kl3, " len=");
        kl_hex(&kl3, (unsigned long)rg->len);
        kl_s(&kl3, " kind=");
        kl_i(&kl3, rg->kind);
        kl_s(&kl3, " prot=");
        kl_i(&kl3, rg->prot);
      } else {
        kl_s(&kl3, " base=<unmapped>");
      }
      kl_c(&kl3, '\n');
      kl_emit(&kl3);
    }
  }
  unsigned total = l_futex_ring_at;
  unsigned n = total < FUTEX_TRACE_RING ? total : FUTEX_TRACE_RING;
  if (n == 0)
    return;
  {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[FUTEX] ring: last ");
    kl_i(&kl, (long)n);
    kl_s(&kl, " of ");
    kl_i(&kl, (long)total);
    kl_s(&kl, " (oldest first)\n");
    kl_emit(&kl);
  }
  for (unsigned k = 0; k < n; k++) {
    unsigned at = total - n + k;
    const struct futex_ev *ev = &l_futex_ring[at % FUTEX_TRACE_RING];
    l_futex_emit(ev, (int)at, 'r');
    if (ev->op == FTR_WAKE && ev->woke == 0)
      l_futex_near_miss(ev);
  }
#ifdef RW_CWV
  cwv_dump_locked();
#endif
}

#ifdef RW_CWV
/* ---- L87: the per-key wait/wake ledger ([CWV]) --------------------------
 *
 * The [FUTEX] q row prints the WAITER's OWN counters, so a parked thread
 * always reads waits=N wakes=N-1 -- true whether or not the wake it waits
 * for ever arrives.  This ledger is keyed by (as,uaddr) and counts parks and
 * dequeue events for the WORD.  It keeps the sequence number of the last
 * park and of the last wake, plus the last few events of the key in a ring,
 * so a stall answers the only question that separates the mechanisms:
 *
 *   lk < lw   no wake was issued after the last park -> the waker never ran
 *             (it is itself parked: read the PARK rows)
 *   lk > lw   a wake WAS issued after the last park  -> lost in the wake
 *             path, or the thread was woken and re-parked (the ring shows
 *             which, because it holds the intervening events)
 *
 * Sequence numbers are GLOBAL and monotonic, so an event on one key can be
 * ordered against an event on another -- the handshake rotates across keys.
 */
#define CWV_KEYS 512
#define CWV_RING 8
struct cwv_ev {
  unsigned seq;
  int pid;             /* actor: parker for W, waker for K */
  int woke;            /* K: waiters this wake dequeued */
  unsigned char op;    /* 'W' park, 'K' wake */
  uint32_t val;        /* W: expected word; K: word before the wake */
};
struct cwv_key {
  struct addr_space *as;
  uint64_t uaddr;
  unsigned waits, wakes, parked;
  unsigned lw, lk;     /* seq of last park / last wake */
  int lwp, lkp;        /* pid of last parker / last waker */
  unsigned ev_at;
  struct cwv_ev ev[CWV_RING];
};
static struct cwv_key cwv_tab[CWV_KEYS];
static unsigned cwv_seq;

static struct cwv_key *cwv_key(struct addr_space *as, uint64_t uaddr,
                               int create) {
  struct cwv_key *spare = 0;
  for (int i = 0; i < CWV_KEYS; i++) {
    struct cwv_key *k = &cwv_tab[i];
    if (k->uaddr && k->as == as && k->uaddr == uaddr)
      return k;
    if (!k->uaddr && !spare)
      spare = k;
  }
  if (!create || !spare)
    return 0;
  spare->as = as;
  spare->uaddr = uaddr;
  return spare;
}

/* Returns the event's sequence number (0 when the key table is full). */
static unsigned cwv_note(struct cwv_key *k, int op, int pid, uint32_t val,
                         int woke) {
  if (!k)
    return 0;
  unsigned s = ++cwv_seq;
  struct cwv_ev *e = &k->ev[k->ev_at++ % CWV_RING];
  e->seq = s;
  e->pid = pid;
  e->op = (unsigned char)op;
  e->val = val;
  e->woke = woke;
  if (op == 'W') {
    k->waits++;
    k->parked++;
    k->lw = s;
    k->lwp = pid;
  } else {
    k->wakes += (unsigned)woke;
    k->parked = (k->parked > (unsigned)woke) ? k->parked - (unsigned)woke : 0;
    k->lk = s;
    k->lkp = pid;
  }
  return s;
}

/* Called from futex_trace_dump_locked() with proc_lock held: first every key
 * that still has a waiter (the deadlock set), then the most recently active
 * keys (the trail that led there). */
void cwv_dump_locked(void) {
  struct kline kh;
  kl_init(&kh);
  kl_s(&kh, "[CWV] ledger seq=");
  kl_i(&kh, (long)cwv_seq);
  int nk = 0, np = 0;
  for (int i = 0; i < CWV_KEYS; i++)
    if (cwv_tab[i].uaddr) nk++;
  for (int i = 1; i < MAX_PROCESSES; i++)
    if (l_thr[i].park_seq) np++;
  kl_s(&kh, " keys=");
  kl_i(&kh, nk);
  kl_s(&kh, " park_seq_live=");
  kl_i(&kh, np);
  kl_c(&kh, '\n');
  kl_emit(&kh);

  for (int pass = 0; pass < 2; pass++) {
    int printed = 0;
    unsigned last_recent = 0;
    while (printed < (pass == 0 ? 24 : 10)) {
      struct cwv_key *best = 0;
      unsigned best_seq = 0;
      for (int i = 0; i < CWV_KEYS; i++) {
        struct cwv_key *k = &cwv_tab[i];
        if (!k->uaddr)
          continue;
        if (pass == 0 ? k->parked == 0 : k->parked != 0)
          continue;
        unsigned s = (k->lw > k->lk) ? k->lw : k->lk;
        if (s <= last_recent)
          continue;
        if (!best || s > best_seq) {
          best = k;
          best_seq = s;
        }
      }
      if (!best)
        break;
      last_recent = best_seq;
      printed++;
      struct kline kk;
      kl_init(&kk);
      kl_s(&kk, "[CWV] KEY key=");
      kl_hex(&kk, (unsigned long)best->uaddr);
      kl_s(&kk, " w=");
      kl_i(&kk, (long)best->waits);
      kl_s(&kk, " k=");
      kl_i(&kk, (long)best->wakes);
      kl_s(&kk, " park=");
      kl_i(&kk, (long)best->parked);
      kl_s(&kk, " lw=");
      kl_i(&kk, (long)best->lw);
      kl_s(&kk, " lk=");
      kl_i(&kk, (long)best->lk);
      kl_s(&kk, " lwp=");
      kl_i(&kk, best->lwp);
      kl_s(&kk, " lkp=");
      kl_i(&kk, best->lkp);
      kl_s(&kk, " verdict=");
      kl_s(&kk, best->parked ? (best->lk > best->lw ? "woke-after-park"
                                                     : "NO-WAKE-AFTER-PARK")
                             : "idle");
      kl_c(&kk, '\n');
      kl_emit(&kk);
      unsigned n = best->ev_at < CWV_RING ? best->ev_at : CWV_RING;
      for (unsigned j = 0; j < n; j++) {
        const struct cwv_ev *e =
            &best->ev[(best->ev_at - n + j) % CWV_RING];
        struct kline ke;
        kl_init(&ke);
        kl_s(&ke, "[CWV] EV key=");
        kl_hex(&ke, (unsigned long)best->uaddr);
        kl_s(&ke, " seq=");
        kl_i(&ke, (long)e->seq);
        kl_s(&ke, e->op == 'W' ? " W pid=" : " K pid=");
        kl_i(&ke, e->pid);
        kl_s(&ke, " val=");
        kl_hex(&ke, (unsigned long)e->val);
        if (e->op == 'K') {
          kl_s(&ke, " woke=");
          kl_i(&ke, e->woke);
        }
        kl_c(&ke, '\n');
        kl_emit(&ke);
      }
    }
  }
  /* Every thread still queued, with the sequence number of its last park. */
  for (int i = 1; i < MAX_PROCESSES; i++) {
    if (!l_thr[i].park_seq || !l_thr[i].owner)
      continue;
    struct process *p = l_thr[i].owner;
    if (p->state != PROC_STATE_FUTEX)
      continue;
    struct kline kp;
    kl_init(&kp);
    kl_s(&kp, "[CWV] PARK pid=");
    kl_i(&kp, p->pid);
    kl_s(&kp, " key=");
    kl_hex(&kp, (unsigned long)l_thr[i].uaddr);
    kl_s(&kp, " seq=");
    kl_i(&kp, (long)l_thr[i].park_seq);
    kl_s(&kp, " waits=");
    kl_i(&kp, (long)l_thr[i].waits);
    kl_s(&kp, " wakes=");
    kl_i(&kp, (long)l_thr[i].wakes);
    kl_s(&kp, " ");
    kl_s(&kp, p->name);
    kl_c(&kp, '\n');
    kl_emit(&kp);
  }
}
#endif /* RW_CWV */

/* Wake up to `val` waiters on (as,uaddr) whose bitset intersects `bitset`.
   Caller holds proc_lock.  Returns the number woken.  When `ev` is non-NULL
   the woken pids are recorded in it (up to four) so the caller can emit one
   [FUTEX] row that names both sides of the handshake. */
static int l_futex_wake_locked(struct addr_space *as, uint64_t uaddr,
                               uint32_t val, uint32_t bitset,
                               struct futex_ev *ev) {
  if (val == 0) {
    if (ev) {
      ev->as = (uint64_t)(uintptr_t)as;
      ev->uaddr = uaddr;
      ev->val = val;
      ev->bitset = bitset;
      ev->woke = 0;
      ev->woke_pid = -1;
      ev->nwoke = 0;
    }
    return 0;
  }
  int woke = 0;
  uint32_t b = l_fx_hash(as, uaddr);
  for (int16_t i = l_fx_head[b]; i > 0 && (uint32_t)woke < val;) {
    struct l_thr_slot *s = &l_thr[i];
    int16_t next = s->fx_next;
    /* Lazily unlink stale entries (e.g. direct PCB state flips in tests). */
    if (!s->used || !s->owner || s->owner->state != PROC_STATE_FUTEX ||
        s->owner->futex_uaddr != s->uaddr) {
      l_fx_key_set(s, s->as, 0);
      i = next;
      continue;
    }
    if (s->uaddr != uaddr || s->as != as) {
      i = next;
      continue;
    }
    if ((s->bitset & bitset) == 0) {
      i = next;
      continue;
    }
    /* A PI waiter may ONLY be woken by an ownership handoff (see the PI note
       below): waking it with 0 here would make glibc believe it holds a lock
       nobody granted.  glibc never issues a plain FUTEX_WAKE on a PI word. */
    if (s->pi) {
      i = next;
      continue;
    }
    struct process *p = s->owner;
    l_fx_key_set(s, s->as, 0);
    s->wakes++;
    p->futex_uaddr = 0;
    p->futex_phys = 0;
    p->wake_ms = 0;
    p->context[0] = 0; /* WAIT returns 0 on wake */
    proc_mark_ready(p);
    {
      extern void away_futex_woken(int woken, int waker); /* H4-kglitch [AWAY] */
      struct process *wk = current_process();
      away_futex_woken(p->pid, wk ? wk->pid : -1);
    }
    if (ev) {
      if (woke < 4) {
        ev->woke_pids[woke] = p->pid;
        ev->nwoke = (uint8_t)(woke + 1);
      }
    }
    woke++;
    i = next;
  }
  if (ev) {
    ev->as = (uint64_t)(uintptr_t)as;
    ev->uaddr = uaddr;
    ev->val = val;
    ev->bitset = bitset;
    ev->woke = woke;
    ev->woke_pid = woke ? ev->woke_pids[0] : -1;
  }
  return woke;
}

/* Gate C2/C7: called by native process_futex(WAKE) under proc_lock to wake
 * Linux-ABI waiters parked on a shared (MAP_SHARED) physical futex address
 * (e.g. XHOBBY.BIN waking Chrome/Mesa xshmfence waiters). */
int l_thr_futex_wake_shared_locked(uint64_t phys_addr, uint32_t max_wake,
                                   struct futex_ev *ev) {
  if (!phys_addr || max_wake == 0) return 0;
  return l_futex_wake_locked(0, phys_addr, max_wake, L_FUTEX_BITSET_MATCH_ANY,
                             ev);
}

/* Move up to `nr` waiters from (as1,uaddr1) to (as2,uaddr2).  Caller holds proc_lock. */
static int l_futex_requeue_locked(struct addr_space *as1, uint64_t uaddr1,
                                  struct addr_space *as2, uint64_t uaddr2,
                                  uint32_t nr) {
  int moved = 0;
  uint32_t b1 = l_fx_hash(as1, uaddr1);
  /* Snapshot current tail so same-bucket hash collisions (b1 == b2) or
   * self-requeue never revisit freshly re-appended nodes. */
  int16_t end_slot = l_fx_tail[b1];
  for (int16_t i = l_fx_head[b1]; i > 0 && (uint32_t)moved < nr;) {
    int16_t next = l_thr[i].fx_next;
    int is_last = (i == end_slot);
    if (l_futex_queued_locked(i, as1, uaddr1)) {
      if (as1 != as2 || uaddr1 != uaddr2) {
        l_fx_key_set(&l_thr[i], as2, uaddr2);
        l_thr[i].owner->futex_uaddr = uaddr2;
        l_thr[i].owner->futex_phys = (as2 == 0) ? uaddr2 : 0;
      }
      moved++;
    }
    if (is_last) break;
    i = next;
  }
  return moved;
}

#ifdef RW_FUTXW
/* ---- L49: the set/wake timeline for the keys a MAIN THREAD waits on -----
 *
 * The question this answers is exactly one bit: when the game's main thread
 * parks on a handle's signal condvar, does a setter ever reach the futex and
 * how many waiters does the wake find?
 *
 *   [FUTXW] WAIT ...  word=  a park, with the futex word at park time
 *   [FUTXW] WAKE ...  pre= post= parked= woke=   every wake on that key,
 *                     with the word before and after and the number of
 *                     queued waiters the wake actually found
 *
 * Three shapes are distinguishable in one boot:
 *   no WAKE row for the key after the park      -> the signal was never issued
 *   WAKE with parked=1, woke=1, waiter re-parks  -> our wake path is wrong
 *   WAKE with parked=0                          -> the set came before the park
 *                                                  (a lost wake in the caller)
 *
 * Gated on the build flag (make RW_FUTXW=1): an ordinary kernel is unchanged.
 */
#define FUTXW_MAXK 64
static struct { uint64_t key; int pid; int waits, wakes, woke; } futxw_k[FUTXW_MAXK];
static int futxw_kn;
static int futxw_rows;

static int futxw_slot(uint64_t key, int pid, int create) {
  for (int i = 0; i < futxw_kn; i++)
    if (futxw_k[i].key == key) return i;
  if (!create || futxw_kn >= FUTXW_MAXK) return -1;
  futxw_k[futxw_kn].key = key;
  futxw_k[futxw_kn].pid = pid;
  futxw_k[futxw_kn].waits = futxw_k[futxw_kn].wakes = futxw_k[futxw_kn].woke = 0;
  {
    struct kline k;
    kl_init(&k);
    kl_s(&k, "[FUTXW] KEY #");
    kl_i(&k, futxw_kn);
    kl_s(&k, " key=");
    kl_hex(&k, (unsigned long)key);
    kl_s(&k, " w32handle=");
    kl_hex(&k, (unsigned long)(key - 0x38));
    kl_s(&k, " waiter_pid=");
    kl_i(&k, pid);
    kl_c(&k, '\n');
    kl_emit(&k);
  }
  return futxw_kn++;
}

static uint32_t futxw_word(struct process *p, uint64_t uaddr) {
  uint32_t w = 0;
  if (l_copy_from_user(p, &w, uaddr, 4) != 0) return 0xDEADBEEFu;
  return w;
}

static int futxw_waiters(struct addr_space *as, uint64_t uaddr) {
  int n = 0;
  uint32_t b = l_fx_hash(as, uaddr);
  for (int16_t i = l_fx_head[b]; i > 0; i = l_thr[i].fx_next)
    if (l_futex_queued_locked(i, as, uaddr)) n++;
  return n;
}

static void futxw_wait(struct process *p, uint64_t key, uint32_t val, long to) {
  int s = futxw_slot(key, p->pid, 1);
  if (s >= 0) futxw_k[s].waits++;
  if (p->is_thread) return;              /* the leader is the main thread */
  /* An INFINITE park is the one that has to be broken by somebody else, so
     every one of them is printed (a 200 s run has ~200 in total).  Timed parks
     are chatter: first 8 per key. */
  if (to >= 0 && s >= 0 && futxw_k[s].waits > 8) return;
  if (futxw_rows >= 600) return;
  futxw_rows++;
  struct kline k;
  kl_init(&k);
  kl_s(&k, "[FUTXW] WAIT pid=");
  kl_i(&k, p->pid);
  kl_s(&k, " key=");
  kl_hex(&k, (unsigned long)key);
  kl_s(&k, " val=");
  kl_hex(&k, (unsigned long)val);
  kl_s(&k, " to=");
  kl_i(&k, to);
  kl_s(&k, " word=");
  kl_hex(&k, futxw_word(p, key));
  kl_s(&k, " seq=");
  kl_i(&k, s >= 0 ? futxw_k[s].waits : -1);
  kl_c(&k, '\n');
  kl_emit(&k);
}

/* Stall-time snapshot.  The per-event rows can be capped (a busy key prints
   hundreds); this one says, at the moment the scheduler finds NO READY WORK,
   which thread is parked on which key, for how long, and how many wakes that
   key has seen.  Without it a capped ring reads as "no evidence". */
void futxw_summary(void) {
  uint64_t now = timer_get_ms();
  static uint64_t last;
  if (last && now - last < 1500) return;
  last = now;
  for (int i = 1; i < MAX_PROCESSES; i++) {
    if (!l_thr[i].uaddr || !l_thr[i].owner) continue;
    struct process *p = l_thr[i].owner;
    struct kline k;
    kl_init(&k);
    kl_s(&k, "[FUTXW] NOW pid=");
    kl_i(&k, p->pid);
    kl_s(&k, " key=");
    kl_hex(&k, (unsigned long)l_thr[i].uaddr);
    kl_s(&k, " parked_ms=");
    kl_i(&k, (long)(now - p->park_since_ms));
    kl_s(&k, " waits=");
    kl_i(&k, (long)l_thr[i].waits);
    kl_s(&k, " wakes=");
    kl_i(&k, (long)l_thr[i].wakes);
    kl_s(&k, " main=");
    kl_i(&k, !p->is_thread);
    kl_c(&k, '\n');
    kl_emit(&k);
  }
  for (int i = 0; i < futxw_kn; i++) {
    struct kline k;
    kl_init(&k);
    kl_s(&k, "[FUTXW] KEYSUM #");
    kl_i(&k, i);
    kl_s(&k, " key=");
    kl_hex(&k, (unsigned long)futxw_k[i].key);
    kl_s(&k, " by_pid=");
    kl_i(&k, futxw_k[i].pid);
    kl_s(&k, " waits=");
    kl_i(&k, futxw_k[i].waits);
    kl_s(&k, " wakes=");
    kl_i(&k, futxw_k[i].wakes);
    kl_s(&k, " woke=");
    kl_i(&k, futxw_k[i].woke);
    kl_c(&k, '\n');
    kl_emit(&k);
  }
}

static void futxw_wake(struct process *p, uint64_t key, uint32_t val,
                       int parked, uint32_t pre, uint32_t post, int woke,
                       const struct futex_ev *ev, uint64_t rip) {
  int s = futxw_slot(key, 0, 0);
  if (s < 0) return;                     /* not a key a main thread parks on */
  futxw_k[s].wakes++;
  futxw_k[s].woke += woke;
  if (futxw_rows >= 900 && parked == 0 && woke == 0) return;
  futxw_rows++;
  struct kline k;
  kl_init(&k);
  kl_s(&k, "[FUTXW] WAKE key=");
  kl_hex(&k, (unsigned long)key);
  kl_s(&k, " by=");
  kl_i(&k, p->pid);
  kl_s(&k, " n=");
  kl_i(&k, (long)val);
  kl_s(&k, " pre=");
  kl_hex(&k, pre);
  kl_s(&k, " post=");
  kl_hex(&k, post);
  kl_s(&k, " parked=");
  kl_i(&k, parked);
  kl_s(&k, " woke=");
  kl_i(&k, woke);
  kl_s(&k, " pids=");
  for (int i = 0; i < ev->nwoke; i++) { kl_i(&k, ev->woke_pids[i]); kl_c(&k, ','); }
  kl_s(&k, " seq=");
  kl_i(&k, futxw_k[s].wakes);
  kl_s(&k, " rip=");
  kl_hex(&k, (unsigned long)rip);
  kl_c(&k, '\n');
  kl_emit(&k);
}
#endif


/* ---- PI futexes: FUTEX_LOCK_PI / UNLOCK_PI / TRYLOCK_PI -----------------
 *
 * WHY THIS EXISTS (measured, not assumed)
 * ---------------------------------------
 * glibc 2.31 does not trust the kernel to have PI futexes.  The FIRST
 * pthread_mutex_init() of a PRIO_INHERIT mutex probes the kernel
 * (libpthread-2.31 __pthread_mutex_init+0x110):
 *
 *     futex(&local_zero, FUTEX_UNLOCK_PI | FUTEX_PRIVATE_FLAG, 0, NULL, 0, 0)
 *
 * and records `tpi_supported` from the answer:
 *     -ENOSYS  -> -1   ("no PI futexes")      __pthread_mutex_init+0x1CC
 *     tolerated errno (EPERM, EAGAIN, ...) -> +1
 *
 * With tpi_supported == -1 every PRIO_INHERIT pthread_mutex_init() returns
 * EOPNOTSUPP (95) and **does not write the mutex at all** (+0x128 loads
 * 0x5f and jumps to the epilogue).  UnityPlayer+0x1BA2E16 ignores that
 * return and locks the object anyway, so __lock still contains whatever the
 * allocator left in the block -- measured 0x10C00964D0, the free-list
 * `next` link of Unity's 0x30-byte bucket.  The first pthread_mutex_lock()
 * then cmpxchg's against that pointer, `__lll_lock_wait` sets the waiter
 * bit and parks forever: exactly the M6 park (0x10C00964A0, __lock=0x2).
 *
 * PRIORITY INHERITANCE ITSELF IS NOT IMPLEMENTED.  This OS has no priority
 * scheduling to inherit into.  Mutual EXCLUSION is what the game needs, and
 * that is what is implemented below -- as an ownership HANDOFF, because
 * glibc treats futex_lock_pi() returning 0 as "the kernel gave me the
 * mutex": pthread_mutex_lock.c:419-441 checks only ESRCH/EDEADLK and
 * otherwise proceeds to `__count = 1` and enqueues the robust node.  A
 * woken LOCK_PI waiter therefore must ALREADY own the word when it resumes:
 * UNLOCK_PI writes the waiter's tid (| WAITERS if more waiters remain) and
 * only then wakes it.  For the same reason a signal must not wake a PI
 * waiter with -EINTR -- linux_compat_signal_interrupt() skips PI waiters and
 * the pending signal is delivered after the lock is acquired.
 *
 * Word layout (Linux uapi): bits 0..29 owner tid, 30 OWNER_DIED, 31 WAITERS.
 */

/* Atomic 32-bit compare-and-exchange on the CALLER's address space (the
 * syscall runs on the caller's CR3, see l_futex_word).  Returns the value
 * that was in the word. */
static uint32_t l_pi_cas(uint64_t uaddr, uint32_t expect, uint32_t desire) {
  uint32_t prev;
  __asm__ __volatile__("lock cmpxchgl %1, %2"
                       : "=a"(prev)
                       : "r"(desire), "m"(*(volatile uint32_t *)(uintptr_t)uaddr),
                         "0"(expect)
                       : "memory", "cc");
  return prev;
}

/* Is there a PI waiter queued on (as,uaddr) other than slot `skip`?
   Caller holds proc_lock. */
static int l_pi_other_waiter_locked(int skip, struct addr_space *as,
                                    uint64_t uaddr) {
  uint32_t b = l_fx_hash(as, uaddr);
  for (int16_t i = l_fx_head[b]; i > 0; i = l_thr[i].fx_next) {
    if (i == skip || !l_thr[i].used || !l_thr[i].pi)
      continue;
    if (l_futex_queued_locked(i, as, uaddr))
      return 1;
  }
  return 0;
}

/* Give the PI lock at (as,uaddr) to its first queued waiter: write the new
 * owner's tid into the word (CAS from `expect`, so a concurrent userspace
 * fast-path acquisition cannot be overwritten), then make the waiter READY
 * with resume value 0.  Caller holds proc_lock.
 *
 * Returns the new owner's pid, -1 when there is no PI waiter, or -2 when the
 * word moved under us (the caller re-reads and retries). */
static int l_pi_handoff_locked(struct addr_space *as, uint64_t uaddr,
                               uint32_t expect, int keep_owner_died) {
  int w = -1;
  uint32_t b = l_fx_hash(as, uaddr);
  for (int16_t i = l_fx_head[b]; i > 0; i = l_thr[i].fx_next) {
    if (!l_thr[i].used || !l_thr[i].pi)
      continue;
    if (l_futex_queued_locked(i, as, uaddr)) {
      w = i;
      break;
    }
  }
  if (w < 0)
    return -1;
  struct process *np = l_thr[w].owner;
  uint32_t nw = (uint32_t)np->pid;
  if (l_pi_other_waiter_locked(w, as, uaddr))
    nw |= L_FUTEX_WAITERS;
  if (keep_owner_died && (expect & L_FUTEX_OWNER_DIED))
    nw |= L_FUTEX_OWNER_DIED;
  uint32_t cur = l_pi_cas(uaddr, expect, nw);
  if (cur != expect)
    return -2;
  l_fx_key_set(&l_thr[w], l_thr[w].as, 0);
  l_thr[w].pi = 0;
  l_thr[w].wakes++;
  np->futex_uaddr = 0;
  np->wake_ms = 0;
  np->context[0] = 0; /* futex_lock_pi returns 0 = "you own it now" */
  proc_mark_ready(np);
  return np->pid;
}

/* One acquisition attempt on the raw word (no user-memory checks: the caller
 * has already validated the address, and the unit tier calls this directly).
 *
 *   0               acquired (or already ours and recoverable)
 *   -EDEADLK        we already own it
 *   -EAGAIN         trylock and held by someone else
 *   L_PI_NEED_WAIT  held by someone else, not a trylock: park
 */
static int l_pi_acquire_word(uint64_t uaddr, uint32_t pid, int trylock) {
  uint32_t w = *(volatile uint32_t *)(uintptr_t)uaddr;
  if (w == 0)
    return l_pi_cas(uaddr, 0, pid) == 0 ? 0 : L_PI_NEED_WAIT;
  if ((w & L_FUTEX_TID_MASK) == pid) {
    if (w & L_FUTEX_OWNER_DIED) {
      /* We already own it and the previous owner died: take over, keep the
         bit so glibc reports EOWNERDEAD for a robust mutex. */
      return l_pi_cas(uaddr, w,
                      pid | (w & L_FUTEX_WAITERS) | L_FUTEX_OWNER_DIED) == w
                 ? 0
                 : L_PI_NEED_WAIT;
    }
    return -EDEADLK; /* recursive/errorcheck self-lock */
  }
  if (w & L_FUTEX_OWNER_DIED) {
    if ((w & L_FUTEX_TID_MASK) == 0)
      return -EINVAL; /* nonsensical: died with no owner recorded */
    /* The dead owner's word is recoverable: acquire it, preserving the bit
       (glibc reads it back after a successful lock and returns EOWNERDEAD). */
    return l_pi_cas(uaddr, w,
                    pid | (w & L_FUTEX_WAITERS) | L_FUTEX_OWNER_DIED) == w
               ? 0
               : L_PI_NEED_WAIT;
  }
  if (trylock)
    return -EAGAIN;
  if (!(w & L_FUTEX_WAITERS))
    l_pi_cas(uaddr, w, w | L_FUTEX_WAITERS); /* next attempt sees waiters */
  return L_PI_NEED_WAIT;
}

/* FUTEX_LOCK_PI(6) / FUTEX_TRYLOCK_PI(8).
 *
 * The fast path is glibc's own cmpxchg(0 -> tid); the kernel is only called
 * when the word is non-zero.  Timeout (arg 3) is an ABSOLUTE timespec, as
 * for FUTEX_WAIT_BITSET; NULL means "wait forever" (what pthread_mutex_lock
 * passes). */
int l_timespec32_to_us(struct process *p, uint64_t uts, int64_t *out_us);
/* ia32 futex(240) carries an 8-byte (32-bit) timespec; futex_time64(422) a
   16-byte one.  The dispatch sets p->l_futex_ts64 for the latter. */
static int l_fx_ts_us(struct process *p, uint64_t uts, int64_t *us) {
  if ((p->abi_flags & PROC_FLAG_LINUX_IA32) && !p->l_futex_ts64)
    return l_timespec32_to_us(p, uts, us);
  return l_timespec_to_us(p, uts, us);
}

static int l_futex_lock_pi(struct process *p, struct trap_frame *tf,
                           int trylock) {
  uint64_t uaddr = l_arg(tf, 0);
  uint64_t utime = l_arg(tf, 3);
  struct addr_space *as = p->as;
  int64_t timeout_ms = -1;
  int64_t timeout_us = -1; /* C1-k6: the precise park deadline */

  if (utime) {
    int64_t us = 0;
    int r = l_fx_ts_us(p, utime, &us);
    if (r != 0)
      return r;
    /* C1-k6: FUTEX_LOCK_PI's timeout is ABSOLUTE CLOCK_REALTIME (Linux
       futex_lock_pi; only LOCK_PI2 is monotonic).  It was compared against
       uptime, so any realtime deadline read as ~56 years away. */
    extern uint64_t hb_clock_realtime_us(void);
    us -= (int64_t)hb_clock_realtime_us(); /* absolute -> relative */
    if (us < 0)
      us = 0;
    if (us > 100000000000LL)
      us = 100000000000LL;
    timeout_us = us;
    timeout_ms = (us + 999) / 1000;
  }

  int slot = l_thr_slot_of(p, 1);
  if (slot < 0)
    return -EAGAIN;

  for (;;) {
    uint32_t w = 0;
    int r = l_futex_word(p, uaddr, &w);
    if (r != 0)
      return r;

    int a = l_pi_acquire_word(uaddr, (uint32_t)p->pid, trylock);
    if (a == 0)
      return 0;
    if (a < 0)
      return a;

    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    /* Re-read under proc_lock: UNLOCK_PI hands the word over while holding
       this same lock, so a handoff cannot slip between the check and the
       park. */
    w = *(volatile uint32_t *)uaddr;
    if (w == 0) {
      if (l_pi_cas(uaddr, 0, (uint32_t)p->pid) == 0) {
        spinlock_release_irqrestore(&proc_lock, flags);
        return 0;
      }
      spinlock_release_irqrestore(&proc_lock, flags);
      continue;
    }
    if ((w & L_FUTEX_TID_MASK) == (uint32_t)p->pid) {
      spinlock_release_irqrestore(&proc_lock, flags);
      continue;
    }
    if (!(w & L_FUTEX_WAITERS)) {
      uint32_t nw = w | L_FUTEX_WAITERS;
      l_pi_cas(uaddr, w, nw); /* if it moved, the loop re-reads */
      spinlock_release_irqrestore(&proc_lock, flags);
      continue;
    }
    if (timeout_ms == 0) {
      spinlock_release_irqrestore(&proc_lock, flags);
      return -ETIMEDOUT;
    }
    p->futex_uaddr = uaddr;
    p->futex_phys = 0;
    proc_set_deadline_us(p, (timeout_us < 0) ? 0 : timer_get_us() + (uint64_t)timeout_us);
    p->park_since_ms = timer_get_ms();
    p->context[0] = 0;
    p->state = PROC_STATE_FUTEX;
    tf->regs[0] = 0; /* resume value if the scheduler switches back here */
    l_fx_key_set(&l_thr[slot], as, uaddr);
    l_thr[slot].pi = 1;
    l_thr[slot].bitset = L_FUTEX_BITSET_MATCH_ANY;
    l_thr[slot].waits++;
    {
      struct futex_ev ev = {0};
      ev.op = FTR_WAIT;
      ev.pid = p->pid;
      ev.as = (uint64_t)(uintptr_t)as;
      ev.uaddr = uaddr;
      ev.val = w;
      ev.timeout_ms = timeout_ms;
      ev.res = 0;
      ev.rip = tf->elr;
      futex_trace_note(&ev);
    }
    spinlock_release_irqrestore(&proc_lock, flags);
    schedule(tf, 0);
    return L_PI_PARKED; /* not reached: the handoff resumes us with rax = 0 */
  }
}

/* Release with no PI waiter queued: CAS the word to 0 when `pid` owns it.
 *   0 success, -EPERM not the owner, -EAGAIN word kept moving. */
static int l_pi_release_word(uint64_t uaddr, uint32_t pid) {
  for (int i = 0; i < 8; i++) {
    uint32_t w = *(volatile uint32_t *)(uintptr_t)uaddr;
    if ((w & L_FUTEX_TID_MASK) != pid)
      return -EPERM;
    if (l_pi_cas(uaddr, w, 0) == w)
      return 0;
  }
  return -EAGAIN;
}

/* FUTEX_UNLOCK_PI(7): release and hand the lock to the first PI waiter.
 * Linux answers -EPERM when the caller is not the recorded owner. */
static int l_futex_unlock_pi(struct process *p, struct trap_frame *tf) {
  uint64_t uaddr = l_arg(tf, 0);
  struct addr_space *as = p->as;
  uint32_t w = 0;
  int r = l_futex_word(p, uaddr, &w);
  if (r != 0)
    return r;
  if ((w & L_FUTEX_TID_MASK) != (uint32_t)p->pid)
    return -EPERM;

  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (int tries = 0; tries < 64; tries++) {
    w = *(volatile uint32_t *)uaddr;
    if ((w & L_FUTEX_TID_MASK) != (uint32_t)p->pid) {
      spinlock_release_irqrestore(&proc_lock, flags);
      return -EPERM;
    }
    int ho = l_pi_handoff_locked(as, uaddr, w, 0);
    if (ho >= 0)
      break;                 /* new owner is running */
    if (ho == -2)
      continue;              /* word moved: re-read */
    /* No PI waiter: plain release. */
    int rr = l_pi_release_word(uaddr, (uint32_t)p->pid);
    if (rr == 0 || rr == -EPERM) {
      spinlock_release_irqrestore(&proc_lock, flags);
      return rr;
    }
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return 0;
}


/* ---- fork-shaped clone (cp/sys) ------------------------------------------
 *
 * glibc 2.31's fork() is clone(CLONE_CHILD_SETTID|CLONE_CHILD_CLEARTID|
 * SIGCHLD, 0, NULL, &THREAD_SELF->tid) -- no CLONE_VM, no CLONE_THREAD -- and
 * Wine forks through it (the server daemon, start_server(), CreateProcess's
 * fork+exec).  It is routed to the native process_fork(), which already
 * clones a v2 address space; process_fork() calls linux_compat_fork_child()
 * below before the child becomes runnable, and that applies the clone words
 * (SETTID: the child's pid written into ITS copy of *ctid, which is what
 * glibc's child reads as its tid; CLEARTID: the exit-time clear/wake word)
 * and the signal state Linux fork() inherits.  The arguments travel in a
 * pid-indexed table because process_fork() takes only the trap frame.
 * A non-zero `stack` (clone's child stack) becomes the child's %rsp. */
static struct {
  uint64_t flags;
  uint64_t ctid;
  uint64_t tls;
  struct linux_ns_prealloc ns_pre;
} l_fork_args[MAX_PROCESSES];

#define L_CLONE_CLEAR_SIGHAND 0x100000000ULL
#define L_CLONE_INTO_CGROUP   0x200000000ULL

void linux_compat_fork_child(struct process *parent, struct process *child);
extern int linux_compat_ia32_clone_settls(struct process *caller,
                                          struct process *child,
                                          uint64_t udesc_va);
extern void linux_compat_ia32_sig_copy(struct process *parent,
                                       struct process *child);
void linux_compat_fork_child(struct process *parent, struct process *child) {
  extern void linux_compat_sig_fork(struct process *parent,
                                    struct process *child);
  if (!parent || !child) return;
  struct process *grp = process_group(parent);
  for (int i = 0; i < HO_SIG_MAX; i++) child->sig_handler[i] = grp->sig_handler[i];
  child->sig_restorer = grp->sig_restorer;
  linux_compat_ia32_sig_copy(grp, child);
  linux_compat_sig_fork(parent, child);
  uint64_t fl = 0;
  uint64_t ctid = 0;
  uint64_t tls = 0;
  int has_pre = 0;
  if (parent->pid > 0 && parent->pid < MAX_PROCESSES) {
    fl = l_fork_args[parent->pid].flags;
    ctid = l_fork_args[parent->pid].ctid;
    tls = l_fork_args[parent->pid].tls;
    has_pre = l_fork_args[parent->pid].ns_pre.valid;
  }
  if (fl & L_CLONE_CLEAR_SIGHAND) {
    for (int i = 1; i < HO_SIG_MAX; i++) {
      if (child->sig_handler[i] != HO_SIG_IGN)
        child->sig_handler[i] = HO_SIG_DFL;
    }
  }
  /* Gate C6b: commit pre-allocated namespaces (and userns caps) BEFORE child
     runs and BEFORE CLONE_CHILD_SETTID writes the child's virtual tid! */
  if (has_pre) {
    (void)linux_ns_on_fork_commit(parent, child,
                                  &l_fork_args[parent->pid].ns_pre);
  } else {
    (void)linux_ns_on_fork_flags(parent, child, 0);
  }
  /* Gate C6c: inherit parent's seccomp filter chain across fork/clone. */
  linux_seccomp_on_fork(parent, child);
  if ((fl & CLONE_CHILD_SETTID) && ctid) {
    uint32_t tid = (uint32_t)linux_ns_gettid(child);
    (void)vm_kwrite(child, ctid, &tid, 4);
  }
  if (fl & CLONE_CHILD_CLEARTID) child->clear_child_tid = ctid;
  if (fl & CLONE_SETTLS) {
    if (parent->abi_flags & PROC_FLAG_LINUX_IA32)
      (void)linux_compat_ia32_clone_settls(parent, child, tls);
    else
      child->tls_base = tls;
  }
}

#define L_SIGCHLD 17

static int l_thr_fork(struct process *p, struct trap_frame *tf, uint64_t flags,
                      uint64_t stack, uint64_t ptid, uint64_t ctid,
                      uint64_t tls, uint64_t pidfd_uptr) {
  extern int file_pidfd_create(struct process *cur, int target_pid, int fl);
  if (flags & 0x00001000ULL /* L_CLONE_PIDFD */) {
    if (!pidfd_uptr || !l_user_ok(p, pidfd_uptr, 4, 1)) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
    struct process *pg = process_group(p);
    if (!pg || pg->num_open_fds >= MAX_OPEN_FDS) {
      tf->regs[0] = (uint64_t)(int64_t)-EMFILE;
      return 1;
    }
  }
  int slot = (p && p->pid > 0 && p->pid < MAX_PROCESSES) ? p->pid : -1;
  if (slot >= 0) {
    int npre = linux_ns_clone_prepare(p, flags, &l_fork_args[slot].ns_pre);
    if (npre != 0) {
      tf->regs[0] = (uint64_t)(int64_t)npre;
      return 1;
    }
    l_fork_args[slot].flags = flags;
    l_fork_args[slot].ctid = ctid;
    l_fork_args[slot].tls = tls;
  }
  uint64_t saved_sp = tf->lr; /* x64: the frame-carried user %rsp */
  if (stack) tf->lr = stack;
  int pid = process_fork(tf);
  tf->lr = saved_sp;
  if (slot >= 0) {
    l_fork_args[slot].flags = 0;
    l_fork_args[slot].ctid = 0;
    l_fork_args[slot].tls = 0;
    linux_ns_clone_abort(&l_fork_args[slot].ns_pre);
  }
  if (pid < 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EAGAIN;
    return 1;
  }
  if (flags & 0x00001000ULL /* L_CLONE_PIDFD */) {
    int pfd = file_pidfd_create(p, pid, 0);
    if (pfd >= 0) {
      int32_t fd32 = (int32_t)pfd;
      (void)l_copy_to_user(p, pidfd_uptr, &fd32, 4);
    }
  }
  struct process *ch = process_get_pcb(pid);
  int ret_pid = ch ? linux_ns_vpid_in_caller(p, ch) : pid;
  if (ret_pid <= 0) ret_pid = pid;
  if ((flags & CLONE_PARENT_SETTID) && ptid) {
    uint32_t v = (uint32_t)ret_pid;
    (void)l_copy_to_user(p, ptid, &v, 4);
  }
  tf->regs[0] = (uint64_t)ret_pid;
  return 1;
}

/* ---- clone(2): Linux's flag rules, then one of four routes --------------
 *
 * C1-thr (docs/cp-thr.md §1).  The flag words the target userland passes:
 *
 *   glibc 2.31 pthread_create   0x003D0F00  VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|
 *                                           SETTLS|PARENT_SETTID|CHILD_CLEARTID
 *                                           (libpthread-2.31.so: mov $0x3d0f00,%edx)
 *   musl 1.2.5 pthread_create   0x007D0F00  the same + DETACHED
 *   glibc 2.31 fork()           0x01200011  CHILD_SETTID|CHILD_CLEARTID|SIGCHLD
 *   glibc 2.31 posix_spawn      0x00004111  VM|VFORK|SIGCHLD, own stack
 *                                           (libc-2.31.so: mov $0x4111,%edx)
 *   vfork(2) = syscall 58       == VM|VFORK|SIGCHLD on the caller's stack
 *
 * Wine 11.0 creates threads with pthread_create, processes with fork()
 * (server/request.c, ntdll/unix/process.c) and posix_spawn (ntdll/unix/
 * loader.c build_path_and_exec, which relies on posix_spawn's ENOENT to try
 * the next wineserver path -- so posix_spawn must report the child's exec
 * failure, which glibc does through memory the child SHARES).
 *
 * Linux's refusals come first, in copy_process()'s order, so the errno is
 * Linux's; then the shapes this kernel cannot express get EINVAL with an
 * [LCOMPAT] row (docs/cp-thr.md lists them; Linux would accept them). */
#define L_CLONE_CSIGNAL 0xffULL
#define L_CLONE_PIDFD 0x00001000ULL
#define L_CLONE_PTRACE 0x00002000ULL
#define L_CLONE_VFORK 0x00004000ULL
#define L_CLONE_PARENT 0x00008000ULL
#define L_CLONE_NEWNS 0x00020000ULL
#define L_CLONE_UNTRACED 0x00800000ULL
#define L_CLONE_NEWCGROUP 0x02000000ULL
#define L_CLONE_NEWUTS 0x04000000ULL
#define L_CLONE_NEWIPC 0x08000000ULL
#define L_CLONE_NEWUSER 0x10000000ULL
#define L_CLONE_NEWPID 0x20000000ULL
#define L_CLONE_NEWNET 0x40000000ULL
#define L_CLONE_IO 0x80000000ULL
#define L_CLONE_NS_ANY                                                         \
  (L_CLONE_NEWNS | L_CLONE_NEWCGROUP | L_CLONE_NEWUTS | L_CLONE_NEWIPC |       \
   L_CLONE_NEWUSER | L_CLONE_NEWPID | L_CLONE_NEWNET)
#define L_TASK_SIZE_MAX 0x00007FFFFFFFF000ULL

/* Linux's own EINVAL/EPERM rules (kernel/fork.c copy_process + kernel_clone,
   arch/x86 copy_thread's CLONE_SETTLS).  0 = Linux would go on. */
static int l_clone_linux_check(uint64_t flags, uint64_t tls, int is_clone3) {
  if ((flags & (L_CLONE_NEWNS | CLONE_FS)) == (L_CLONE_NEWNS | CLONE_FS))
    return -EINVAL;
  if ((flags & (L_CLONE_NEWUSER | CLONE_FS)) == (L_CLONE_NEWUSER | CLONE_FS))
    return -EINVAL;
  if ((flags & CLONE_SIGHAND) && (flags & L_CLONE_NEWUSER))
    return -EINVAL;
  if ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND))
    return -EINVAL;
  if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM))
    return -EINVAL;
  if ((flags & CLONE_THREAD) && (flags & (L_CLONE_NEWUSER | L_CLONE_NEWPID)))
    return -EINVAL;
  if ((flags & L_CLONE_CLEAR_SIGHAND) && (flags & CLONE_SIGHAND))
    return -EINVAL;
  if (flags & L_CLONE_PIDFD) {
    if (flags & (CLONE_DETACHED | CLONE_THREAD))
      return -EINVAL;
    /* legacy clone stores the pidfd through parent_tid, so both cannot coexist */
    if (!is_clone3 && (flags & CLONE_PARENT_SETTID))
      return -EINVAL;
  }
  if (is_clone3 && (flags & (CLONE_THREAD | CLONE_SIGHAND)) &&
      (flags & L_CLONE_CSIGNAL) != 0)
    return -EINVAL;
  if ((flags & CLONE_SETTLS) && tls >= L_TASK_SIZE_MAX)
    return -EPERM;
  return 0;
}

static void l_clone_refuse_row(uint64_t flags, const char *why) {
  static int rows;
  if (rows >= 8)
    return;
  rows++;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[LCOMPAT] clone refused flags=");
  kl_hex(&kl, (unsigned long)flags);
  kl_s(&kl, " (");
  kl_s(&kl, why);
  kl_s(&kl, ")\n");
  kl_emit(&kl);
}

/* One bounded row when a process clone's CLONE_FILES is approximated with a
   fork-copied fd table (see l_thr_clone_common). */
static void l_clone_forkcopy_row(uint64_t flags) {
  static int rows;
  if (rows >= 8)
    return;
  rows++;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[LCOMPAT] clone CLONE_FILES -> fork-copy flags=");
  kl_hex(&kl, (unsigned long)flags);
  kl_s(&kl, "\n");
  kl_emit(&kl);
}

/* The parent half of CLONE_VFORK: park the CALLING thread until the child
 * execs or exits (process_vfork_release).  The park is a REWOUND syscall: the
 * thread re-executes its `syscall` with rax = this private number, so a
 * spurious wake (process_wake_all, a signal ending the park) simply parks it
 * again -- it can never return to user code while the child still runs in
 * its memory.  Linux likewise holds handlers off until the vfork completes.
 * Once released, the re-executed syscall answers the child's pid, the value
 * clone/vfork return in the parent.  A user program calling the number
 * itself gets -ENOSYS (vfork_ret is 0 outside a vfork). */
#define L_SYS_HOS_VFORK_WAIT 0x7F00

static int l_thr_vfork_wait(struct process *p, struct trap_frame *tf) {
  uint64_t f = spinlock_acquire_irqsave(&proc_lock);
  if (p->vfork_ret <= 0) {
    spinlock_release_irqrestore(&proc_lock, f);
    tf->regs[0] = (uint64_t)(int64_t)-ENOSYS;
    return 1;
  }
  if (p->vfork_child == 0 || (p->state == PROC_STATE_EXITED || p->state == PROC_STATE_THREAD_DONE)) {
    /* released -- or killed meanwhile: never re-park a dead task */
    int r = p->vfork_ret;
    p->vfork_ret = 0;
    spinlock_release_irqrestore(&proc_lock, f);
    tf->regs[0] = (uint64_t)r;
    return 1;
  }
  tf->regs[0] = L_SYS_HOS_VFORK_WAIT;
  if ((tf->cs & 3) == 3)
    tf->elr -= 2; /* back onto the 2-byte `syscall` */
  p->sig_park_kind = 2; /* rewound: a signal wake re-executes, never EINTR */
  p->sig_park_nr = 0;
  p->wake_ms = 0;
  p->park_since_ms = timer_get_ms();
  p->state = PROC_STATE_BLOCKED;
  spinlock_release_irqrestore(&proc_lock, f);
  save_context(p, tf);
  schedule(tf, 0);
  return 1;
}

extern int process_fork_vfork_copy(struct trap_frame *tf);

static int l_thr_vfork(struct process *p, struct trap_frame *tf, uint64_t flags,
                       uint64_t stack, uint64_t ptid, uint64_t ctid,
                       uint64_t tls, uint64_t pidfd_uptr) {
  extern int file_pidfd_create(struct process *cur, int target_pid, int fl);
  if (flags & L_CLONE_PIDFD) {
    if (!pidfd_uptr || !l_user_ok(p, pidfd_uptr, 4, 1)) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
    struct process *pg = process_group(p);
    if (!pg || pg->num_open_fds >= MAX_OPEN_FDS) {
      tf->regs[0] = (uint64_t)(int64_t)-EMFILE;
      return 1;
    }
  }
  int slot = (p && p->pid > 0 && p->pid < MAX_PROCESSES) ? p->pid : -1;
  if (slot >= 0) {
    int npre = linux_ns_clone_prepare(p, flags, &l_fork_args[slot].ns_pre);
    if (npre != 0) {
      tf->regs[0] = (uint64_t)(int64_t)npre;
      return 1;
    }
    l_fork_args[slot].flags = flags;
    l_fork_args[slot].ctid = ctid;
    l_fork_args[slot].tls = tls;
  }
  uint64_t saved_sp = tf->lr; /* x64: the frame-carried user %rsp */
  if (stack) tf->lr = stack;  /* 0 = vfork(2): the child shares this stack */
  int pid = (flags & CLONE_VM) ? process_fork_vm(tf) : process_fork_vfork_copy(tf);
  tf->lr = saved_sp;
  if (slot >= 0) {
    l_fork_args[slot].flags = 0;
    l_fork_args[slot].ctid = 0;
    l_fork_args[slot].tls = 0;
    linux_ns_clone_abort(&l_fork_args[slot].ns_pre);
  }
  if (pid < 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EAGAIN;
    return 1;
  }
  if (flags & L_CLONE_PIDFD) {
    int pfd = file_pidfd_create(p, pid, 0);
    if (pfd >= 0) {
      int32_t fd32 = (int32_t)pfd;
      (void)l_copy_to_user(p, pidfd_uptr, &fd32, 4);
    }
  }
  struct process *ch = process_get_pcb(pid);
  int ret_pid = ch ? linux_ns_vpid_in_caller(p, ch) : pid;
  if (ret_pid <= 0) ret_pid = pid;
  if (ret_pid != pid) {
    uint64_t vf = spinlock_acquire_irqsave(&proc_lock);
    if (p->vfork_ret == pid) p->vfork_ret = ret_pid;
    spinlock_release_irqrestore(&proc_lock, vf);
  }
  if ((flags & CLONE_PARENT_SETTID) && ptid) {
    uint32_t v = (uint32_t)ret_pid;
    (void)l_copy_to_user(p, ptid, &v, 4);
  }
  return l_thr_vfork_wait(p, tf);
}

/* vfork(58) is clone(CLONE_VM|CLONE_VFORK|SIGCHLD, 0): glibc's vfork() pops
   its return address before the syscall exactly because the child runs on
   this same stack while the parent waits. */
static int l_thr_vfork58(struct process *p, struct trap_frame *tf) {
  return l_thr_vfork(p, tf, CLONE_VM | L_CLONE_VFORK | L_SIGCHLD, 0, 0, 0, 0,
                     0);
}

static int l_thr_clone_common(struct process *p, struct trap_frame *tf,
                              uint64_t flags, uint64_t exit_sig, uint64_t stack,
                              uint64_t ptid, uint64_t ctid, uint64_t tls,
                              uint64_t pidfd_uptr, int is_clone3) {
  int lr = l_clone_linux_check(flags, tls, is_clone3);
  if (lr) {
    tf->regs[0] = (uint64_t)(int64_t)lr;
    return 1;
  }
  /* Accepted as no-ops: ptrace bookkeeping and the io context have no
     meaning here; SYSVSEM's semundo list does not exist (no SysV sems). */
  uint64_t f = flags & ~(L_CLONE_PTRACE | L_CLONE_UNTRACED | L_CLONE_IO);
  uint64_t ns_supported =
      L_CLONE_NEWUSER | L_CLONE_NEWPID | L_CLONE_NEWNET | L_CLONE_NEWNS;
  uint64_t ns_unsupported = L_CLONE_NS_ANY & ~ns_supported;
  if (f & (ns_unsupported | L_CLONE_PARENT)) {
    l_clone_refuse_row(flags, "unsupported namespace/CLONE_PARENT");
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }

  if (f & CLONE_THREAD) {
    /* A thread shares the group's cwd and fd table (both are group state
       here), so a thread asking for its own copies cannot be expressed. */
    if ((f & (CLONE_FS | CLONE_FILES)) != (CLONE_FS | CLONE_FILES)) {
      l_clone_refuse_row(flags, "thread without CLONE_FS|CLONE_FILES");
      tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
      return 1;
    }
    if (f & ns_supported) {
      l_clone_refuse_row(flags, "thread with namespace flags");
      tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
      return 1;
    }
    long r = (long)process_clone(p, tf, (f & 0xffffffffULL) & ~L_CLONE_CSIGNAL,
                                 stack, ptid, ctid, tls);
    if (r > 0) {
      struct process *thr = process_get_pcb((int)r);
      int vr = thr ? linux_ns_vpid_in_caller(p, thr) : (int)r;
      if (vr > 0 && vr != (int)r) {
        r = vr;
        if ((f & CLONE_PARENT_SETTID) && ptid) {
          uint32_t v = (uint32_t)vr;
          (void)l_copy_to_user(p, ptid, &v, 4);
        }
        if ((f & CLONE_CHILD_SETTID) && ctid) {
          uint32_t v = (uint32_t)vr;
          (void)l_copy_to_user(p, ctid, &v, 4);
        }
      }
    }
    {
      static int clone_reports;
      if (clone_reports < SIGTR(5)) {
        clone_reports++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[LCOMPAT] clone flags=");
        kl_hex(&kl, (unsigned long)flags);
        kl_s(&kl, " stack=");
        kl_hex(&kl, stack);
        kl_s(&kl, " tls=");
        kl_hex(&kl, tls);
        kl_s(&kl, " -> ");
        kl_i(&kl, r);
        kl_s(&kl, "\n");
        kl_emit(&kl);
      }
    }
    tf->regs[0] = (uint64_t)(int64_t)r;
    return 1;
  }
  if (f & CLONE_SIGHAND) {
    /* VM|SIGHAND without THREAD (LinuxThreads): handlers live on the group
       anchor, so two processes cannot share one table. */
    l_clone_refuse_row(flags, "CLONE_SIGHAND without CLONE_THREAD");
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  uint64_t procbits = CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID |
                      CLONE_PARENT_SETTID | CLONE_DETACHED | CLONE_SYSVSEM |
                      CLONE_SETTLS | L_CLONE_PIDFD | L_CLONE_CLEAR_SIGHAND |
                      ns_supported;
  if ((exit_sig != L_SIGCHLD && exit_sig != 0) ||
      (f & ~(L_CLONE_CSIGNAL | procbits | CLONE_VM | L_CLONE_VFORK | CLONE_FS |
             CLONE_FILES))) {
    l_clone_refuse_row(flags, "process clone needs exit signal SIGCHLD or 0");
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  if (f & CLONE_FILES) {
    /* A separate process sharing its parent's fd table is not expressible
       with group-owned fd tables.  Linux's CLONE_FILES on a non-VM process
       clone (Chromium/CEF ForkWithFlags: CLONE_FS|CLONE_FILES|CLONE_UNTRACED)
       still expects the child to inherit the current descriptors; process_fork
       copies the fd table at clone time, so fall back to that copy.  The child
       then has an independent fd table (later opens/closes are not shared) --
       an acceptable divergence for a fork+exec helper, and far better than
       EINVAL that makes Chromium retry its whole launch path. */
    l_clone_forkcopy_row(flags);
    f &= ~CLONE_FILES;
  }
  int ns_pre = linux_ns_clone_preflight(p, f);
  if (ns_pre != 0) {
    tf->regs[0] = (uint64_t)(int64_t)ns_pre;
    return 1;
  }
  if (f & L_CLONE_VFORK)
    return l_thr_vfork(p, tf, f, stack, ptid, ctid, tls, pidfd_uptr);
  if (f & CLONE_VM) {
    /* CLONE_VM without VFORK: a process running concurrently in our memory.
       Only the vfork form (caller suspended) can borrow an AS safely. */
    l_clone_refuse_row(flags, "CLONE_VM process without CLONE_VFORK");
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  /* cp/sys + C2 + C6b: a fork-shaped clone (with optional PIDFD,
     CLONE_CLEAR_SIGHAND, CLONE_SETTLS, and CLONE_NEWUSER/PID/NET). */
  return l_thr_fork(p, tf, f, stack, ptid, ctid, tls, pidfd_uptr);
}

static int l_thr_clone(struct process *p, struct trap_frame *tf) {
  /* Linux's legacy clone reads the low 32 bits only (lower_32_bits()). */
  uint64_t flags = l_arg(tf, 0) & 0xffffffffULL;
  uint64_t stack = l_arg(tf, 1);
  uint64_t ptid = l_arg(tf, 2);
  uint64_t ctid = l_arg(tf, 3);
  uint64_t tls = l_arg(tf, 4); /* r8 -- Linux's 5th clone argument */
  uint64_t pidfd_uptr = (flags & L_CLONE_PIDFD) ? ptid : 0;
  return l_thr_clone_common(p, tf, flags, flags & L_CLONE_CSIGNAL, stack, ptid,
                            ctid, tls, pidfd_uptr, 0);
}

/* fork(57) is clone(SIGCHLD, 0): routing through l_thr_clone_common ensures
   child PID-namespace vpid translation and dead-pidns preflight (-ENOMEM). */
static int l_thr_fork57(struct process *p, struct trap_frame *tf) {
  return l_thr_clone_common(p, tf, L_SIGCHLD, L_SIGCHLD, 0, 0, 0, 0, 0, 0);
}

/* Gate C1/C2 + C6b: clone3(435) — struct clone_args (64..88+ bytes).
 * Supports glibc 2.41 pthread_create/posix_spawn, Chromium base::LaunchProcess
 * (CLONE_PIDFD, CLONE_CLEAR_SIGHAND), and sandbox CLONE_NEWUSER/PID/NET. */
struct l_clone3_args {
  uint64_t flags;
  uint64_t pidfd;
  uint64_t child_tid;
  uint64_t parent_tid;
  uint64_t exit_signal;
  uint64_t stack;
  uint64_t stack_size;
  uint64_t tls;
  uint64_t set_tid;
  uint64_t set_tid_size;
  uint64_t cgroup;
};

static int l_thr_clone3(struct process *p, struct trap_frame *tf) {
  uint64_t uargs = l_arg(tf, 0);
  uint64_t size = l_arg(tf, 1);
  if (size < 64) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  if (size > 4096) {
    tf->regs[0] = (uint64_t)(int64_t)-E2BIG;
    return 1;
  }
  struct l_clone3_args ca;
  uint8_t *zb = (uint8_t *)&ca;
  for (unsigned i = 0; i < sizeof ca; i++) zb[i] = 0;
  uint64_t cpy = size < sizeof(ca) ? size : sizeof(ca);
  if (l_copy_from_user(p, &ca, uargs, cpy) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return 1;
  }
  /* Per Linux copy_struct_from_user: trailing bytes past sizeof(ca) must be 0. */
  if (size > sizeof(ca)) {
    uint8_t extra[64];
    uint64_t off = sizeof(ca);
    while (off < size) {
      uint64_t take = (size - off) < sizeof(extra) ? (size - off) : sizeof(extra);
      if (l_copy_from_user(p, extra, uargs + off, take) != 0) {
        tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
        return 1;
      }
      for (uint64_t i = 0; i < take; i++) {
        if (extra[i] != 0) {
          tf->regs[0] = (uint64_t)(int64_t)-E2BIG;
          return 1;
        }
      }
      off += take;
    }
  }
  if ((ca.flags & L_CLONE_CSIGNAL) != 0 || ca.exit_signal > 64ULL ||
      ca.set_tid_size != 0 || (ca.flags & L_CLONE_INTO_CGROUP) ||
      ca.cgroup != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  if ((ca.flags & ~(0xffffffffULL | L_CLONE_CLEAR_SIGHAND)) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  if ((ca.stack != 0 && ca.stack_size == 0) ||
      (ca.stack == 0 && ca.stack_size != 0)) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  if (ca.stack != 0 && ca.stack + ca.stack_size < ca.stack) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  uint64_t top_sp = ca.stack ? (ca.stack + ca.stack_size) : 0;
  return l_thr_clone_common(p, tf, ca.flags | (ca.exit_signal & L_CLONE_CSIGNAL),
                            ca.exit_signal, top_sp, ca.parent_tid, ca.child_tid,
                            ca.tls, ca.pidfd, 1);
}

/* exit(60) is THREAD exit, not process exit: glibc's start_thread ends with
   __exit(0) after the routine returns, and a plain SYS_EXIT here would tear
   down the whole group on the first thread that finished.  (exit_group(231)
   keeps the group meaning and stays on the legacy path.) */
static int l_thr_exit(struct process *p, struct trap_frame *tf) {
  if (p) {
    struct process *grp = process_group(p);
    if (grp && grp->live_threads <= 1) {
      linux_ns_on_exit(grp);
      linux_seccomp_on_exit(grp);
    } else {
      linux_seccomp_on_exit(p);
    }
  }
  process_thread_exit(tf, l_arg(tf, 0));
  return 1; /* not reached */
}

/* exit_group(231): the WHOLE group, from any thread.  C1-thr: it used to
   fall through to the native SYS_EXIT, whose GB-021 carve-out treats exit
   from a Linux-ABI *thread* as a thread exit (for musl's exit(60)) -- so a
   worker's exit_group(42) ended only the worker and the group lived on
   (linux_probe_thr G1: the leader stayed parked; the parent's waitpid
   timed out).  exit(60) keeps its thread meaning via l_thr_exit above. */
static int l_thr_exit_group(struct process *p, struct trap_frame *tf) {
  if (p) {
    struct process *grp = process_group(p);
    linux_ns_on_exit(grp);
    linux_seccomp_on_exit(grp);
  }
  tf->regs[0] = (uint64_t)(int64_t)(int)l_arg(tf, 0);
  process_exit(tf);
  return 1; /* not reached */
}

/* ---- futex ------------------------------------------------------------- */

/* Read the futex word through the caller's address space.  The page is
   materialized first (vm_touch), then read directly -- the same model
   process_futex uses, valid because the trap's CR3 is still the caller's. */
static int l_futex_word(struct process *p, uint64_t uaddr, uint32_t *out) {
  if (uaddr & 3)
    return -EINVAL;
  if (vm_range_ok(p, uaddr, 4, 0) != 0)
    return -EFAULT;
  *out = *(volatile uint32_t *)uaddr;
  return 0;
}

static void l_futex_resolve_key(struct process *p, int op, uint64_t uaddr,
                                struct addr_space **key_as,
                                uint64_t *key_uaddr) {
  if (!(op & L_FUTEX_PRIVATE_FLAG) && !(uaddr & 3)) {
    uint64_t spa = vm_futex_shared_phys(p, uaddr);
    if (spa) {
      *key_as = 0;
      *key_uaddr = spa;
      return;
    }
  }
  *key_as = p->as;
  *key_uaddr = uaddr;
}

static int l_thr_futex(struct process *p, struct trap_frame *tf) {
  uint64_t uaddr = l_arg(tf, 0);
  int op = (int)l_arg(tf, 1);
  uint32_t val = (uint32_t)l_arg(tf, 2);
  uint64_t utime = l_arg(tf, 3);
  int cmd = op & L_FUTEX_CMD_MASK;
  int realtime = (op & L_FUTEX_CLOCK_REALTIME) != 0;
  struct addr_space *as = p->as;
  uint64_t key_uaddr = uaddr;
  if (cmd == L_FUTEX_WAIT || cmd == L_FUTEX_WAIT_BITSET ||
      cmd == L_FUTEX_WAKE || cmd == L_FUTEX_WAKE_BITSET ||
      cmd == L_FUTEX_REQUEUE || cmd == L_FUTEX_CMP_REQUEUE) {
    l_futex_resolve_key(p, op, uaddr, &as, &key_uaddr);
  }
  int64_t timeout_ms = -1;
  int64_t timeout_us = -1; /* C1-k6: the precise park deadline */

  switch (cmd) {
  case L_FUTEX_WAIT:
  case L_FUTEX_WAIT_BITSET: {
    uint32_t bitset = L_FUTEX_BITSET_MATCH_ANY;
    int absolute = (cmd == L_FUTEX_WAIT_BITSET);
    if (cmd == L_FUTEX_WAIT_BITSET) {
      /* The 6th argument is the bitset; 0 means "match anything". */
      bitset = (uint32_t)l_arg(tf, 5);
      if (bitset == 0) {
        tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
        return 1;
      }
    }
    if (utime) {
      int64_t ms = 0;
      int64_t us = 0;
      int r = l_fx_ts_us(p, utime, &us);
      if (r != 0) {
        tf->regs[0] = (uint64_t)(int64_t)r;
        return 1;
      }
      ms = (us + 999) / 1000;
      if (absolute) {
        /* FUTEX_WAIT_BITSET takes an ABSOLUTE time.  WHICH clock is named by
           FUTEX_CLOCK_REALTIME in the op word, and the two clocks are not the
           same number here: CLOCK_REALTIME is boot-anchored to the RTC epoch
           (hb_clock_realtime_ms, ~1.7e12 ms) while timer_get_ms() is uptime
           (~1e5 ms).  Subtracting uptime from an absolute REALTIME deadline
           produced ~1.7e12 ms, saturated by l_timespec_to_ms's 1e8 clamp -- a
           10 ms sem_timedwait became 27.8 hours.  Measured: Boehm's
           GC_suspend_all waits 10 ms for a stop-the-world ack and CONTINUES on
           timeout; with the timeout inflated to 1e8 ms the collector never
           resumes, so the world stays stopped and the game parks for ever on
           GC_suspend_ack_sem. */
        /* C1-k6: in microseconds, against the same two clocks. */
        extern uint64_t hb_clock_realtime_us(void);
        int64_t now_us = realtime ? (int64_t)hb_clock_realtime_us()
                                  : (int64_t)timer_get_us();
        us -= now_us;
        if (us < 0)
          us = 0;
      }
      if (us > 100000000000LL)
        us = 100000000000LL; /* 27.8 h: a relative cap, after the subtraction */
      ms = (us + 999) / 1000;
      timeout_ms = ms;
      timeout_us = us;
      /* L52: a 5..60 s pool park that expires at once is a timeout-conversion
         bug; print the computed value once so the arithmetic is in the log. */
      if (timeout_ms > 1000) {
        static int ftmo_rows;
        if (ftmo_rows < 12) {
          ftmo_rows++;
          struct kline ktm;
          kl_init(&ktm);
          kl_s(&ktm, "[FTMO] pid=");
          kl_i(&ktm, p->pid);
          kl_s(&ktm, " cmd=");
          kl_i(&ktm, cmd);
          kl_s(&ktm, " abs=");
          kl_i(&ktm, absolute);
          kl_s(&ktm, " rt=");
          kl_i(&ktm, realtime);
          kl_s(&ktm, " to=");
          kl_i(&ktm, (long)timeout_ms);
          kl_s(&ktm, " now=");
          kl_i(&ktm, (long)(realtime ? (int64_t)hb_clock_realtime_ms()
                                    : (int64_t)timer_get_ms()));
          kl_c(&ktm, '\n');
          kl_emit(&ktm);
        }
      }
    }
    (void)realtime;

    uint32_t word = 0;
    int r = l_futex_word(p, uaddr, &word);
    if (r != 0) {
      tf->regs[0] = (uint64_t)(int64_t)r;
      return 1;
    }
    int slot = l_thr_slot_of(p, 1);
    if (slot < 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EAGAIN;
      return 1;
    }

    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    /* C1-thr: a kill (process_kill_group_sig / exit_group) that lands while
       this thread is still inside the syscall has already made it EXITED or
       THREAD_DONE.  Parking would overwrite that with FUTEX and resurrect a
       dead task: measured, linux_probe_thr R3 -- a SIGKILLed child parked
       again, its exit was never reaped and waitpid timed out.  Leave the
       state alone; the trap exit's schedule() drops the dead task. */
    if (p->state == PROC_STATE_EXITED || p->state == PROC_STATE_THREAD_DONE ||
        p->state == PROC_STATE_FREE) {
      spinlock_release_irqrestore(&proc_lock, flags);
      tf->regs[0] = (uint64_t)(int64_t)-EINTR;
      return 1;
    }
    /* Compare under the lock: the waker cannot slip between the compare and
       the park, so no wakeup is lost.  C1-k7: count this waiter in its
       bucket first (a full barrier), for the WAKE fast path above. */
    uint32_t fxb = l_fx_hash(as, key_uaddr);
    __atomic_add_fetch(&l_fx_cnt[fxb], 1u, __ATOMIC_SEQ_CST);
    if (*(volatile uint32_t *)uaddr != val) {
      __atomic_sub_fetch(&l_fx_cnt[fxb], 1u, __ATOMIC_SEQ_CST);
      spinlock_release_irqrestore(&proc_lock, flags);
      tf->regs[0] = (uint64_t)(int64_t)-EAGAIN;
      return 1;
    }
    /* M6/L33: Linux's futex_wait_queue_me() checks signal_pending() before it
       sleeps and answers -EINTR when a signal the thread would take is
       already pending.  Without this, a suspend signal that lands between the
       last user instruction and the park is slept through (measured: the 8th
       SIGPWR with the thread in state FUTEX, no [RT]).  The signal itself is
       delivered at this syscall's trap exit, i.e. before user code sees the
       -EINTR return. */
    {
      int sig = linux_compat_sig_deliverable(p);
      if (sig) {
        __atomic_sub_fetch(&l_fx_cnt[fxb], 1u, __ATOMIC_SEQ_CST);
        spinlock_release_irqrestore(&proc_lock, flags);
        {
          static int eintr_rows;
          if (eintr_rows < 16) {
            eintr_rows++;
            struct kline kl;
            kl_init(&kl);
            kl_s(&kl, "[FB] tid=");
            kl_i(&kl, p->pid);
            kl_s(&kl, " key=");
            kl_hex(&kl, uaddr);
            kl_s(&kl, " sig=");
            kl_i(&kl, sig);
            kl_s(&kl, " pend=");
            kl_hex(&kl, (unsigned long)p->sig_pending);
            kl_s(&kl, " mask=");
            kl_hex(&kl, (unsigned long)linux_compat_sigmask_get(p));
            kl_s(&kl, " -> EINTR before park\n");
            kl_emit(&kl);
          }
        }
        tf->regs[0] = (uint64_t)(int64_t)-EINTR;
        return 1;
      }
    }
    if (timeout_ms == 0) {
      __atomic_sub_fetch(&l_fx_cnt[fxb], 1u, __ATOMIC_SEQ_CST);
      spinlock_release_irqrestore(&proc_lock, flags);
      {
        struct futex_ev ev = {0};
        ev.op = FTR_WAIT;
        ev.pid = p->pid;
        ev.as = (uint64_t)(uintptr_t)as;
        ev.uaddr = uaddr;
        ev.val = val;
        ev.bitset = bitset;
        ev.timeout_ms = 0;
        ev.res = -ETIMEDOUT;
        futex_trace_note(&ev);
      }
      tf->regs[0] = (uint64_t)(int64_t)-ETIMEDOUT;
      return 1;
    }
    p->futex_uaddr = key_uaddr;
    p->futex_phys = (as == 0) ? key_uaddr : 0;
    proc_set_deadline_us(p, (timeout_us < 0) ? 0 : timer_get_us() + (uint64_t)timeout_us);
    if ((p->pid == 4 || p->pid == 27) && timeout_ms < 0) {
      /* M6/L44: the infinite park is the one that must be broken by somebody
         else; a timed park breaks itself.  One row per park (capped) records
         the key, the expected value, and the stack words that name the
         wrapper that issued it, so "which wait is this" needs no inference
         from a later stack dump. */
      static int park_rows;
      if (park_rows < 16) {
        park_rows++;
        struct kline kp;
        kl_init(&kp);
        kl_s(&kp, "[PARK] pid=");
        kl_i(&kp, p->pid);
        kl_s(&kp, " key=");
        kl_hex(&kp, (unsigned long)uaddr);
        kl_s(&kp, " val=");
        kl_hex(&kp, (unsigned long)val);
        kl_s(&kp, " to=-1 bitset=");
        kl_hex(&kp, bitset);
        kl_s(&kp, " rip=");
        kl_hex(&kp, (unsigned long)tf->elr);
        for (int w = 0; w < 3; w++) {
          uint64_t v = 0;
          if (l_copy_from_user(p, &v, p->context[33] + (uint64_t)w * 8, 8) != 0)
            break;
          kl_s(&kp, " s");
          kl_i(&kp, w);
          kl_s(&kp, "=");
          kl_hex(&kp, (unsigned long)v);
        }
        kl_c(&kp, '\n');
        kl_emit(&kp);
      }
    }
    p->sig_park_nr = (p->abi_flags & PROC_FLAG_LINUX_IA32)
                         ? (uint16_t)(uint32_t)tf->regs[0]
                         : (uint16_t)L_SYS_futex; /* restart-on-SA_RESTART identity */
#ifdef RW_FUTXW
    futxw_wait(p, uaddr, val, (timeout_ms < 0) ? -1 : timeout_ms);
#endif
    p->context[0] = 0; /* resume value: 0 on wake */
    tf->regs[0] = 0;
    p->park_since_ms = timer_get_ms();
    p->state = PROC_STATE_FUTEX; /* save-set member: context is saved */
    l_fx_key_set(&l_thr[slot], as, key_uaddr);
    __atomic_sub_fetch(&l_fx_cnt[fxb], 1u, __ATOMIC_SEQ_CST); /* the pre-count */
    l_thr[slot].bitset = bitset;
    l_thr[slot].waits++;
#ifdef RW_CWV
    {
      struct cwv_key *ck = cwv_key(as, uaddr, 1);
      l_thr[slot].park_seq = cwv_note(ck, 'W', p->pid, val, 0);
    }
#endif
    {
      /* The park itself: this row plus the absence of a later WAKE on the
         same key is the whole lost-wakeup diagnosis. */
      struct futex_ev ev = {0};
      ev.op = (cmd == L_FUTEX_WAIT_BITSET) ? FTR_WAITBITSET : FTR_WAIT;
      ev.pid = p->pid;
      ev.as = (uint64_t)(uintptr_t)as;
      ev.uaddr = uaddr;
      ev.val = val;
      ev.bitset = bitset;
      ev.timeout_ms = timeout_ms;
      ev.res = 0;
      ev.rip = tf->elr;
      {
        struct process *grp = process_group(p);
        ev.pend = p->sig_pending | (grp != p ? grp->sig_pending : 0);
      }
      futex_trace_note(&ev);
    }
    spinlock_release_irqrestore(&proc_lock, flags);
    schedule(tf, 0);
    return 1; /* not reached: resume re-enters user space via context[0] */
  }

  case L_FUTEX_WAKE:
  case L_FUTEX_WAKE_BITSET: {
    uint32_t bitset = L_FUTEX_BITSET_MATCH_ANY;
    if (cmd == L_FUTEX_WAKE_BITSET) {
      bitset = (uint32_t)l_arg(tf, 5);
      if (bitset == 0) {
        tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
        return 1;
      }
    }
    if ((int32_t)val < 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
      return 1;
    }
#if !defined(RW_FUTXW) && !defined(RW_CWV)
    /* C1-k7: nobody counted on this word's bucket -> nobody to wake (see
       l_fx_cnt).  The fence orders the caller's store to the word before
       the count is read.  Skip fast-return for shared futexes (as == NULL)
       so native process_futex waiters parked on futex_phys are checked too. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (as != 0 &&
        __atomic_load_n(&l_fx_cnt[l_fx_hash(as, key_uaddr)], __ATOMIC_SEQ_CST) == 0) {
      struct futex_ev ev = {0};
      ev.op = FTR_WAKE;
      ev.pid = p->pid;
      ev.rip = tf->elr;
      ev.as = (uint64_t)(uintptr_t)as;
      ev.uaddr = key_uaddr;
      ev.val = val;
      ev.bitset = bitset;
      ev.woke = 0;
      ev.woke_pid = -1;
      futex_trace_note(&ev);
      l_fx_fast_wakes++;
      tf->regs[0] = 0;
      return 1;
    }
#endif
#ifdef RW_FUTXW
    /* Snapshot the futex word OUTSIDE proc_lock: reading user memory takes the
       vm lock, which must never nest inside the scheduler lock. */
    uint32_t fx_pre = futxw_word(p, uaddr);
#endif
#ifdef RW_CWV
    uint32_t cwv_pre = 0;
    l_copy_from_user(p, &cwv_pre, uaddr, 4);
#endif
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    struct futex_ev ev = {0};
    ev.op = FTR_WAKE;
    ev.pid = p->pid;
    ev.rip = tf->elr;
#ifdef RW_FUTXW
    int fx_parked = futxw_waiters(as, key_uaddr);
#endif
    int woke = l_futex_wake_locked(as, key_uaddr, val, bitset, &ev);
    if (as == 0 && (uint32_t)woke < val) {
      /* Gate C2/C7: also wake native HobbyOS process_futex waiters parked
         on the same MAP_SHARED physical futex word (e.g. XHOBBY.BIN), using
         proc_live_mask instead of scanning all MAX_PROCESSES slots. */
      for (int wi = 0; wi < PROC_HINT_WORDS && (uint32_t)woke < val; wi++) {
        uint64_t lm = __atomic_load_n(&proc_live_mask[wi], __ATOMIC_ACQUIRE);
        while (lm && (uint32_t)woke < val) {
          int b = __builtin_ctzll(lm);
          lm &= lm - 1;
          int i = (wi << 6) + b;
          if (i >= MAX_PROCESSES) continue;
          struct process *m = process_get_pcb(i);
          if (!m || m->state != PROC_STATE_FUTEX) continue;
          if (m->futex_phys != key_uaddr || (m->abi_flags & PROC_FLAG_LINUX_ABI))
            continue;
          m->futex_uaddr = 0;
          m->futex_phys = 0;
          m->wake_ms = 0;
          m->context[0] = 0;
          proc_mark_ready(m);
          if (ev.nwoke < 4) {
            ev.woke_pids[ev.nwoke++] = m->pid;
          }
          woke++;
        }
      }
      ev.woke = woke;
      if (woke && ev.woke_pid < 0 && ev.nwoke > 0) ev.woke_pid = ev.woke_pids[0];
    }
#ifdef RW_CWV
    {
      struct cwv_key *ck = cwv_key(as, uaddr, 1);
      cwv_note(ck, 'K', p->pid, cwv_pre, woke);
    }
#endif
    spinlock_release_irqrestore(&proc_lock, flags);
    /* L52: do not leave the woken thread waiting for the next 100 Hz tick.
       C1-k6 round 2: one woken waiter takes the sync wake. */
    if (woke == 1 && ev.nwoke >= 1) {
      extern void sched_wake_sync(int idx);
      sched_wake_sync(ev.woke_pids[0]);
    } else if (woke > 0)
      (void)sched_kick_idle_cpus(woke);
#ifdef RW_FUTXW
    futxw_wake(p, uaddr, val, fx_parked, fx_pre, futxw_word(p, uaddr), woke,
               &ev, tf->elr);
#endif
    /* L54: every wake that lands within one condvar of the MAIN thread's park
       key.  d=0 is the exact word the thread is queued on and `woke` is the
       number this kernel actually dequeued; d=4 is the sibling group word
       (glibc chooses cond+0x28 or cond+0x2c), which is the one aliasing shape
       a key comparison at the handle cannot show.  Printed for wakes that
       found nobody too, because "wake on the right handle, wrong group word"
       is a defect, not a non-event. */
    {
      static int w4_rows;
      struct l_thr_slot *s4 = &l_thr[4];
      if (w4_rows < 300 && s4->used && s4->owner &&
          s4->owner->state == PROC_STATE_FUTEX && s4->uaddr) {
        long d = (long)(uaddr - s4->uaddr);
        if (d >= -0x40 && d <= 0x40) {
          w4_rows++;
          struct kline kw;
          kl_init(&kw);
          kl_s(&kw, "[FUTEX] wmain by=");
          kl_i(&kw, p->pid);
          kl_s(&kw, " op=");
          kl_i(&kw, cmd);
          kl_s(&kw, " key=");
          kl_hex(&kw, uaddr);
          kl_s(&kw, " main=");
          kl_hex(&kw, s4->uaddr);
          kl_s(&kw, " d=");
          kl_i(&kw, d);
          kl_s(&kw, " n=");
          kl_i(&kw, (long)val);
          kl_s(&kw, " woke=");
          kl_i(&kw, woke);
          kl_s(&kw, " t=");
          kl_i(&kw, (long)timer_get_ms());
          kl_c(&kw, '\n');
          kl_emit(&kw);
        }
      }
    }
    futex_trace_note(&ev);
    tf->regs[0] = (uint64_t)(int64_t)woke;
    return 1;
  }

  case L_FUTEX_REQUEUE:
  case L_FUTEX_CMP_REQUEUE: {
    /* Raw ABI (man FUTEX_CMP_REQUEUE.2const):
         futex(uaddr, op, val, val2, uaddr2, val3)
       val  = max waiters to WAKE on uaddr
       val2 = max waiters to REQUEUE onto uaddr2
       val3 = expected value at uaddr (CMP_REQUEUE only) */
    uint64_t uaddr2 = l_arg(tf, 4);
    uint32_t val2 = (uint32_t)l_arg(tf, 3);
    uint32_t val3 = (uint32_t)l_arg(tf, 5);
    if ((uaddr2 & 3) || vm_range_ok(p, uaddr2, 4, 1) != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
    struct addr_space *as2 = p->as;
    uint64_t key_uaddr2 = uaddr2;
    l_futex_resolve_key(p, op, uaddr2, &as2, &key_uaddr2);
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    if (cmd == L_FUTEX_CMP_REQUEUE && *(volatile uint32_t *)uaddr != val3) {
      spinlock_release_irqrestore(&proc_lock, flags);
      tf->regs[0] = (uint64_t)(int64_t)-EAGAIN;
      return 1;
    }
    struct futex_ev ev = {0};
    ev.op = FTR_REQUEUE;
    ev.pid = p->pid;
    ev.rip = tf->elr;
    ev.uaddr2 = key_uaddr2;
    int woke = l_futex_wake_locked(as, key_uaddr, val, L_FUTEX_BITSET_MATCH_ANY, &ev);
    int moved = l_futex_requeue_locked(as, key_uaddr, as2, key_uaddr2, val2);
    ev.res = moved;
    spinlock_release_irqrestore(&proc_lock, flags);
    if (woke + moved > 0)
      (void)sched_kick_idle_cpus(woke > 0 ? woke : 1);
    futex_trace_note(&ev);
    tf->regs[0] = (uint64_t)(int64_t)(woke + moved);
    return 1;
  }

  case L_FUTEX_LOCK_PI:
  case L_FUTEX_TRYLOCK_PI: {
    int r = l_futex_lock_pi(p, tf, cmd == L_FUTEX_TRYLOCK_PI);
    if (r != L_PI_PARKED)
      tf->regs[0] = (uint64_t)(int64_t)r;
    return 1; /* a parked waiter resumes via the handoff, rax = 0 */
  }

  case L_FUTEX_UNLOCK_PI:
    tf->regs[0] = (uint64_t)(int64_t)l_futex_unlock_pi(p, tf);
    return 1;

  case L_FUTEX_WAKE_OP:
  case L_FUTEX_WAIT_REQUEUE_PI:
  case L_FUTEX_CMP_REQUEUE_PI: {
    /* WAKE_OP is not used by glibc 2.31's sem_post (atomic + plain wake).
       WAIT_REQUEUE_PI / CMP_REQUEUE_PI are the condvar-on-PI-mutex path; glibc
       issues them only if a PI mutex is used with pthread_cond_wait.  Keep
       -ENOSYS until a boot shows one (the rows below are that measurement);
       an ENOSYS there is returned to pthread_cond_wait, not fatal. */
    static uint32_t pi_seen[32];
    int c = (cmd >= 0 && cmd < 32) ? cmd : 31;
    uint32_t n = ++pi_seen[c];
    if (n <= 8 || n == 100 || n == 1000) {
      uint32_t w = 0;
      int wr = l_futex_word(p, uaddr, &w);
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[FUTEX] PI-enosys cmd=");
      kl_i(&kl, cmd);
      kl_s(&kl, " n=");
      kl_i(&kl, (long)n);
      kl_s(&kl, " pid=");
      kl_i(&kl, p->pid);
      kl_s(&kl, " key=");
      kl_hex(&kl, (unsigned long)uaddr);
      kl_s(&kl, " word=");
      if (wr == 0)
        kl_hex(&kl, (unsigned long)w);
      else
        kl_s(&kl, "<bad>");
      kl_s(&kl, " rip=");
      kl_hex(&kl, (unsigned long)tf->elr);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
    tf->regs[0] = (uint64_t)(int64_t)-ENOSYS;
    return 1;
  }

  default:
    tf->regs[0] = (uint64_t)(int64_t)-ENOSYS;
    return 1;
  }
}

/* ---- robust list ------------------------------------------------------- */

static int l_thr_set_robust_list(struct process *p, struct trap_frame *tf) {
  uint64_t head = l_arg(tf, 0);
  uint64_t len = l_arg(tf, 1);
  int slot = l_thr_slot_of(p, 1);
  if (slot < 0)
    return 0;
  if (len != 24) { /* sizeof(struct robust_list_head) */
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  l_thr[slot].robust_head = head;
  l_thr[slot].robust32 = 0;
  tf->regs[0] = 0;
  return 1;
}

static int l_thr_get_robust_list(struct process *p, struct trap_frame *tf) {
  int32_t pid = (int32_t)l_arg(tf, 0);
  uint64_t uhead = l_arg(tf, 1);
  uint64_t ulen = l_arg(tf, 2);
  struct process *t = 0;
  if (pid == 0)
    t = current_process();
  else if (pid > 0 && pid < MAX_PROCESSES)
    t = process_get_pcb(pid);
  if (!t) {
    tf->regs[0] = (uint64_t)(int64_t)-ESRCH;
    return 1;
  }
  /* Same-process only: no ptrace, so a foreign tid is not inspectable. */
  if (process_group(t)->pid != process_group(p)->pid) {
    tf->regs[0] = (uint64_t)(int64_t)-EPERM;
    return 1;
  }
  int slot = l_thr_slot_of(t, 0);
  uint64_t head = slot >= 0 ? l_thr[slot].robust_head : 0;
  uint64_t len = 24;
  if (uhead && l_copy_to_user(p, uhead, &head, 8) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return 1;
  }
  if (ulen && l_copy_to_user(p, ulen, &len, 8) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return 1;
  }
  tf->regs[0] = 0;
  return 1;
}

/* Walk the exiting thread's robust list and mark every owned mutex
   FUTEX_OWNER_DIED, waking its waiters.  Without this a thread that dies
   holding a robust mutex parks its joiners forever (the hang looks like a
   pthread_join bug, not a kernel bug).  Called from process_thread_exit()
   BEFORE the address space is torn down. */
/* Linux handle_futex_death() (kernel/futex/core.c) for one robust word of a
   dying thread `p`:
     - pending, non-PI, word 0: the thread died between unlock and dequeue,
       so a waiter may be parked with nobody to wake it -> wake one;
     - a word whose TID is not the dying thread's is left alone;
     - else the word becomes (old & WAITERS) | OWNER_DIED -- the TID goes,
       which is what makes the next locker see EOWNERDEAD -- by CAS against
       a waiter concurrently setting WAITERS, then ONE waiter is woken (a PI
       word is handed to its first waiter instead).
   Runs on the dying thread's own CPU, so its CR3 is the AS the word is in. */
static void l_robust_death(struct process *p, uint64_t word_va, int pi,
                           int pending) {
  if (word_va & 3)
    return;
  if (vm_range_ok(p, word_va, 4, 1) != 0)
    return;
  for (int tries = 0; tries < 16; tries++) {
    uint32_t w = *(volatile uint32_t *)(uintptr_t)word_va;
    if (pending && !pi && w == 0) {
      uint64_t f = spinlock_acquire_irqsave(&proc_lock);
      struct futex_ev ev = {0};
      ev.op = FTR_WAKE;
      ev.pid = p->pid;
      ev.rip = p->context[31];
      l_futex_wake_locked(p->as, word_va, 1, L_FUTEX_BITSET_MATCH_ANY, &ev);
      spinlock_release_irqrestore(&proc_lock, f);
      futex_trace_note(&ev);
      return;
    }
    if ((w & L_FUTEX_TID_MASK) != (uint32_t)p->pid)
      return;
    uint32_t nw = (w & L_FUTEX_WAITERS) | L_FUTEX_OWNER_DIED;
    if (l_pi_cas(word_va, w, nw) != w)
      continue; /* a waiter set WAITERS meanwhile: recompute */
    if (!(nw & L_FUTEX_WAITERS))
      return;
    uint64_t f = spinlock_acquire_irqsave(&proc_lock);
    /* A PI waiter must be given the word, not merely woken: see the PI
       note above.  l_pi_handoff_locked() preserves OWNER_DIED in the new
       owner's word so glibc returns EOWNERDEAD to it. */
    int ho = pi ? l_pi_handoff_locked(p->as, word_va, nw, 1) : -1;
    struct futex_ev ev = {0};
    if (ho < 0) {
      ev.op = FTR_WAKE;
      ev.pid = p->pid; /* the dying owner is the waker here */
      ev.rip = p->context[31];
      l_futex_wake_locked(p->as, word_va, 1, L_FUTEX_BITSET_MATCH_ANY, &ev);
    }
    spinlock_release_irqrestore(&proc_lock, f);
    if (ho < 0)
      futex_trace_note(&ev);
    return;
  }
}

void linux_compat_thread_exit(struct process *p) {
  {
    /* A thread that exits while holding a NON-robust mutex leaves it locked
       forever and Linux cannot clean it up either -- so "did any thread exit
       before the hang" is a fact worth recording, not an inference. */
    static int exit_reports;
    if (exit_reports < SIGTR(40)) {
      exit_reports++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[FUTEX] exit pid=");
      kl_i(&kl, p ? p->pid : -1);
      kl_s(&kl, " st=");
      kl_i(&kl, p ? p->state : -1);
      kl_s(&kl, " key=");
      kl_hex(&kl, (unsigned long)(p ? p->futex_uaddr : 0));
      kl_s(&kl, " ");
      kl_s(&kl, (p && p->name[0]) ? p->name : "?");
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  int slot = l_thr_slot_of(p, 0);
  if (slot < 0)
    return;
  /* Drop any futex queue entry: the PCB is leaving. */
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int was_queued = l_thr[slot].uaddr != 0;
  uint64_t was_key = l_thr[slot].uaddr;
  l_fx_key_set(&l_thr[slot], l_thr[slot].as, 0);
  l_thr[slot].pi = 0;
  p->futex_uaddr = 0;
  spinlock_release_irqrestore(&proc_lock, flags);
  if (was_queued) {
    /* A thread that exits while queued leaves its waiters to the
       clear_child_tid / robust-list paths; recording the exit with the key it
       was parked on is what tells "the waker died" from "nobody woke it". */
    struct futex_ev ev = {0};
    ev.op = FTR_EXIT;
    ev.pid = p->pid;
    ev.as = (uint64_t)(uintptr_t)l_thr[slot].as;
    ev.uaddr = was_key;
    futex_trace_note(&ev);
  }

  uint64_t head = l_thr[slot].robust_head;
  int robust32 = l_thr[slot].robust32;
  l_thr[slot].robust_head = 0;
  l_thr[slot].robust32 = 0;
  if (!head)
    return;

  if (robust32) {
    /* ia32: robust_list_head is 3 x u32 (next, futex_offset, list_op_pending). */
    uint32_t l32 = 0, p32 = 0;
    int32_t o32 = 0;
    if (l_copy_from_user(p, &l32, head + 0, 4) != 0)
      return;
    if (l_copy_from_user(p, &o32, head + 4, 4) != 0)
      return;
    if (l_copy_from_user(p, &p32, head + 8, 4) != 0)
      return;
    uint64_t list = l32, pending = p32;
    int64_t off = o32;
    for (int n = 0; n < L_ROBUST_LIST_LIMIT && list; n++) {
      uint32_t entry = (uint32_t)(list & ~(uint64_t)1);
      if (!entry || entry == (uint32_t)head)
        break;
      uint32_t next = 0;
      int have_next = l_copy_from_user(p, &next, (uint64_t)entry, 4) == 0;
      if (entry != (uint32_t)(pending & ~(uint64_t)1))
        l_robust_death(p, (uint64_t)entry + (uint64_t)off, (int)(list & 1), 0);
      if (!have_next)
        break;
      if ((next & ~1u) == entry)
        break;
      list = next;
    }
    if (pending & ~(uint64_t)1)
      l_robust_death(p, (pending & ~(uint64_t)1) + (uint64_t)off,
                     (int)(pending & 1), 1);
    return;
  }

  uint64_t list = 0, pending = 0;
  int64_t off = 0;
  if (l_copy_from_user(p, &list, head + 0, 8) != 0)
    return;
  if (l_copy_from_user(p, &off, head + 8, 8) != 0)
    return;
  if (l_copy_from_user(p, &pending, head + 16, 8) != 0)
    return;

  {
    /* One row per exiting thread that owns a robust list head: without it
       "the kernel never marked the mutex" and "glibc never enqueued it" look
       identical from the serial. */
    static int rr;
    if (rr < SIGTR(32)) {
      rr++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[FUTEX] robust pid=");
      kl_i(&kl, p->pid);
      kl_s(&kl, " head=");
      kl_hex(&kl, (unsigned long)head);
      kl_s(&kl, " list=");
      kl_hex(&kl, (unsigned long)list);
      kl_s(&kl, " off=");
      kl_i(&kl, (long)off);
      kl_s(&kl, " pi=");
      kl_i(&kl, (list & 1) ? 1 : 0);
      kl_s(&kl, " empty=");
      kl_i(&kl, list == head ? 1 : 0);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }

  /* The list is CIRCULAR and an empty one points at the head itself.  glibc
     installs exactly that (head.list == &head.list, futex_offset == -32), so
     treating it as an entry reads 32 bytes BELOW the head -- which is
     pd->list (the stack-cache link) -- and ORs FUTEX_OWNER_DIED into it.
     Measured: pd->list.next 0x10802122D0 became 0x10C02122D0 and the next
     pthread_join died in __free_tcb at 0x10802122D8.  The walk stops at
     list == head.

     A PI mutex is marked by the LOW BIT of its list entry (Linux
     exit_robust_list does `if ((unsigned long)entry & 1) { pi = 1;
     entry &= ~1UL; }`).  Measured here: entry 0x1000004081 for a mutex at
     0x1000004060 with futex_offset -32 -- without the mask the "word" lands
     at 0x1000004061, one byte off, so the atomic-or writes garbage into
     __lock's upper bytes and the mutex is never marked OWNER_DIED. */
  for (int n = 0; n < L_ROBUST_LIST_LIMIT && list; n++) {
    uint64_t entry = list & ~(uint64_t)1;
    if (!entry || entry == head)
      break;
    /* Read the link BEFORE the word is released: once a waiter owns the
       mutex it may unlink and reuse the node (Linux's order too). */
    uint64_t next = 0;
    int have_next = l_copy_from_user(p, &next, entry, 8) == 0;
    if (entry != (pending & ~(uint64_t)1))
      l_robust_death(p, entry + (uint64_t)off, (int)(list & 1), 0);
    if (!have_next)
      break;
    if ((next & ~(uint64_t)1) == entry)
      break; /* self node: an empty list (defensive) */
    list = next;
  }
  /* list_op_pending: the entry the thread was locking or unlocking when it
     died (glibc sets it around both).  Linux handles it last, with the
     extra "unlocked already, wake one" rule for non-PI. */
  if (pending & ~(uint64_t)1)
    l_robust_death(p, (pending & ~(uint64_t)1) + (uint64_t)off,
                   (int)(pending & 1), 1);
}

/* ---- arch_prctl / sched_getcpu ----------------------------------------- */

static uint64_t l_read_fs_base(void) {
  uint32_t lo, hi;
  __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000100));
  return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static int l_thr_arch_prctl(struct process *p, struct trap_frame *tf) {
  uint64_t code = l_arg(tf, 0);
  uint64_t addr = l_arg(tf, 1);
  if (code == L_ARCH_SET_FS) {
    tf->regs[0] = (uint64_t)(int64_t)process_set_tls(p, addr);
    return 1;
  }
  if (code == L_ARCH_GET_FS) {
    uint64_t cur = l_read_fs_base();
    tf->regs[0] = (uint64_t)(int64_t)(l_copy_to_user(p, addr, &cur, 8) == 0
                                          ? 0
                                          : -EFAULT);
    return 1;
  }
  /* cp P1: the user GS base (Windows x64 reaches its TEB through %gs; Wine
     installs it with ARCH_SET_GS).  Per-thread, held in the calling
     thread's PCB (`p`, as for ARCH_SET_FS) and made live through
     KERNEL_GS_BASE + the return-to-user swapgs (process_set_user_gs,
     trap.c).  GET answers from the PCB, which is
     authoritative exactly as tls_base is. */
  if (code == L_ARCH_SET_GS) {
    tf->regs[0] = (uint64_t)(int64_t)process_set_user_gs(p, addr);
    return 1;
  }
  if (code == L_ARCH_GET_GS) {
    uint64_t cur = p->gs_base;
    tf->regs[0] = (uint64_t)(int64_t)(l_copy_to_user(p, addr, &cur, 8) == 0
                                          ? 0
                                          : -EFAULT);
    return 1;
  }
  if (code == L_ARCH_GET_CPUID || code == 0x1012 /* ARCH_SET_CPUID */) {
    /* glibc's CPUID feature probe.  SET_CPUID(1) means "enable the CPUID
       fault emulation", which this kernel does not do: Linux's answer for a
       kernel without it is the number of the last CPUID leaf, and glibc
       treats any non-negative value as "nothing to do".  Report 0. */
    uint32_t zero = 0;
    if (code == L_ARCH_GET_CPUID &&
        l_copy_to_user(p, addr, &zero, 4) != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
    tf->regs[0] = 0;
    return 1;
  }
  tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
  return 1;
}

/* getcpu(309): glibc's sched_getcpu() is built on this, not on a syscall of
   its own name.  (cpu, node, tcache) -- the first two are optional output
   pointers, the third is glibc's rseq cache and must be NULL (Linux returns
   EINVAL for a non-NULL tcache when rseq is not in use). */
static int l_thr_getcpu(struct process *p, struct trap_frame *tf) {
  uint64_t ucpu = l_arg(tf, 0);
  uint64_t unode = l_arg(tf, 1);
  uint64_t tcache = l_arg(tf, 2);
  if (tcache) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  uint32_t cpu = get_cpuid();
  uint32_t node = 0;
  if (ucpu && l_copy_to_user(p, ucpu, &cpu, 4) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return 1;
  }
  if (unode && l_copy_to_user(p, unode, &node, 4) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return 1;
  }
  tf->regs[0] = 0;
  return 1;
}

/* ---- Linux x86-64 rt_sigframe ------------------------------------------
 *
 * Layout (Linux arch/x86/include/asm/sigframe.h + uapi sigcontext):
 *
 *   frame+0    pretcode      the guest's sa_restorer (glibc: __restore_rt)
 *   frame+8    ucontext     uc_flags, uc_link, uc_stack[24], mcontext[256],
 *                           uc_sigmask[128]  (sizeof = 424)
 *   frame+432  siginfo_t    128 bytes
 *   frame+568  fpstate      512-byte FXSAVE image
 *   frame+1080 end
 *
 * ALIGNMENT: at handler entry %rsp = frame and **frame % 16 == 8**, exactly
 * as Linux enters one (measured on the host with a naked handler: `%rsp & 15
 * == 8`).  That is the x86-64 psABI's function-entry invariant (a `call`
 * leaves rsp ≡ 8 mod 16), and GCC relies on it: a handler whose prologue
 * spills with `movaps %xmm,0x30(%rsp)` takes #GP when the frame is 16-byte
 * aligned.  Measured in the guest (L29): the launcher's SIGSEGV dump faulted
 * at `movaps %xmm0,0x30(%rsp)` with Vector 13, and Unity's own crash handler
 * died the same way.  So the frame starts 8 bytes BELOW a 16-byte boundary;
 * the ucontext then lands on frame+8 (16-aligned, as Linux has it) and the
 * FPSTATE sits at frame+568, which with base ≡ 8 (mod 16) is ≡ 0 (mod 16) --
 * the only offset in the range that a 512-byte FXSAVE may use.
 *
 * M6/L63: 568 is therefore *not* the bug, and 576 would be.  The offset is
 * not a free constant: it is 568 because the base is 8 (mod 16).  Nudging it
 * to 576 (arithmetically "16-byte aligned") would put the fpstate at 8
 * (mod 16) for every frame this kernel plants and fault every delivery.
 * Instead the offset is DERIVED from the base (l_sf_fp_off) so the fpstate
 * pointer is absolutely aligned no matter what the frame arithmetic does,
 * and the save itself no longer executes FXSAVE against a user address at
 * all (arch_fpu_save_user).  Both halves are measured in the guest by
 * src/user/linux_probe_fpu_sig.c P1: fxsave64 to (base16+568) faults, to
 * (base16+576) works, to (base8+568) works, to (base8+576) faults.
 *
 *   frame+0    pretcode      the guest's sa_restorer (glibc: __restore_rt)
 *   frame+8    ucontext     uc_flags, uc_link, uc_stack[24], mcontext[256],
 *                           uc_sigmask[128]  (sizeof = 424)
 *   frame+432  siginfo_t    128 bytes
 *   frame+568  fpstate      512-byte FXSAVE image (576 when base ≡ 0 mod 16)
 *   frame+1080 end
 *
 * cp P1 / F2 (src/include/linux_sigframe.h, golden-locked): the fpstate now
 * starts at the first 64-BYTE boundary at or above frame+568 (offset 568..631;
 * XSAVE needs 64, and Linux 64-aligns the fpstate in every mode), and with
 * XSAVE on it is the full Linux extended image -- 832-byte XSAVE area with
 * FP_XSTATE_MAGIC1 + sw bytes at fpstate+464, the XSAVE header at +512, the
 * AVX upper halves at +576, FP_XSTATE_MAGIC2 at +xstate_size -- and uc_flags
 * carries UC_FP_XSTATE.  The frame reservation is lsf_frame_bytes(image):
 * 1472 bytes with XSAVE, 1152 without.  AT_MINSIGSTKSZ (program_loader.c)
 * and the altstack-fits test below both use lsf_min_sigstksz().
 *
 * %rdi = signo, %rsi = &siginfo, %rdx = &uc at entry.  The handler returns
 * to pretcode, which does `mov $15,%rax; syscall`; that reaches
 * rt_sigreturn, which parses this frame back (rsp has popped the pretcode by
 * then, so it re-derives frame = rsp - 8).
 */
#define L_SF_PRETCODE 0
#define L_SF_UC 8
#define L_SF_INFO 432
/* The fpstate offset for THIS frame: the first 64-byte-aligned ADDRESS at or
   above base+568 (src/include/linux_sigframe.h).  Written as arithmetic (not
   a constant) because the alignment rule is about the ADDRESS, not the
   offset. */
static uint32_t l_sf_fp_off(uint64_t base) { return lsf_fp_off(base); }
/* The whole frame for the machine's FP image (XSAVE extended or FXSAVE). */
static uint32_t l_sf_size(void) {
  return lsf_frame_bytes(arch_fpu_sig_image_bytes());
}
/* Layout lock: siginfo ends inside the header the fpstate is placed above. */
typedef char l_sf_hdr_assert[(L_SF_INFO + 128 <= LSF_HDR_BYTES) ? 1 : -1];

#define L_UC_FLAGS 0
#define L_UC_LINK 8
#define L_UC_STACK 16
#define L_UC_MCONTEXT 40
#define L_UC_SIGMASK 296
#define L_UC_SIZE 424

#define L_MC_GREGS 0
#define L_MC_FPREG 184
#define L_MC_RESERVED 192
#define L_MC_SIZE 256

#define L_G_R8 0
#define L_G_R9 1
#define L_G_R10 2
#define L_G_R11 3
#define L_G_R12 4
#define L_G_R13 5
#define L_G_R14 6
#define L_G_R15 7
#define L_G_RDI 8
#define L_G_RSI 9
#define L_G_RBP 10
#define L_G_RBX 11
#define L_G_RDX 12
#define L_G_RAX 13
#define L_G_RCX 14
#define L_G_RSP 15
#define L_G_RIP 16
#define L_G_EFL 17
#define L_G_CSGSFS 18
#define L_G_ERR 19
#define L_G_TRAPNO 20
#define L_G_OLDMASK 21
#define L_G_CR2 22

#define L_SA_ONSTACK 0x08000000

/* ---- M6/L36: signal-frame stack-alignment evidence ----------------------
 *
 * Mono's generic amd64 trampoline asserts `%rsp % 16 == 0` at ITS entry
 * (`and $15,%r11; cmp $0` -> `call stack_unaligned(tramp_type)`,
 * tramp-amd64.c:641), which is what a `call` into it from a JIT body gives.
 * An 8-byte error anywhere in the compat frame round trip therefore aborts
 * the runtime far from its cause, so every plant records the interrupted %rsp
 * and the frame base, and rt_sigreturn compares the two.  `[SFX]` is the
 * assertion: the restored rsp differs from the planted one by any amount.
 *
 * `kind` says where the frame came from:
 *   0 = fault (linux_compat_fault), 1 = trap/syscall exit,
 *   2 = resume boundary (a woken park), 3 = resume boundary after the PC was
 *       rewound for an SA_RESTART restart.
 */
#define L_SF_RING 16
struct l_sf_diag {
  uint64_t sp;   /* tf->lr when planted: the interrupted user RSP */
  uint64_t base; /* frame address == handler entry RSP */
  uint64_t ip;   /* interrupted PC (tf->elr) */
  uint32_t pid;
  uint32_t gen;
  int32_t sig;
  uint8_t alt;
  uint8_t kind;
  uint8_t flags_hi;
  uint8_t pad;
};
static struct l_sf_diag l_sf_ring[L_SF_RING];
static uint32_t l_sf_ring_n;
static struct l_sf_diag l_sf_last[MAX_PROCESSES];
static uint32_t l_sf_gen;
static int l_sf_rows, l_sf_xrows, l_sf_rrows;
static volatile int l_sf_src; /* 0 trap exit, 1 resume, 2 restart-resume */

void linux_compat_sf_src(int src) { l_sf_src = src; }

/* Called by schedule() for a user-mode resume, right before enter_user_space:
   `lr` is the frame's own RSP slot, `gsp` the value the resume tail actually
   loads (arch_get_user_sp()).  They must be bit-identical. */
int linux_compat_resume_check(int pid, uint64_t lr, uint64_t gsp) {
  static int rows;
  if (lr == gsp)
    return 0;
  if (rows < 12) {
    rows++;
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[SFV] resume pid=");
    kl_i(&kl, pid);
    kl_s(&kl, " frame_lr=0x");
    kl_hex(&kl, (unsigned long)lr);
    kl_s(&kl, " gsp=0x");
    kl_hex(&kl, (unsigned long)gsp);
    kl_s(&kl, " d=");
    kl_i(&kl, (int)(long)(gsp - lr));
    kl_s(&kl, " l16=");
    kl_i(&kl, (int)(lr & 15));
    kl_s(&kl, " g16=");
    kl_i(&kl, (int)(gsp & 15));
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
  return 1;
}

static void l_sf_record(struct process *p, struct trap_frame *tf,
                        uint64_t base, uint64_t sp, int sig, int alt,
                        uint64_t ip) {
  if (!p || p->pid < 0 || p->pid >= MAX_PROCESSES)
    return;
  struct l_sf_diag d;
  (void)tf;
  d.sp = sp; /* the INTERRUPTED user rsp, before the red-zone subtraction */

  d.base = base;
  d.ip = ip;
  d.pid = (uint32_t)p->pid;
  d.gen = ++l_sf_gen;
  d.sig = sig;
  d.alt = (uint8_t)(alt ? 1 : 0);
  d.kind = (uint8_t)(l_sf_src & 3);
  l_sf_src = 0; /* one shot: the next plant defaults to a trap-exit delivery */
  d.flags_hi = (uint8_t)(((tf->spsr >> 8) & 0xff));
  d.pad = 0;
  if (sig == 2) { /* H4-kglitch (H2-F2): the delivery half of [SIGINT-S] */
    static int sid_rows;
    if (sid_rows < 24) {
      sid_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIGINT-D] pid=");
      kl_i(&kl, p->pid);
      kl_s(&kl, " ip=0x");
      kl_hex(&kl, (unsigned long)ip);
      kl_s(&kl, " alt=");
      kl_i(&kl, alt ? 1 : 0);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  l_sf_ring[l_sf_ring_n % L_SF_RING] = d;
  l_sf_ring_n++;
  l_sf_last[p->pid] = d;
  if (l_sf_rows < SIGTR(48)) {
    l_sf_rows++;
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[SFP] pid=");
    kl_i(&kl, p->pid);
    kl_s(&kl, " gen=");
    kl_i(&kl, (int)d.gen);
    kl_s(&kl, " sig=");
    kl_i(&kl, sig);
    kl_s(&kl, " kind=");
    kl_i(&kl, (int)d.kind);
    kl_s(&kl, " sp=0x");
    kl_hex(&kl, (unsigned long)d.sp);
    kl_s(&kl, " sp16=");
    kl_i(&kl, (int)(d.sp & 15));
    kl_s(&kl, " base=0x");
    kl_hex(&kl, (unsigned long)base);
    kl_s(&kl, " b16=");
    kl_i(&kl, (int)(base & 15));
    /* M6/L63: the fpstate offset and the resulting absolute alignment.  With
       base ≡ 8 (mod 16) the offset is 568 and base+off ≡ 0; the pair is the
       arithmetic proof that FXSAVE's operand is legal for THIS frame. */
    kl_s(&kl, " fp_off=");
    kl_i(&kl, (int)l_sf_fp_off(base));
    kl_s(&kl, " fp16=");
    kl_i(&kl, (int)((base + (uint64_t)l_sf_fp_off(base)) & 15));
    kl_s(&kl, " alt=");
    kl_i(&kl, alt ? 1 : 0);
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
}

/* Called by rt_sigreturn once the frame's RSP slot has been read. */
static void l_sf_check_restore(struct process *cur, uint64_t frame_rsp,
                               uint64_t rip) {
  if (!cur || cur->pid < 0 || cur->pid >= MAX_PROCESSES)
    return;
  struct l_sf_diag *d = &l_sf_last[cur->pid];
  if (d->pid != (uint32_t)cur->pid || d->gen == 0)
    return;
  long delta = (long)(frame_rsp - d->sp);
  if (l_sf_rrows < SIGTR(64)) {
    l_sf_rrows++;
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[SFR] pid=");
    kl_i(&kl, cur->pid);
    kl_s(&kl, " gen=");
    kl_i(&kl, (int)d->gen);
    kl_s(&kl, " sig=");
    kl_i(&kl, (int)d->sig);
    kl_s(&kl, " kind=");
    kl_i(&kl, (int)d->kind);
    kl_s(&kl, " plant=0x");
    kl_hex(&kl, (unsigned long)d->sp);
    kl_s(&kl, " frame=0x");
    kl_hex(&kl, (unsigned long)frame_rsp);
    kl_s(&kl, " d=");
    kl_i(&kl, (int)delta);
    kl_s(&kl, " p16=");
    kl_i(&kl, (int)(d->sp & 15));
    kl_s(&kl, " f16=");
    kl_i(&kl, (int)(frame_rsp & 15));
    kl_s(&kl, " ret16=");
    kl_i(&kl, (int)(rip & 15));
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
  if (delta != 0) {
    /* H4-kglitch: a nested delivery (a signal taken inside a handler)
       planted a second frame over the first, and l_sf_last keeps only the
       newest plant, so the OUTER frame's return looked like a mismatch
       ("[SFX] MISMATCH ... delta=576" on a nested fault).  A restored rsp
       that equals an earlier plant of this pid in the ring is that outer
       return: no mismatch (linux_probe_sigint I6). */
    uint32_t n = l_sf_ring_n < L_SF_RING ? l_sf_ring_n : L_SF_RING;
    for (uint32_t i = 0; i < n; i++) {
      struct l_sf_diag *r = &l_sf_ring[(l_sf_ring_n - 1 - i) % L_SF_RING];
      if (r->pid == (uint32_t)cur->pid && r->sp == frame_rsp) {
        delta = 0;
        break;
      }
    }
  }
  if (delta != 0 && l_sf_xrows < 8) {
    l_sf_xrows++;
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[SFX] MISMATCH pid=");
    kl_i(&kl, cur->pid);
    kl_s(&kl, " gen=");
    kl_i(&kl, (int)d->gen);
    kl_s(&kl, " planted=0x");
    kl_hex(&kl, (unsigned long)d->sp);
    kl_s(&kl, " restored=0x");
    kl_hex(&kl, (unsigned long)frame_rsp);
    kl_s(&kl, " delta=");
    kl_i(&kl, (int)delta);
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
}

/* SIGABRT is Mono's assertion exit: dump the frame ring so the last plants
   and restores before the abort are on the record (they are the only events
   that can have moved %rsp). */
static void l_sf_dump_ring(struct process *p, const char *why,
                          struct trap_frame *tf, int sig) {
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[SFA] ");
  kl_s(&kl, why);
  kl_s(&kl, " sig=");
  kl_i(&kl, sig);
  kl_s(&kl, " ipc=0x");
  kl_hex(&kl, (unsigned long)(tf ? tf->elr : 0));
  kl_s(&kl, " sp=0x");
  kl_hex(&kl, (unsigned long)(tf ? tf->lr : 0));
  kl_s(&kl, " sp16=");
  kl_i(&kl, (int)((tf ? tf->lr : 0) & 15));
  kl_c(&kl, '\n');
  kl_emit(&kl);
  /* The aborting thread's own stack: 256 words (2 KiB) from RSP, plus the
     known JIT code windows.  For a `call`, the return-address word sits AT the
     callee's entry RSP, so the word's own address parity IS the parity the
     callee was entered with — 8 for a normal call from an aligned body, 0 for
     a generic trampoline entered by the specific trampoline's `call`, and 8
     again for a *specific* trampoline that a JIT body reached from a body
     running 8 bytes low.  The JIT marker says which words are code. */
  if (p && tf) {
    extern int l_jit_contains(uint64_t);
    for (int i = 0; i < 8; i++) {
      extern int l_jit_window(int, uint64_t *, uint64_t *);
      uint64_t b = 0, l = 0;
      if (!l_jit_window(i, &b, &l))
        break;
      kl_init(&kl);
      kl_s(&kl, "[SFA] jit base=0x");
      kl_hex(&kl, (unsigned long)b);
      kl_s(&kl, " len=0x");
      kl_hex(&kl, (unsigned long)l);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
    /* glibc's _IO_2_1_stdout_ for this workload lives at libc+0x1ed6a0 (the
       [SIGDUMP] chain rows name the same address).  stack_unaligned's
       printf("%d\n", tramp_type) is still in that FILE's buffer when abort()
       runs -- stdout is a regular file, so it is block buffered, and abort()
       does not flush -- so the pending bytes ARE the trampoline type that
       tripped the check.  Field offsets are glibc's _IO_FILE: _IO_write_base
       0x20, _IO_write_ptr 0x28. */
    {
      uint64_t f = 0x10801ED6A0ULL;
      uint64_t wb = 0, wp = 0;
      if (l_copy_from_user(p, &wb, f + 0x20, 8) == 0 &&
          l_copy_from_user(p, &wp, f + 0x28, 8) == 0 && wp > wb &&
          wp - wb < 64 && wb > 0x10000000000ULL) {
        kl_init(&kl);
        kl_s(&kl, "[SFA] stdout pend=");
        kl_i(&kl, (int)(wp - wb));
        kl_s(&kl, " buf=\"");
        uint64_t a;
        for (a = wb; a < wp; a++) {
          char ch = 0;
          if (l_copy_from_user(p, &ch, a, 1) != 0)
            break;
          kl_c(&kl, (ch >= 32 && ch < 127) ? ch : '.');
        }
        kl_s(&kl, "\"\n");
        kl_emit(&kl);
      }
    }
    for (int k = 0; k < 256; k++) {
      uint64_t v = 0;
      if (l_copy_from_user(p, &v, tf->lr + (uint64_t)k * 8, 8) != 0)
        break;
      kl_init(&kl);
      kl_s(&kl, "[SFA] s+");
      kl_i(&kl, k * 8);
      kl_s(&kl, "=0x");
      kl_hex(&kl, (unsigned long)v);
      if (l_jit_contains(v))
        kl_s(&kl, " JIT");
      else if (v >= 0x10000000000ULL && v < 0x20000000000ULL)
        kl_s(&kl, " usr");
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  uint32_t n = l_sf_ring_n < L_SF_RING ? l_sf_ring_n : L_SF_RING;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t idx = (l_sf_ring_n - n + i) % L_SF_RING;
    struct l_sf_diag *d = &l_sf_ring[idx];
    if (d->gen == 0)
      continue;
    kl_init(&kl);
    kl_s(&kl, "[SFA] #");
    kl_i(&kl, (int)i);
    kl_s(&kl, " pid=");
    kl_i(&kl, (int)d->pid);
    kl_s(&kl, " gen=");
    kl_i(&kl, (int)d->gen);
    kl_s(&kl, " sig=");
    kl_i(&kl, (int)d->sig);
    kl_s(&kl, " kind=");
    kl_i(&kl, (int)d->kind);
    kl_s(&kl, " sp=0x");
    kl_hex(&kl, (unsigned long)d->sp);
    kl_s(&kl, " b16=");
    kl_i(&kl, (int)(d->base & 15));
    kl_s(&kl, " s16=");
    kl_i(&kl, (int)(d->sp & 15));
    kl_s(&kl, " ip=0x");
    kl_hex(&kl, (unsigned long)d->ip);
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
}


/* SEGV codes */
#define L_SEGV_MAPERR 1
#define L_SEGV_ACCERR 2
#define L_ILL_ILLOPC 1
#define L_FPE_INTDIV 1
#define L_BUS_ADRALN 1
/* L12: kill/tgkill-delivered siginfo.  Linux's _kill layout puts si_pid at
 * offset 16 and si_uid at 20; glibc's SIGCANCEL handler requires exactly
 * (si_code == SI_TKILL && si_pid == getpid()) before it will run __do_cancel. */
#define L_SI_TKILL (-6)

static uintptr_t l_sf_addr(uint64_t base, uint32_t off) {
  return (uintptr_t)(base + off);
}

/* Per-thread signal masks live in linux_compat_proc.c (one place owns the
   rt_sigprocmask storage); these are its accessors. */
extern uint64_t linux_compat_sigmask_get(struct process *p);
extern void linux_compat_sigmask_set(struct process *p, uint64_t mask);
extern int linux_compat_altstack_get(struct process *p, uint64_t *sp,
                                     uint64_t *size, int *flags);
extern int linux_compat_sigflags_get(struct process *p, int sig);

/* Write the register file into uc_mcontext.gregs. */
static void l_sf_fill_gregs(uint64_t base, struct trap_frame *tf,
                            uint64_t cr2) {
  volatile uint64_t *g = (volatile uint64_t *)l_sf_addr(
      base, L_SF_UC + L_UC_MCONTEXT + L_MC_GREGS);
  g[L_G_R8] = tf->regs[7];
  g[L_G_R9] = tf->regs[8];
  g[L_G_R10] = tf->regs[9];
  g[L_G_R11] = tf->regs[10];
  g[L_G_R12] = tf->regs[11];
  g[L_G_R13] = tf->regs[12];
  g[L_G_R14] = tf->regs[13];
  g[L_G_R15] = tf->regs[14];
  g[L_G_RDI] = tf->regs[5];
  g[L_G_RSI] = tf->regs[4];
  g[L_G_RBP] = tf->regs[6];
  g[L_G_RBX] = tf->regs[1];
  g[L_G_RDX] = tf->regs[3];
  g[L_G_RAX] = tf->regs[0];
  g[L_G_RCX] = tf->regs[2];
  g[L_G_RSP] = tf->lr;
  g[L_G_RIP] = tf->elr;
  g[L_G_EFL] = tf->spsr;
  g[L_G_CSGSFS] = (tf->cs & 0xffff) | ((tf->ss & 0xffff) << 48);
  g[L_G_ERR] = tf->error_code;
  g[L_G_TRAPNO] = tf->vector;
  g[L_G_OLDMASK] = 0;
  g[L_G_CR2] = cr2;
}

static void l_sf_fill_siginfo(uint64_t base, int sig, int code,
                              uint64_t fault_addr, int si_pid) {
  volatile int32_t *si = (volatile int32_t *)l_sf_addr(base, L_SF_INFO);
  /* si_signo, si_errno, si_code, __pad0 */
  si[0] = sig;
  si[1] = 0;
  si[2] = code;
  si[3] = 0;
  if (code == L_SI_TKILL) {
    /* union _kill: si_pid @16, si_uid @20.  setuid(0) is the only sender on
       this track (SIGCANCEL/SIGSETXID are always self-sent by tgkill). */
    *(volatile int32_t *)l_sf_addr(base, L_SF_INFO + 16) = si_pid;
    *(volatile uint32_t *)l_sf_addr(base, L_SF_INFO + 20) = 0;
  } else {
    /* union _sigfault: si_addr at offset 16 */
    *(volatile uint64_t *)l_sf_addr(base, L_SF_INFO + 16) = fault_addr;
  }
}

/* M6/L59: name the reason a signal frame could not be planted.  Before this
 * row, `l_sf_plant` returned 0 and the caller either answered "default action"
 * (a pending signal) or, on the FAULT path, silently let `process_fault_exit`
 * kill the process -- which is exactly §45.8's `status=11` with no handler
 * dump.  One row per (pid, reason), bounded.
 */
static void l_sf_fail(struct process *p, int sig, struct trap_frame *tf,
                      const char *why, uint64_t extra) {
  static uint8_t sf_rows[MAX_PROCESSES];
  int i = (p->pid > 0 && p->pid < MAX_PROCESSES) ? p->pid : 0;
  if (!i || sf_rows[i] >= 4)
    return;
  sf_rows[i]++;
  uint64_t asp = 0, asize = 0;
  int astate = -1;
  (void)linux_compat_altstack_get(p, &asp, &asize, &astate);
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[SIGPL] FAIL pid=");
  kl_i(&kl, p->pid);
  kl_s(&kl, " sig=");
  kl_i(&kl, sig);
  kl_s(&kl, " why=");
  kl_s(&kl, why);
  kl_s(&kl, " arg=0x");
  kl_hex(&kl, (unsigned long)extra);
  kl_s(&kl, " rsp=0x");
  kl_hex(&kl, (unsigned long)(tf ? tf->lr : 0));
  kl_s(&kl, " alt_sp=0x");
  kl_hex(&kl, (unsigned long)asp);
  kl_s(&kl, " alt_sz=");
  kl_i(&kl, (long)asize);
  kl_s(&kl, " alt_st=");
  kl_i(&kl, astate);
  kl_s(&kl, " live=");
  kl_i(&kl, process_group(p)->live_threads);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

static int l_sf_plant_ia32(struct process *p, struct process *cur,
                           struct process *grp, struct trap_frame *tf, int sig,
                           int code, uint64_t fault_addr);
/* Plant the frame for `sig` on the current thread.  Returns 1 on success. */
static int l_sf_plant(struct process *p, struct process *cur,
                      struct process *grp, struct trap_frame *tf, int sig,
                      int code, uint64_t fault_addr) {
  if (p && (p->abi_flags & PROC_FLAG_LINUX_IA32))
    return l_sf_plant_ia32(p, cur, grp, tf, sig, code, fault_addr);
  uint64_t handler = grp->sig_handler[sig];
  uint64_t restorer = grp->sig_restorer;
  uint64_t sp = tf->lr;
  uint64_t orig_sp = tf->lr; /* the interrupted rsp the ucontext must return */
  uint64_t ipc = tf->elr;    /* interrupted PC, before the handler entry state */
  int flags = linux_compat_sigflags_get(p, sig);
  int on_altstack = 0;
  const uint32_t fpimg = arch_fpu_sig_image_bytes();
  const uint32_t sfsz = lsf_frame_bytes(fpimg);

  if (restorer == 0 || !l_user_ok(p, restorer, 4, 0)) {
    l_sf_fail(p, sig, tf, "restorer", restorer);
    return 0;
  }

  if ((flags & L_SA_ONSTACK) != 0) {
    uint64_t asp = 0, asize = 0;
    int astate = 0;
    if (linux_compat_altstack_get(p, &asp, &asize, &astate) == 0 &&
        astate == 0 && asp && asize >= lsf_min_sigstksz(fpimg)) {
      sp = asp + asize;
      on_altstack = 1;
    }
  }
  /* Linux skips the interrupted function's 128-byte RED ZONE when the frame
     goes on the normal stack (arch/x86/kernel/signal.c: `sp -= 128` for
     x86-64 unless SA_ONSTACK).  The x86-64 psABI lets a leaf function keep
     live data at [rsp-128, rsp); a frame planted at rsp-sfsz overwrote
     the top 112 bytes of it, so every signal delivery silently corrupted the
     interrupted function's locals.  Measured (M6/L31): a local read at
     -0x50(%rsp) came back as 0x2FFFF1A4E and the next `movdqu
     %xmm0,(%rax,%rdi,8)` wrote to VA 0x2882A106F8 — a different address and
     module each run.  An altstack has no red zone, so it is not skipped. */
  if (!on_altstack) {
    if (sp < 128) {
      l_sf_fail(p, sig, tf, "sp-low", sp);
      return 0;
    }
    sp -= 128;
  }
  if (sp < (uint64_t)sfsz + 64) {
    l_sf_fail(p, sig, tf, "sp-tight", sp);
    return 0;
  }
  /* Linux enters a signal handler with rsp ≡ 8 (mod 16); see the layout
     note above for why the frame must start 8 bytes below the boundary. */
  uint64_t base = lsf_frame_base(sp, fpimg);
  if (vm_touch(p, base, sfsz, 1) != 0) {
    l_sf_fail(p, sig, tf, "touch", base);
    return 0;
  }
  /* M6/L37: an ASSERTION row per delivery, not an observation.  Linux's rule
     is exact: the frame must lie entirely outside the interrupted function's
     red zone, i.e. `base + sfsz <= rsp0 - 128` (SA_ONSTACK: no red
     zone, so the frame only has to fit the altstack).  `rz=1` is the pass.
     This row is printed for EVERY delivery (the [SIGP] row below is capped at
     32), so a lane can count plants and violations independently. */
  {
    static int rz_rows, rz_bad;
    int rz;
    if (on_altstack)
      rz = 2; /* not applicable: an altstack has no red zone */
    else
      rz = (base + (uint64_t)sfsz <= tf->lr - 128) ? 1 : 0;
    if (rz == 0)
      rz_bad++;
    rz_rows++;
    if (rz == 0 || rz_rows <= SIGTR(24)) {
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIGRZ] pid=");
      kl_i(&kl, p ? p->pid : -1);
      kl_s(&kl, " sig=");
      kl_i(&kl, sig);
      kl_s(&kl, " sp0=");
      kl_hex(&kl, (unsigned long)tf->lr);
      kl_s(&kl, " base=");
      kl_hex(&kl, (unsigned long)base);
      kl_s(&kl, " top=");
      kl_hex(&kl, (unsigned long)(base + sfsz));
      kl_s(&kl, " rz=");
      kl_i(&kl, rz);
      kl_s(&kl, " bad_total=");
      kl_i(&kl, rz_bad);
      kl_s(&kl, " plants=");
      kl_i(&kl, rz_rows);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }

  /* pretcode + ucontext header */
  *(volatile uint64_t *)l_sf_addr(base, L_SF_PRETCODE) = restorer;
  volatile uint8_t *uc = (volatile uint8_t *)l_sf_addr(base, L_SF_UC);
  for (int i = 0; i < L_UC_SIZE; i++)
    uc[i] = 0;
  /* cp P1 / F2: UC_FP_XSTATE when the fpstate carries the XSAVE extension. */
  *(volatile uint64_t *)l_sf_addr(base, L_SF_UC + L_UC_FLAGS) =
      arch_fpu_xsave_enabled() ? (uint64_t)LSF_UC_FP_XSTATE : 0;
  *(volatile uint64_t *)l_sf_addr(base, L_SF_UC + L_UC_LINK) = 0;
  /* uc_stack: the altstack that is in use, or SS_DISABLE */
  {
    uint64_t asp = 0, asize = 0;
    int astate = 2; /* SS_DISABLE */
    if ((flags & L_SA_ONSTACK) != 0)
      (void)linux_compat_altstack_get(p, &asp, &asize, &astate);
    volatile uint64_t *st =
        (volatile uint64_t *)l_sf_addr(base, L_SF_UC + L_UC_STACK);
    st[0] = asp;                    /* ss_sp */
    *(volatile uint32_t *)(st + 1) = (uint32_t)astate; /* ss_flags */
    st[2] = asize;                  /* ss_size */
  }
  l_sf_fill_gregs(base, tf, fault_addr);
  /* fpstate pointer + a real FXSAVE image, so rt_sigreturn can put the FP
     registers back exactly as the interrupted code had them.
     M6/L63: the image is now staged through a kernel buffer
     (arch_fpu_save_user) — FXSAVE never runs against this user address, and a
     misaligned/unbacked destination is -EFAULT here instead of a kernel #GP
     that KVM turns into a whole-VM stop (§48.4). */
  {
    uint32_t fpoff = l_sf_fp_off(base);
    uint64_t fpva = l_sf_addr(base, fpoff);
    int frc;
    *(volatile uint64_t *)
        l_sf_addr(base, L_SF_UC + L_UC_MCONTEXT + L_MC_FPREG) = fpva;
    frc = arch_fpu_save_user_sig(p, fpva); /* cp P1: XSAVE image + magic */
    /* Evidence row: base, base%16, the derived offset and the resulting
       address alignment for EVERY plant (bounded rows, unbounded counters), so
       the arithmetic is measured on the machine that runs it. */
    {
      static int sfa_rows, sfa_bad;
      int fp16 = (int)(fpva & 15);
      sfa_rows++;
      if (fp16 != 0 || frc != 0)
        sfa_bad++;
      if (sfa_rows <= SIGTR(24) || fp16 != 0 || frc != 0) {
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[FPUA] pid=");
        kl_i(&kl, p ? p->pid : -1);
        kl_s(&kl, " sig=");
        kl_i(&kl, sig);
        kl_s(&kl, " base=0x");
        kl_hex(&kl, (unsigned long)base);
        kl_s(&kl, " b16=");
        kl_i(&kl, (int)(base & 15));
        kl_s(&kl, " off=");
        kl_i(&kl, (int)fpoff);
        kl_s(&kl, " fp=0x");
        kl_hex(&kl, (unsigned long)fpva);
        kl_s(&kl, " fp16=");
        kl_i(&kl, fp16);
        kl_s(&kl, " rc=");
        kl_i(&kl, frc);
        kl_s(&kl, " bad=");
        kl_i(&kl, sfa_bad);
        kl_s(&kl, " rows=");
        kl_i(&kl, sfa_rows);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    }
    if (frc != 0) {
      /* The frame is not usable: report and let the caller run the signal's
         default action for this process.  Never a kernel fault. */
      l_sf_fail(p, sig, tf, "fpu-image", fpva);
      return 0;
    }
  }
  /* uc_sigmask = the caller's current kernel mask (8 bytes) */
  {
    uint64_t m = linux_compat_sigmask_get(p);
    *(volatile uint64_t *)l_sf_addr(base, L_SF_UC + L_UC_SIGMASK) = m;
  }
  l_sf_fill_siginfo(base, sig, code, fault_addr, (int)grp->pid);

  /* Enter the handler: Linux hands it rsp=frame (16-aligned), with the
     arguments in rdi/rsi/rdx and rax=0.  Clear DF, as Linux does. */
  tf->regs[5] = (uint64_t)sig;                    /* rdi = signo */
  tf->regs[4] = base + L_SF_INFO;                 /* rsi = siginfo* */
  tf->regs[3] = base + L_SF_UC;                   /* rdx = ucontext* */
  tf->regs[0] = 0;                                /* rax */
  tf->elr = handler;
  tf->lr = base;
  /* M6/L33: the resume path (schedule -> enter_user_space) takes the user RSP
     from gs:[24] (context[33]), not from tf->lr, so a frame planted at a
     resume boundary must update it here.  Without this the handler was
     entered with RSP still on the interrupted function's stack, its `ret`
     popped that function's local instead of pretcode, and the process died at
     PC=0x8 (measured by linux_probe_futex_sig case A).  The native engine's
     plant does exactly this. */
  arch_set_user_sp(base);
  /* The resume copy writes [target_sp-320, target_sp) around the handler's
     entry SP; materialize that window too (the sigframe itself is [base,
     base+sfsz)). */
  (void)vm_touch(p, base - 320, sfsz + 320, 1);
  tf->spsr &= ~(uint64_t)0x400;                   /* clear DF */
  /* M6/L32: the exact frame extents.  At a crash the faulting rsp is known,
     so `[base, base+sfsz)` vs `[sp-128, sp)` settles in one row whether
     OUR frame is the writer of a clobbered red-zone local. */
  {
    static int sp_rows;
    if (sp_rows < SIGTR(32)) {
      sp_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIGP] pid=");
      kl_i(&kl, p ? p->pid : -1);
      kl_s(&kl, " sig=");
      kl_i(&kl, sig);
      kl_s(&kl, " fsp=");
      kl_hex(&kl, (unsigned long)sp);
      kl_s(&kl, " base=");
      kl_hex(&kl, (unsigned long)base);
      kl_s(&kl, " top=");
      kl_hex(&kl, (unsigned long)(base + sfsz));
      kl_s(&kl, " alt=");
      kl_i(&kl, on_altstack);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  /* M6/L36: record what this frame will have to give back at rt_sigreturn. */
  l_sf_record(p, tf, base, orig_sp, sig, on_altstack, ipc);
  /* M6/L59: one row per fatal-family delivery, bounded PER PID.  §45.8's
     410 s death was `status=11` with no row at all: [SIGD] is capped at 48
     globally and Boehm's GC signals spend that before the asset phase, and a
     fault-kill prints only if the kernel took the fault itself.  This row
     names the delivery even when the signal came from the process's own
     raise()/tgkill (which leaves no kernel fault row), and it carries the
     thread count and the altstack flag that decide "stack overflow with no
     altstack" (handler cannot run) from "handler ran and exited". */
  if (sig == HO_SIGSEGV || sig == HO_SIGBUS || sig == HO_SIGILL ||
      sig == HO_SIGABRT) {
    static uint8_t sx_rows[MAX_PROCESSES];
    int xi = (p->pid > 0 && p->pid < MAX_PROCESSES) ? p->pid : 0;
    if (xi && sx_rows[xi] < 8) {
      sx_rows[xi]++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIGX] pid=");
      kl_i(&kl, p->pid);
      kl_s(&kl, " tid=");
      kl_i(&kl, p->pid);
      kl_s(&kl, " tgid=");
      kl_i(&kl, p->tgid);
      kl_s(&kl, " sig=");
      kl_i(&kl, sig);
      kl_s(&kl, " code=");
      kl_i(&kl, code);
      kl_s(&kl, " addr=0x");
      kl_hex(&kl, (unsigned long)fault_addr);
      kl_s(&kl, " ipc=0x");
      kl_hex(&kl, (unsigned long)ipc);
      kl_s(&kl, " rsp=0x");
      kl_hex(&kl, (unsigned long)tf->lr);
      kl_s(&kl, " h=0x");
      kl_hex(&kl, (unsigned long)handler);
      kl_s(&kl, " alt=");
      kl_i(&kl, on_altstack);
      kl_s(&kl, " live=");
      kl_i(&kl, grp->live_threads);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  return 1;
}

/* Drop a pending bit wherever it was recorded (thread or anchor). */
static void l_sig_drop(struct process *cur, struct process *grp, int sig) {
  uint64_t bit = 1ull << (sig - 1);
  cur->sig_pending &= ~bit;
  cur->sig_pending_dir &= ~bit;
  if (grp && grp != cur)
    grp->sig_pending &= ~bit;
}

/* The compat delivery engine: process.c calls this instead of the HOS3
   engine when the group is a Linux-ABI process.  `grp` is the group anchor;
   the frame belongs to the CURRENT thread (that is what makes a fault signal
   run on the thread that faulted). */
/* C1-thr: Linux's signal_setup_done(): once the frame (which saved the
   interrupted mask in uc_sigmask) is planted, the handler runs with
   mask | sa_mask | the signal itself (unless SA_NODEFER).  rt_sigreturn puts
   uc_sigmask back. */
#define L_SA_NODEFER 0x40000000
extern uint64_t linux_compat_samask_get(struct process *p, int sig);
static uint32_t l_ia32_sigflags_get_fn(struct process *grp, int sig);
static uint64_t l_ia32_samask_get_fn(struct process *grp, int sig);

static void l_sig_enter_mask(struct process *cur, int sig) {
  struct process *grp = process_group(cur);
  uint64_t sm = (cur->abi_flags & PROC_FLAG_LINUX_IA32)
                    ? l_ia32_samask_get_fn(grp, sig)
                    : linux_compat_samask_get(grp, sig);
  uint32_t fl = (cur->abi_flags & PROC_FLAG_LINUX_IA32)
                    ? l_ia32_sigflags_get_fn(grp, sig)
                    : (uint32_t)linux_compat_sigflags_get(grp, sig);
  uint64_t m = linux_compat_sigmask_get(cur) | sm;
  if (!(fl & L_SA_NODEFER))
    m |= 1ull << (sig - 1);
  linux_compat_sigmask_set(cur, m);
}

/* Gate C6c: synchronous SECCOMP_RET_TRAP -> SIGSYS delivery via Linux
   rt_sigframe.  Populates siginfo_t._sifields._sigsys (si_signo=31,
   si_errno=trap_errno, si_code=SYS_SECCOMP(1), si_call_addr, si_syscall,
   si_arch) and places syscall_nr in ucontext gregs[REG_RAX] so Chrome's
   TrapRegistry / BrokerProcess can rewrite the syscall return value cleanly.
   If SIGSYS is blocked, SIG_IGN, or SIG_DFL, Linux force-kills with SIGSYS. */
int linux_compat_deliver_sigsys(struct process *cur, struct trap_frame *tf,
                                uint64_t call_addr, int32_t syscall_nr,
                                uint32_t arch, uint32_t trap_errno) {
  if (!cur || !tf) return 1;
  struct process *grp = process_group(cur);
  if (!grp) grp = cur;

  uint64_t handler = grp->sig_handler[L_SIGSYS];
  int blocked =
      (linux_compat_sigmask_get(cur) & (1ull << (L_SIGSYS - 1))) != 0;
  if (blocked || handler == HO_SIG_IGN || handler == HO_SIG_DFL ||
      (tf->cs & 3) != 3) {
    linux_ns_on_exit(grp);
    linux_seccomp_on_exit(grp);
    process_kill_group_sig(grp, L_SIGSYS);
    schedule(tf, 0);
    return 1;
  }

  /* Linux syscall_rollback: ucontext REG_RAX carries the syscall number. */
  tf->regs[0] = (uint64_t)(int64_t)syscall_nr;

  uint64_t fl = spinlock_acquire_irqsave(&proc_lock);
  cur->sig_in_handler++;
  cur->sig_frame = 0;
  cur->sig_frame_sig = L_SIGSYS;
  spinlock_release_irqrestore(&proc_lock, fl);

  if (!l_sf_plant(cur, cur, grp, tf, L_SIGSYS, L_SYS_SECCOMP, call_addr)) {
    if (cur->sig_in_handler > 0) cur->sig_in_handler--;
    linux_ns_on_exit(grp);
    linux_seccomp_on_exit(grp);
    process_kill_group_sig(grp, L_SIGSYS);
    schedule(tf, 0);
    return 1;
  }

  /* Populate Linux x86_64 siginfo_t._sifields._sigsys at exact UAPI offsets:
     +0 si_signo, +4 si_errno, +8 si_code, +12 pad,
     +16 si_call_addr (u64), +24 si_syscall (s32), +28 si_arch (u32). */
  uint64_t base = tf->lr;
  volatile int32_t *si = (volatile int32_t *)l_sf_addr(base, L_SF_INFO);
  si[0] = L_SIGSYS;
  si[1] = (int32_t)trap_errno;
  si[2] = L_SYS_SECCOMP;
  si[3] = 0;
  *(volatile uint64_t *)l_sf_addr(base, L_SF_INFO + 16) = call_addr;
  *(volatile int32_t *)l_sf_addr(base, L_SF_INFO + 24) = syscall_nr;
  *(volatile uint32_t *)l_sf_addr(base, L_SF_INFO + 28) = arch;

  l_sig_enter_mask(cur, L_SIGSYS);
  return 1;
}

int linux_compat_signal_deliver(struct process *grp, struct trap_frame *tf) {
  struct process *cur = current_process();
  if (!cur || !grp || cur->is_kernel_process || !tf)
    return 0;
  if ((tf->cs & 3) != 3)
    return 0;
  /* C1-thr: handlers NEST, as on Linux.  The old "no nesting" rule held
     every signal off while any handler ran; the thread's mask (the
     interrupted mask | sa_mask | the signal itself, applied below) is what
     decides now, and sig_in_handler is a depth. */
  int slot = l_thr_slot_of(cur, 1);
  (void)slot;

  uint64_t pend = cur->sig_pending | cur->sig_pending_dir;
  if (cur != grp)
    pend |= grp->sig_pending;
  if (!pend)
    return 0;

  int sig = 0;
  for (int s = 1; s < HO_SIG_MAX; s++) {
    if (!(pend & (1ull << (s - 1))))
      continue;
    if (s == HO_SIGKILL || s == HO_SIGSTOP)
      continue; /* not catchable */
    if (linux_compat_sigmask_get(cur) & (1ull << (s - 1)))
      continue; /* blocked: stays pending */
    sig = s;
    break;
  }
  if (!sig) {
    /* M6/L32: pending but every set bit is blocked in this thread's mask.
       Without a row, "the suspend handler never ran" and "the signal was
       masked" look identical in a log. */
    static int b_rows;
    if (b_rows < SIGTR(16)) {
      b_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIGB] pid=");
      kl_i(&kl, cur->pid);
      kl_s(&kl, " pend=");
      kl_hex(&kl, (unsigned long)pend);
      kl_s(&kl, " mask=");
      kl_hex(&kl, (unsigned long)linux_compat_sigmask_get(cur));
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
    return 0;
  }

  /* M6/L33: rt_sigsuspend installs a TEMPORARY mask and Linux restores the
     pre-suspend mask once the signal has been dequeued, before the handler
     runs (so the handler's ucontext carries the original mask). */
  if (cur->sig_suspended) {
    cur->sig_suspended = 0;
    linux_compat_sigmask_set(cur, cur->sig_saved_mask);
    cur->sig_saved_mask = 0;
  }
  /* ppoll/pselect6 temporary mask: Linux restores the pre-call mask before
   * running the handler (the signal was selected under the temporary mask). */
  if (cur->sig_poll_mask_active) {
    cur->sig_poll_mask_active = 0;
    linux_compat_sigmask_set(cur, cur->sig_poll_saved_mask);
    cur->sig_poll_saved_mask = 0;
  }

  if (sig == 6) { /* SIGABRT: Mono's assertion path.  One dump per boot. */
    static int aborted;
    if (!aborted) {
      aborted = 1;
      l_sf_dump_ring(cur, "abort", tf, sig);
    }
  }
  uint64_t handler = grp->sig_handler[sig];
  if (handler == HO_SIG_IGN) {
    l_sig_drop(cur, grp, sig);
    return 0;
  }
  if (handler == HO_SIG_DFL) {
    /* Default action is the native one (kill with the signal); the compat
       layer only changes how a HANDLER is entered.  Except the signals whose
       Linux default is IGNORE (signal(7): SIGCHLD 17, SIGURG 23, SIGWINCH
       28) -- the native engine already ignores SIGCHLD (sig_force_default);
       here a fork()ed child's exit killed its parent with "signal 17"
       (measured by linux_probe_gs G2: the parent died inside waitpid).
       SIGCONT (18) too: its default is "continue", i.e. nothing for a
       process that is not stopped, and compat processes have no job-control
       stop here.  Measured: `wineserver -k` sends SIGINT then SIGCONT, and
       the SIGCONT killed wineserver ("exited (signal 18)"). */
    l_sig_drop(cur, grp, sig);
    if (!ho_linux_sig_dfl_ignored(sig)) {
      linux_ns_on_exit(grp);
      linux_seccomp_on_exit(grp);
      process_kill_group_sig(grp, sig);
    }
    return 0;
  }

  uint64_t fault_addr = 0;
  int code = 0;
  if (tf->vector == 14) {
    __asm__ volatile("mov %%cr2, %0" : "=r"(fault_addr));
    code = L_SEGV_MAPERR;
  } else if (sig == HO_SIGILL) {
    code = L_ILL_ILLOPC;
  } else if (sig == HO_SIGFPE) {
    code = L_FPE_INTDIV;
  } else if (sig == HO_SIGBUS) {
    code = L_BUS_ADRALN;
  } else if (sig >= 32) {
    /* Real-time signal raised by tgkill: glibc's cancel/setxid handlers read
       the _kill siginfo fields, not just the number. */
    code = L_SI_TKILL;
  }

  /* Commit: mark this thread in-handler before the frame becomes visible, so
     a nested trap cannot plant a second one. */
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  if (!(cur->sig_pending & (1ull << (sig - 1))) &&
      !(cur->sig_pending_dir & (1ull << (sig - 1))) &&
      !(grp->sig_pending & (1ull << (sig - 1)))) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return 0;
  }
  cur->sig_in_handler++;
  cur->sig_frame = 0;
  cur->sig_frame_sig = sig;
  l_sig_drop(cur, grp, sig);
  spinlock_release_irqrestore(&proc_lock, flags);
  /* M6/L45: per-thread plant row for the two signals that decide the
     starvation question (SIGPWR 30 suspend / SIGXCPU 24 restart).  The
     global [SIGD] rows are capped at 48 and were exhausted by pid 6/7/27
     long before the pool workers existed, which is why the last
     stop-the-world could not be read at all.  This one is capped PER PID. */
  if (sig == 24 || sig == 30) {
    static uint8_t plant_rows[MAX_PROCESSES];
    int pi = (cur->pid > 0 && cur->pid < MAX_PROCESSES) ? cur->pid : 0;
    if (pi && plant_rows[pi] < 8) {
      plant_rows[pi]++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SGPS] pid=");
      kl_i(&kl, cur->pid);
      kl_s(&kl, " sig=");
      kl_i(&kl, sig);
      kl_s(&kl, " ipc=");
      kl_hex(&kl, (unsigned long)tf->elr);
      kl_s(&kl, " susp=");
      kl_i(&kl, cur->sig_suspended);
      kl_s(&kl, " st=");
      kl_i(&kl, cur->state);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }

  uint64_t interrupted_pc = tf->elr;
  if (!l_sf_plant(cur, cur, grp, tf, sig, code, fault_addr)) {
    if (cur->sig_in_handler > 0) cur->sig_in_handler--;
    uart_puts("[LCOMPAT] signal: no usable frame/restorer -> default action\n");
    process_kill_group_sig(grp, sig);
    return 0;
  }
  l_sig_enter_mask(cur, sig);
  /* M6/L32: the positive half of "a suspend happened" — a handler frame was
     planted on THIS thread for THIS signal, at this interrupted PC.  The
     absence of an abort is not evidence; this row (followed by the handler's
     own effect, e.g. a GC ack and a new Player.log row) is. */
  {
    static int sd_rows;
    if (sd_rows < SIGTR(48)) {
      sd_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIGD] pid=");
      kl_i(&kl, cur->pid);
      kl_s(&kl, " sig=");
      kl_i(&kl, sig);
      kl_s(&kl, " h=0x");
      kl_hex(&kl, (unsigned long)handler);
      kl_s(&kl, " ipc=");
      kl_hex(&kl, (unsigned long)interrupted_pc);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  /* L48: the thread-dump / async-suspend signal family (SIGQUIT 3 and the
     RT range Mono's summarizer uses: 34..40).  The global [SIGD] cap is 48
     and Boehm's GC signals eat all of it before any dump, so "SIGQUIT was
     sent but nothing happened" had no row at all.  This one is per-signal
     and per-pid bounded, and it also prints the mask the signal was planted
     under, because a *blocked* SIGQUIT is never delivered and leaves the
     dump silent. */
  if (sig == 3 || (sig >= 34 && sig <= 40)) {
    static uint8_t r48_rows[MAX_PROCESSES];
    int ri = (cur->pid > 0 && cur->pid < MAX_PROCESSES) ? cur->pid : 0;
    if (ri && r48_rows[ri] < 8) {
      r48_rows[ri]++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIGR] pid=");
      kl_i(&kl, cur->pid);
      kl_s(&kl, " sig=");
      kl_i(&kl, sig);
      kl_s(&kl, " ipc=");
      kl_hex(&kl, (unsigned long)interrupted_pc);
      kl_s(&kl, " mask=");
      kl_hex(&kl, (unsigned long)linux_compat_sigmask_get(cur));
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  return 1;
}

/* rt_sigreturn: parse the Linux frame the handler was entered with and
   restore the interrupted thread.  Replaces the native HOS3 restore for
   compat processes (the restorer is the guest's, so the frame is Linux's). */
int linux_compat_sigreturn(struct process *p, struct trap_frame *tf) {
  struct process *cur = current_process();
  uint64_t sp = tf->lr;
  if (!cur || sp < 16) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  uint64_t base = sp - 8; /* pretcode was consumed by the handler's ret */
  if (vm_touch(p, base, l_sf_size(), 0) != 0) {
    static int bad_reports;
    if (bad_reports < 3) {
      bad_reports++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[LCOMPAT] rt_sigreturn: frame not readable at 0x");
      kl_hex(&kl, (unsigned long)base);
      kl_s(&kl, " -> EINVAL\n");
      kl_emit(&kl);
    }
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  volatile uint64_t *g = (volatile uint64_t *)l_sf_addr(
      base, L_SF_UC + L_UC_MCONTEXT + L_MC_GREGS);
  uint64_t rip = g[L_G_RIP];
  uint64_t rsp = g[L_G_RSP];
  /* M6/L36: the round trip's second half.  `rsp` must be bit-identical to the
     rsp l_sf_plant captured, independent of any alignment. */
  l_sf_check_restore(cur, rsp, rip);
  /* M6/L32: a handler RETURN is the other half of a delivery.  If a wild
     fault shows up right after `last_syscall=15` (rt_sigreturn), these rows
     say which thread resumed where. */
  {
    static int rt_rows;
    if (rt_rows < SIGTR(48)) {
      rt_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[RT] pid=");
      kl_i(&kl, cur ? cur->pid : -1);
      kl_s(&kl, " rip=");
      kl_hex(&kl, (unsigned long)rip);
      kl_s(&kl, " rsp=");
      kl_hex(&kl, (unsigned long)rsp);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  /* H4-kglitch: Linux does not check the restored RIP/RSP: a handler may
     return into an address that is not mapped (Wine does), and the thread
     then takes an ordinary fault there, with its own trap number.  Refusing
     it here raised SIGSEGV from this syscall's frame, whose vector (0x80)
     Wine read as REG_TRAPNO: "Got unexpected trap 128", then "nested
     exception on signal stack" (linux_probe_sigret S2).  Only what iretq
     itself cannot take is refused: a non-canonical or kernel-half RIP/RSP
     would #GP inside the kernel.  That SIGSEGV carries Linux's trap number
     for it (13). */
  if (rip >= 0x0000800000000000ULL || rsp >= 0x0000800000000000ULL) {
    uart_puts("[LCOMPAT] rt_sigreturn: non-canonical rip/rsp -> SIGSEGV\n");
    cur->sig_in_handler = 0;
    tf->vector = 13;
    tf->error_code = 0;
    process_fault_exit(tf, HO_SIGSEGV);
    return 1;
  }
  tf->regs[7] = g[L_G_R8];
  tf->regs[8] = g[L_G_R9];
  tf->regs[9] = g[L_G_R10];
  tf->regs[10] = g[L_G_R11];
  tf->regs[11] = g[L_G_R12];
  tf->regs[12] = g[L_G_R13];
  tf->regs[13] = g[L_G_R14];
  tf->regs[14] = g[L_G_R15];
  tf->regs[5] = g[L_G_RDI];
  tf->regs[4] = g[L_G_RSI];
  tf->regs[6] = g[L_G_RBP];
  tf->regs[1] = g[L_G_RBX];
  tf->regs[3] = g[L_G_RDX];
  tf->regs[0] = g[L_G_RAX];
  tf->regs[2] = g[L_G_RCX];
  tf->elr = rip;
  tf->lr = rsp;
  tf->spsr = g[L_G_EFL];
  linux_compat_sigmask_set(p, *(volatile uint64_t *)l_sf_addr(
                                  base, L_SF_UC + L_UC_SIGMASK));
  /* FP: the frame's fpstate is a real FXSAVE image; put it back now (the
     iretq path does not reload FP for a same-process resume).
     M6/L63: staged through a kernel buffer — FXRSTOR never runs against a user
     address.  A bad/absent pointer leaves the live state alone (the old code
     fed whatever the frame said straight to FXRSTOR). */
  {
    uint64_t fp = *(volatile uint64_t *)l_sf_addr(
        base, L_SF_UC + L_UC_MCONTEXT + L_MC_FPREG);
    int frc = -EFAULT;
    int xs = 0;
    /* cp P1 / F2: XRSTOR of the extended image when its magic words
       validate, else the legacy 512 bytes with AVX re-initialised (Linux's
       fx_only rule); FXRSTOR on a machine without XSAVE. */
    if (fp && (fp & 15u) == 0)
      frc = arch_fpu_restore_user_sig(p, fp, &xs);
    if (frc != 0)
      frc = arch_fpu_restore_user_sig(
          p, (uint64_t)l_sf_addr(base, l_sf_fp_off(base)), &xs);
    if (frc != 0) {
      static int fx_rows;
      if (fx_rows < 8) {
        fx_rows++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[FPUX] pid=");
        kl_i(&kl, cur ? cur->pid : -1);
        kl_s(&kl, " sig=");
        kl_i(&kl, cur ? cur->sig_frame_sig : -1);
        kl_s(&kl, " fp=0x");
        kl_hex(&kl, (unsigned long)fp);
        kl_s(&kl, " fp16=");
        kl_i(&kl, (int)(fp & 15));
        kl_s(&kl, " -> FPU state left live (no kernel fault)");
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    }
  }
  if (cur->sig_in_handler > 0) cur->sig_in_handler--;
  cur->sig_frame = 0;
  /* M6/L45: pair the plant with its return, per pid.  A SIGPWR/SIGXCPU plant
     with no [SIGY] is a handler that never returned -- the suspended thread
     that keeps its locks and starves the pool. */
  if (cur->sig_frame_sig == 24 || cur->sig_frame_sig == 30) {
    static uint8_t ret_rows[MAX_PROCESSES];
    int ri = (cur->pid > 0 && cur->pid < MAX_PROCESSES) ? cur->pid : 0;
    if (ri && ret_rows[ri] < 8) {
      ret_rows[ri]++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SGY] pid=");
      kl_i(&kl, cur->pid);
      kl_s(&kl, " sig=");
      kl_i(&kl, cur->sig_frame_sig);
      kl_s(&kl, " rip=");
      kl_hex(&kl, (unsigned long)rip);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  cur->sig_frame_sig = 0;
  return 1;
}

/* Fault hook: process.c's process_fault_exit() asks before killing.  A
   compat process with a handler for this signal resumes in the handler. */
int linux_compat_fault(struct process *p, struct trap_frame *tf, int signo) {
  if (!p || !tf)
    return 0;
  {
    /* Four lines is evidence (which fault, on which thread, with which FS
       base); a fault storm is a flood. */
    static int ffr;
    if (ffr < 4) {
      ffr++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[LCOMPAT] fault sig=");
      kl_i(&kl, signo);
      kl_s(&kl, " pid=");
      kl_i(&kl, p->pid);
      kl_s(&kl, " tgid=");
      kl_i(&kl, p->tgid);
      kl_s(&kl, " tls=");
      kl_hex(&kl, p->tls_base);
      kl_s(&kl, " live_fs=0x");
      kl_hex(&kl, l_read_fs_base());
      kl_s(&kl, "\n");
      kl_emit(&kl);
    }
  }
  struct process *grp = process_group(p);
  if (grp->sig_handler[signo] <= HO_SIG_IGN) {
    /* M6/L59: a fault with NO handler installed is the shape §45.8's 410 s
       death had (status=11, nothing else).  Name it, per pid bounded, with
       the thread count at the instant: "no handler" must never be silence. */
    static uint8_t nhr[MAX_PROCESSES];
    int ni = (p->pid > 0 && p->pid < MAX_PROCESSES) ? p->pid : 0;
    if (ni && nhr[ni] < 4) {
      nhr[ni]++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[LCOMPAT] fault-no-handler pid=");
      kl_i(&kl, p->pid);
      kl_s(&kl, " sig=");
      kl_i(&kl, signo);
      kl_s(&kl, " ipc=0x");
      kl_hex(&kl, (unsigned long)tf->elr);
      kl_s(&kl, " rsp=0x");
      kl_hex(&kl, (unsigned long)tf->lr);
      kl_s(&kl, " vec=");
      kl_i(&kl, (int)tf->vector);
      /* The faulting address is what classifies the crash: a wild pointer into
         unmapped memory reads very differently from a protection fault on a
         page that IS mapped (JIT arena, guard page).  CR2 is only valid in the
         fault context, which is here. */
      if (tf->vector == 14) {
#if defined(__x86_64__)
        uint64_t cr2 = 0;
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
        kl_s(&kl, " cr2=0x");
        kl_hex(&kl, (unsigned long)cr2);
#endif
      }
      kl_s(&kl, " live=");
      kl_i(&kl, grp->live_threads);
      kl_s(&kl, " -> default action\n");
      kl_emit(&kl);
    }
    return 0;
  }
  if ((tf->cs & 3) != 3)
    return 0;
  if (p->sig_in_handler &&
      (linux_compat_sigmask_get(p) & (1ull << (signo - 1)))) {
    /* C1-thr: Linux force_sig_fault(): a fault whose signal the thread has
       BLOCKED (inside its own handler, no SA_NODEFER) takes the default
       action.  An unblocked one nests a frame like any other signal. */
    static uint8_t ihr[MAX_PROCESSES];
    int hi = (p->pid > 0 && p->pid < MAX_PROCESSES) ? p->pid : 0;
    if (hi && ihr[hi] < 4) {
      ihr[hi]++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[LCOMPAT] fault-in-handler pid=");
      kl_i(&kl, p->pid);
      kl_s(&kl, " sig=");
      kl_i(&kl, signo);
      kl_s(&kl, " ipc=0x");
      kl_hex(&kl, (unsigned long)tf->elr);
      kl_s(&kl, " rsp=0x");
      kl_hex(&kl, (unsigned long)tf->lr);
      kl_s(&kl, " live=");
      kl_i(&kl, grp->live_threads);
      kl_s(&kl, " -> default action\n");
      kl_emit(&kl);
    }
    return 0; /* a fault inside the handler: the default action is right */
  }
  int code = L_SEGV_MAPERR;
  uint64_t fault_addr = 0;
  if (p->fault_si_set) {
    /* C1-k4: the trap layer decoded the real fault (SEGV_MAPERR vs ACCERR,
       BUS_ADRERR, ILL_ILLOPN, FPE_FLT* from FSW/MXCSR, SI_KERNEL). */
    code = p->fault_si_code;
    fault_addr = p->fault_si_addr;
    p->fault_si_set = 0;
  } else if (tf->vector == 14)
    __asm__ volatile("mov %%cr2, %0" : "=r"(fault_addr));
  else if (signo == HO_SIGILL)
    code = L_ILL_ILLOPC;
  else if (signo == HO_SIGFPE)
    code = L_FPE_INTDIV;
  else if (signo == HO_SIGBUS)
    code = L_BUS_ADRALN;
  p->sig_in_handler++;
  if (!l_sf_plant(p, p, grp, tf, signo, code, fault_addr)) {
    if (p->sig_in_handler > 0) p->sig_in_handler--;
    /* l_sf_plant has already printed [SIGPL] FAIL with the reason; this row is
       the consequence: the process is about to die with the fault's signal and
       no handler ever ran. */
    {
      static uint8_t fph[MAX_PROCESSES];
      int fi = (p->pid > 0 && p->pid < MAX_PROCESSES) ? p->pid : 0;
      if (fi && fph[fi] < 4) {
        fph[fi]++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[LCOMPAT] fault-no-frame pid=");
        kl_i(&kl, p->pid);
        kl_s(&kl, " sig=");
        kl_i(&kl, signo);
        kl_s(&kl, " ipc=0x");
        kl_hex(&kl, (unsigned long)tf->elr);
        kl_s(&kl, " live=");
        kl_i(&kl, grp->live_threads);
        kl_s(&kl, " -> process dies with the raw signal\n");
        kl_emit(&kl);
      }
    }
    return 0;
  }
  l_sig_enter_mask(p, signo);
  return 1;
}

/* The first signal this thread would take right now: pending on the thread
   (tgkill) or on the group anchor (kill), unblocked in the thread's mask, and
   not SIG_IGN.  0 when none.  This is Linux's signal_pending() for the compat
   class, used by every blocking syscall at entry and by the park-interrupt
   hook, so "the signal arrived while the program was still running" can never
   sleep through the park. */
int linux_compat_sig_deliverable(struct process *p) {
  if (!p)
    return 0;
  struct process *grp = process_group(p);
  uint64_t pend = p->sig_pending | p->sig_pending_dir;
  if (grp != p)
    pend |= grp->sig_pending;
  if (!pend)
    return 0;
  uint64_t mask = linux_compat_sigmask_get(p);
  for (int s = 1; s < HO_SIG_MAX; s++) {
    uint64_t bit = 1ull << (s - 1);
    if (!(pend & bit))
      continue;
    if (s == HO_SIGKILL || s == HO_SIGSTOP)
      continue; /* uncatchable; the kill path owns them */
    if (mask & bit)
      continue; /* blocked: Linux does not wake a park for it either */
    if (grp->sig_handler[s] == HO_SIG_IGN)
      continue; /* ignored signals never interrupt a syscall */
    if (grp->sig_handler[s] == HO_SIG_DFL && ho_linux_sig_dfl_ignored(s))
      continue; /* C1-k6: nor do default-ignored ones (a queued blocked
                   SIGCHLD that was later unblocked) */
    return s;
  }
  return 0;
}

/* C1-thr: would member `m` take process-directed `sig` (not blocked in its
   own mask)?  process_signal_directed() uses it to pick the thread Linux's
   complete_signal() would wake. */
int linux_compat_sig_member_wants(struct process *m, int sig);
int linux_compat_sig_member_wants(struct process *m, int sig) {
  if (!m || sig < 1 || sig >= HO_SIG_MAX)
    return 0;
  return (linux_compat_sigmask_get(m) & (1ull << (sig - 1))) == 0;
}

/* [FWK] why a parked compat wait ended.  The futex ring already records
   WAKE/TIMEOUT rows (key match / deadline); this row is the third reason and
   names the syscall family, so a log can never show "parked and then
   nothing" without also showing which signal was deliverable. */
static void l_sig_wake_row(struct process *t, int sig, const char *why,
                           uint64_t key) {
  static int rows;
  if (rows >= SIGTR(24))
    return;
  rows++;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[FWK] tid=");
  kl_i(&kl, t->pid);
  kl_s(&kl, " sig=");
  kl_i(&kl, sig);
  kl_s(&kl, " why=");
  kl_s(&kl, why);
  kl_s(&kl, " key=");
  kl_hex(&kl, (unsigned long)key);
  kl_s(&kl, " pend=");
  kl_hex(&kl, (unsigned long)t->sig_pending);
  kl_s(&kl, " mask=");
  kl_hex(&kl, (unsigned long)linux_compat_sigmask_get(t));
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

/* Linux's -ERESTARTSYS half: when the handler for `sig` carries SA_RESTART,
   the interrupted syscall must RESTART, not return -EINTR.  Rewind the saved
   PC over the two-byte `syscall` and put the number back in rax; the frame is
   then planted at the resume boundary with the interrupted PC = the `syscall`
   instruction, so rt_sigreturn lands back on it and the syscall re-executes
   (its entry check now finds no pending signal and parks again). */
static int l_sig_restart_park(struct process *t, int sig) {
  if (!t->sig_park_nr || !t->context[31] || t->context[31] < 4)
    return 0;
  uint32_t sf = (t->abi_flags & PROC_FLAG_LINUX_IA32)
                    ? l_ia32_sigflags_get_fn(process_group(t), sig)
                    : (uint32_t)linux_compat_sigflags_get(process_group(t), sig);
  if (!(sf & L_SA_RESTART))
    return 0;
  t->context[0] = (uint64_t)t->sig_park_nr;
#ifdef __x86_64__
  t->context[31] -= 2; /* `syscall` is 0F 05 */
#else
  t->context[31] -= 4; /* `svc #0` */
#endif
  t->sig_park_kind = 3; /* deliver at resume, then re-execute */
  t->sig_park_nr = 0;
  /* M6/L36: the restart resumes user code AT the `syscall` with context[30]
     as its rsp.  context[33] is what the resume tail actually loads into
     gs:[24]; if the two disagree the resumed syscall runs on a different
     stack than the one it was interrupted on. */
  {
    static int rs_rows;
    if (rs_rows < SIGTR(16)) {
      rs_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SFS] pid=");
      kl_i(&kl, t->pid);
      kl_s(&kl, " sig=");
      kl_i(&kl, sig);
      kl_s(&kl, " elr=0x");
      kl_hex(&kl, (unsigned long)t->context[31]);
      kl_s(&kl, " c30=0x");
      kl_hex(&kl, (unsigned long)t->context[30]);
      kl_s(&kl, " c33=0x");
      kl_hex(&kl, (unsigned long)t->context[33]);
      kl_s(&kl, " c30_16=");
      kl_i(&kl, (int)(t->context[30] & 15));
      kl_s(&kl, " d33=");
      kl_i(&kl, (int)(long)(t->context[30] - t->context[33]));
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  return 1;
}

/* C1-thr: was this BLOCKED park rewound onto its `syscall`?  Every compat
   syscall records its return PC at entry (linux_compat_dispatch ->
   sys_entry_pc); a park that rewound the frame (l_park, the native -2
   restart) left the saved PC exactly two bytes before it. */
static int l_park_is_rewound(struct process *t) {
  if (t->sig_park_kind == 2)
    return 1;
  return t->sys_entry_pc >= 2 && t->context[31] + 2 == t->sys_entry_pc;
}

/* Linux's -ERESTARTNOHAND / -ERESTART_RESTARTBLOCK calls: EINTR even under
   SA_RESTART.  Everything else that parks rewound is -ERESTARTSYS. */
static int l_rewound_restartable(struct process *t) {
  /* C2-ntsync: a parked ntsync wait answers -EINTR to a handled signal
     (its queue entries go before the handler runs; ntsync.h). */
  if ((t->abi_flags & PROC_FLAG_LINUX_IA32)) {
    switch ((int)(uint32_t)t->context[0]) {
    case L_IA32_SYS_select:
    case L_IA32_SYS__newselect:
    case L_IA32_SYS_pause:
    case L_IA32_SYS_poll:
    case L_IA32_SYS_epoll_wait:
    case L_IA32_SYS_clock_nanosleep:
    case L_IA32_SYS_clock_nanosleep_time64:
    case L_IA32_SYS_pselect6:
    case L_IA32_SYS_pselect6_time64:
    case L_IA32_SYS_ppoll:
    case L_IA32_SYS_ppoll_time64:
    case L_IA32_SYS_epoll_pwait:
    case L_IA32_SYS_epoll_pwait2:
      return 0;
    default:
      return 1;
    }
  }
  if ((int)t->context[0] == 16 && ntsync_thread_waiting(t))
    return 0;
  switch ((int)t->context[0]) {
  case 7:   /* poll */
  case 23:  /* select */
  case 34:  /* pause */
  case 230: /* clock_nanosleep (C1-k6: a CPU-clock slice parks rewound) */
  case 232: /* epoll_wait */
  case 270: /* pselect6 */
  case 271: /* ppoll */
  case 281: /* epoll_pwait */
  case 441: /* epoll_pwait2 */
    return 0;
  default:
    return 1;
  }
}

/* process_signal() hook: a signal aimed at a compat thread must end any
   blocking park it is in, exactly as Linux does.

   Linux semantics (and why each branch exists):
     * FUTEX_WAIT returns -EINTR (or -ERESTARTSYS, restarted only when the
       handler is SA_RESTART) *after* the handler runs.
     * A PI waiter must not leave its park without owning the lock -- glibc's pthread_mutex_lock reads any non-ESRCH/EDEADLK answer
       as ownership (pthread_mutex_lock.c:419-441), so a PI waiter keeps
       sleeping and takes the signal after the handoff.
     * nanosleep/clock_nanosleep return -EINTR (never restarted).
     * rt_sigsuspend restores the pre-suspend mask (the delivery engine then
       writes that mask into the handler's ucontext, as Linux does) and
       returns -EINTR.
     * A rewound park (l_park: poll/select/read/accept/connect) is left
       rewound: the syscall re-executes and its own entry check
       (linux_compat_sig_deliverable) answers -EINTR, after this handler has
       run at that syscall's trap exit.
     * A signal the thread has blocked does not interrupt anything. */
void linux_compat_signal_interrupt(struct process *t) {
  if (!t || !(t->abi_flags & PROC_FLAG_LINUX_ABI))
    return;
  int sig = linux_compat_sig_deliverable(t);
  if (!sig)
    return; /* blocked or ignored: the park stands, the bit stays pending */
  if (t->state == PROC_STATE_FUTEX) {
    /* See above: a PI waiter must not leave the park without the lock. */
    int slot = l_thr_slot_of(t, 0);
    if (slot >= 0 && l_thr[slot].pi)
      return;
    t->context[0] = (uint64_t)(int64_t)-EINTR;
    /* Linux: an untimed FUTEX_WAIT answers -ERESTARTSYS (restarted under
       SA_RESTART); a timed one -ERESTART_RESTARTBLOCK, which a handler
       always turns into -EINTR. */
    int restarting = t->wake_ms == 0 && l_sig_restart_park(t, sig);
    {
      struct futex_ev ev = {0};
      ev.op = FTR_SIGNAL;
      ev.pid = t->pid;
      ev.as = (uint64_t)(uintptr_t)t->as;
      ev.uaddr = t->futex_uaddr;
      ev.woke_pid = sig;
      ev.pend = t->sig_pending;
      futex_trace_note(&ev);
    }
    l_sig_wake_row(t, sig, restarting ? "futex-sa-restart" : "futex",
                   t->futex_uaddr);
    if (slot >= 0) l_fx_key_set(&l_thr[slot], l_thr[slot].as, 0);
    t->futex_uaddr = 0;
    t->futex_phys = 0;
    t->wake_ms = 0;
    proc_mark_ready(t);
    return;
  }
  if (t->state == PROC_STATE_BLOCKED) {
    if (t->sig_suspended) {
      /* rt_sigsuspend: the signal was dequeued under the TEMPORARY mask.
         The pre-suspend mask is restored in linux_compat_signal_deliver()
         after the signal has been chosen -- restoring it here would make the
         delivery re-check fail (the probe's thread blocks SIGUSR1 before
         sigsuspend, exactly as POSIX allows) and the wake would be lost.
         SA_RESTART does not apply: sigsuspend always returns -EINTR. */
      t->context[0] = (uint64_t)(int64_t)-EINTR;
      t->sig_park_kind = 0;
      t->sig_park_nr = 0;
      l_sig_wake_row(t, sig, "sigsuspend", 0);
      /* M6/L45: pair this with [SIGSP].  A [SIGSP] that has no [SIGW] is a
         sigsuspend nobody ever woke; a [SIGW] with no [SGY] is a handler
         that was entered and never returned. */
      if (sig == 24 || sig == 30) {
        static uint8_t sw_rows[MAX_PROCESSES];
        int wi = (t->pid > 0 && t->pid < MAX_PROCESSES) ? t->pid : 0;
        if (wi && sw_rows[wi] < 12) {
          sw_rows[wi]++;
          struct kline kw;
          kl_init(&kw);
          kl_s(&kw, "[SIGW] pid=");
          kl_i(&kw, t->pid);
          kl_s(&kw, " sig=");
          kl_i(&kw, sig);
          kl_s(&kw, " wait_ms=");
          kl_i(&kw, (long)(t->park_since_ms
                               ? timer_get_ms() - t->park_since_ms
                               : 0));
          kl_c(&kw, '\n');
          kl_emit(&kw);
        }
      }
    } else if (t->sig_park_kind == 1) {
      /* nanosleep / clock_nanosleep: the syscall is not rewound.  C1-thr:
         Linux never restarts them when a handler runs, SA_RESTART or not
         (-ERESTART_RESTARTBLOCK -> -EINTR in handle_signal), and the
         reference kernel answers EINTR (linux_probe_thr L-nanosleep). */
      t->context[0] = (uint64_t)(int64_t)-EINTR;
      t->sig_park_kind = 0;
      t->sig_park_nr = 0;
      if (t->ns_rem_uptr) t->ns_rem_pending = 1; /* C1-k6 round 2: write rem */
      l_sig_wake_row(t, sig, "sleep", 0);
    } else if ((int)t->context[0] == L_SYS_HOS_VFORK_WAIT &&
               t->vfork_child) {
      /* The vfork parent: its memory is the child's until exec/exit, so no
         handler may run in it yet (Linux holds the signal the same way). */
      return;
    } else if (l_park_is_rewound(t)) {
      /* A rewound park (l_park, the native -2 restart of read/write/
         recv/accept/connect/poll/select): rax is still the syscall number
         and the PC is the `syscall`.  C1-thr: under SA_RESTART Linux runs
         the handler and then RE-EXECUTES read/write/... (-ERESTARTSYS);
         poll/select/epoll_wait are -ERESTARTNOHAND, i.e. -EINTR whatever
         the flags.  Restart = plant the frame at resume with the `syscall`
         as the interrupted PC (kind 3, no further rewind); otherwise the
         re-executed syscall's own entry check answers -EINTR. */
      uint32_t sf2 = (t->abi_flags & PROC_FLAG_LINUX_IA32)
                         ? l_ia32_sigflags_get_fn(process_group(t), sig)
                         : (uint32_t)linux_compat_sigflags_get(process_group(t), sig);
      if (l_rewound_restartable(t) && (sf2 & L_SA_RESTART)) {
        t->sig_park_kind = 3;
        l_sig_wake_row(t, sig, "restart-sa-restart", 0);
      } else {
        l_sig_wake_row(t, sig, "restart", 0);
      }
      t->sig_park_nr = 0;
    } else {
      /* C1-thr: a park that is neither signal-aware nor rewound (a native
         blocking call whose result is written into the saved frame, e.g.
         wait4's reap delivery).  Waking it would return whatever rax holds;
         the signal stays pending and runs when the park ends. */
      l_sig_wake_row(t, sig, "unaware-park-left", 0);
      return;
    }
    t->wake_ms = 0;
    proc_mark_ready(t);
  }
}

/* M6/L45: the lost-wake scanner.
 *
 * A compat thread must never sleep through a signal it would take.  Every
 * blocking syscall checks `linux_compat_sig_deliverable()` before it commits
 * its park, but a check and a commit in two different critical sections can
 * still lose a wake: the sender records the bit, finds the thread not yet in
 * its park, and wakes nobody.  The futex and rt_sigsuspend paths now re-check
 * under proc_lock (the lock the sender holds), so the window is closed -- this
 * scanner is the belt to that braces: it is the only place that can prove the
 * claim "a thread sat in a park with a deliverable signal pending", and if it
 * ever fires it repairs the wake instead of leaving the world stopped.
 *
 * Called from the idle loop (~every 0.5 s) with no lock held. */
/* ---- RW_WAKEALL: rule 24(b) as an instrument ---------------------------
 *
 * "One-shot spurious-wake every queued waiter -- correct consumers just
 * re-check."  The game's stall is a waiter asleep on a ManualResetEventSlim
 * whose signalled bit is ALREADY 1 (`m_combinedState` bit 31, waiters=1) and
 * on which no futex wake was ever issued: the wait is satisfiable the moment
 * anybody touches the futex.  If a spurious wake un-sticks the loader, the
 * waiters are correct and the signal never arrived at the futex; if it does
 * not, the park was never on that key and the MRES is the wrong object.
 *
 * Gated at build time (`make RW_WAKEALL=1`); the shipping kernel is unchanged.
 */
#ifdef RW_WAKEALL
void linux_compat_spurious_wake_all(void) {
  static uint64_t last;
  static int rows;
  uint64_t now = timer_get_ms();
  if (now < 30000) return;
  if (last && now - last < 8000) return;
  last = now;
  int keys = 0, woke = 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (int i = 1; i < MAX_PROCESSES; i++) {
    if (!l_thr[i].owner || !l_thr[i].uaddr) continue;
    struct futex_ev ev = {0};
    int w = l_futex_wake_locked(l_thr[i].as, l_thr[i].uaddr, 1,
                                L_FUTEX_BITSET_MATCH_ANY, &ev);
    keys++;
    woke += w;
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  if (rows < 24) {
    rows++;
    struct kline k;
    kl_init(&k);
    kl_s(&k, "[FWAKE] t=");
    kl_i(&k, (long)(now / 1000));
    kl_s(&k, " keys=");
    kl_i(&k, keys);
    kl_s(&k, " woke=");
    kl_i(&k, woke);
    kl_c(&k, '\n');
    kl_emit(&k);
  }
}
#endif

int linux_compat_lost_wake_scan(void) {
#ifdef RW_WAKEALL
  linux_compat_spurious_wake_all();
#endif
  uint64_t now = timer_get_ms();
  int fixed = 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *t = process_get_pcb(i);
    if (!t || !(t->abi_flags & PROC_FLAG_LINUX_ABI))
      continue;
    if (t->state != PROC_STATE_BLOCKED && t->state != PROC_STATE_FUTEX)
      continue;
    if (t->park_since_ms == 0 || now - t->park_since_ms < 250)
      continue;
    int sig = linux_compat_sig_deliverable(t);
    if (!sig)
      continue;
    {
      static uint8_t lw_rows[MAX_PROCESSES];
      int li = (t->pid > 0 && t->pid < MAX_PROCESSES) ? t->pid : 0;
      if (li && lw_rows[li] < 4) {
        lw_rows[li]++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[LOSTW] pid=");
        kl_i(&kl, t->pid);
        kl_s(&kl, " sig=");
        kl_i(&kl, sig);
        kl_s(&kl, " st=");
        kl_i(&kl, t->state);
        kl_s(&kl, " wait_ms=");
        kl_i(&kl, (long)(now - t->park_since_ms));
        kl_s(&kl, " susp=");
        kl_i(&kl, t->sig_suspended);
        kl_s(&kl, " pend=");
        kl_hex(&kl, (unsigned long)(t->sig_pending | t->sig_pending_dir));
        kl_s(&kl, " mask=");
        kl_hex(&kl, (unsigned long)linux_compat_sigmask_get(t));
        kl_s(&kl, " -> re-wake\n");
        kl_emit(&kl);
      }
    }
    /* linux_compat_signal_interrupt() is exactly the wake the sender should
       have delivered; calling it here is the repair. */
    linux_compat_signal_interrupt(t);
    t->park_since_ms = 0;
    fixed++;
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return fixed;
}

/* ---- the table --------------------------------------------------------- */

const struct l_sysent l_tab_thr[] = {
    {L_SYS_clone, l_thr_clone, "clone"},
    {L_SYS_clone3, l_thr_clone3, "clone3"},
    {L_SYS_fork, l_thr_fork57, "fork"},
    {L_SYS_vfork, l_thr_vfork58, "vfork"},
    {L_SYS_HOS_VFORK_WAIT, l_thr_vfork_wait, "hos_vfork_wait"},
    {L_SYS_futex, l_thr_futex, "futex"},
    {L_SYS_exit, l_thr_exit, "exit"},
    {L_SYS_exit_group, l_thr_exit_group, "exit_group"},
    {L_SYS_arch_prctl, l_thr_arch_prctl, "arch_prctl"},
    {L_SYS_set_robust_list, l_thr_set_robust_list, "set_robust_list"},
    {L_SYS_get_robust_list, l_thr_get_robust_list, "get_robust_list"},
    {L_SYS_getcpu, l_thr_getcpu, "getcpu"},
    L_SYSENT_END};

#ifdef KERNEL_MODE_UNIT_TEST
/* ---- unit-tier hooks (src/kernel/linux_compat_pi_test.c) ----------------
 * The test drives the REAL word transitions above, not a copy of them, so a
 * regression in the futex handler fails the unit tier. */
int linux_compat_pi_test_acquire(uint32_t *word, uint32_t pid, int trylock) {
  return l_pi_acquire_word((uint64_t)(uintptr_t)word, pid, trylock);
}
int linux_compat_pi_test_release(uint32_t *word, uint32_t pid) {
  return l_pi_release_word((uint64_t)(uintptr_t)word, pid);
}
uint32_t linux_compat_pi_test_cas(uint32_t *word, uint32_t expect,
                                  uint32_t desire) {
  return l_pi_cas((uint64_t)(uintptr_t)word, expect, desire);
}

/* Unit-tier verification of the O(1) hash-bucketed futex wait queue:
 * FIFO wake ordering, immediate timeout unlink clearing l_fx_cnt[b], and
 * same-bucket hash-collision requeue without revisiting moved waiters. */
int linux_compat_futex_bucket_selftest(void) {
  int pids[3];
  struct process *ps[3];
  for (int k = 0; k < 3; k++) {
    pids[k] = process_create();
    if (pids[k] <= 0 || pids[k] >= MAX_PROCESSES) {
      for (int j = 0; j < k; j++) process_free(pids[j]);
      return -1;
    }
    ps[k] = process_get_pcb(pids[k]);
    linux_compat_thr_slot_reset(ps[k]);
  }
  struct addr_space *fake_as = (struct addr_space *)(uintptr_t)0xdeadbeef0000ULL;
  uint64_t uaddr1 = 0x70001000ULL;
  uint32_t b1 = l_fx_hash(fake_as, uaddr1);
  /* Find a distinct uaddr2 that hashes into the EXACT SAME bucket b1. */
  uint64_t uaddr2 = 0;
  for (uint64_t cand = uaddr1 + 4; cand < uaddr1 + 0x40000ULL; cand += 4) {
    if (l_fx_hash(fake_as, cand) == b1) {
      uaddr2 = cand;
      break;
    }
  }
  int rc = 0;
  if (!uaddr2) { rc = -2; goto out; }

  uint32_t cnt_before = __atomic_load_n(&l_fx_cnt[b1], __ATOMIC_SEQ_CST);
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);

  /* 1. Enqueue 3 waiters in order 0 -> 1 -> 2 on uaddr1. */
  for (int k = 0; k < 3; k++) {
    int sl = pids[k];
    l_thr[sl].owner = ps[k];
    l_thr[sl].used = 1;
    l_thr[sl].bitset = L_FUTEX_BITSET_MATCH_ANY;
    l_thr[sl].pi = 0;
    ps[k]->state = PROC_STATE_FUTEX;
    ps[k]->futex_uaddr = uaddr1;
    l_fx_key_set(&l_thr[sl], fake_as, uaddr1);
  }
  if (__atomic_load_n(&l_fx_cnt[b1], __ATOMIC_SEQ_CST) != cnt_before + 3u) {
    rc = -3;
    goto unlock_out;
  }

  /* 2. FIFO wake of 1 waiter must wake ps[0], leaving ps[1] and ps[2]. */
  struct futex_ev ev = {0};
  int w1 = l_futex_wake_locked(fake_as, uaddr1, 1, L_FUTEX_BITSET_MATCH_ANY, &ev);
  if (w1 != 1 || ev.nwoke != 1 || ev.woke_pids[0] != pids[0] ||
      ps[0]->state != PROC_STATE_READY || ps[1]->state != PROC_STATE_FUTEX ||
      __atomic_load_n(&l_fx_cnt[b1], __ATOMIC_SEQ_CST) != cnt_before + 2u) {
    rc = -4;
    goto unlock_out;
  }

  /* 3. Timeout cleanup on ps[1] must unlink immediately and decrement l_fx_cnt. */
  ps[1]->futex_uaddr = 0;
  ps[1]->state = PROC_STATE_READY;
  linux_compat_futex_timeout_locked(pids[1]);
  if (l_thr[pids[1]].fx_on != 0 ||
      __atomic_load_n(&l_fx_cnt[b1], __ATOMIC_SEQ_CST) != cnt_before + 1u) {
    rc = -5;
    goto unlock_out;
  }

  /* 4. Re-enqueue ps[0] and ps[1] alongside ps[2] on uaddr1, then requeue all
   *    3 to same-bucket colliding uaddr2 (verifies tail snapshot terminates). */
  for (int k = 0; k < 2; k++) {
    ps[k]->state = PROC_STATE_FUTEX;
    ps[k]->futex_uaddr = uaddr1;
    l_fx_key_set(&l_thr[pids[k]], fake_as, uaddr1);
  }
  int moved = l_futex_requeue_locked(fake_as, uaddr1, fake_as, uaddr2, 10);
  if (moved != 3 ||
      __atomic_load_n(&l_fx_cnt[b1], __ATOMIC_SEQ_CST) != cnt_before + 3u ||
      ps[0]->futex_uaddr != uaddr2 || ps[1]->futex_uaddr != uaddr2 ||
      ps[2]->futex_uaddr != uaddr2) {
    rc = -6;
    goto unlock_out;
  }

  /* 5. Wake on old uaddr1 must wake 0; wake all on uaddr2 must wake 3 and
   *    restore l_fx_cnt[b1] == cnt_before. */
  if (l_futex_wake_locked(fake_as, uaddr1, 10, L_FUTEX_BITSET_MATCH_ANY, 0) != 0) {
    rc = -7;
    goto unlock_out;
  }
  int w2 = l_futex_wake_locked(fake_as, uaddr2, 10, L_FUTEX_BITSET_MATCH_ANY, 0);
  if (w2 != 3 ||
      __atomic_load_n(&l_fx_cnt[b1], __ATOMIC_SEQ_CST) != cnt_before) {
    rc = -8;
    goto unlock_out;
  }

unlock_out:
  for (int k = 0; k < 3; k++) {
    l_fx_key_set(&l_thr[pids[k]], 0, 0);
    l_thr[pids[k]].used = 0;
    l_thr[pids[k]].owner = 0;
    ps[k]->futex_uaddr = 0;
    ps[k]->state = PROC_STATE_ALLOCATED;
  }
  spinlock_release_irqrestore(&proc_lock, flags);
out:
  for (int k = 0; k < 3; k++) process_free(pids[k]);
  return rc;
}
#endif

/* =========================================================================
 * Wave 2 IA-32e Section: set_thread_area / get_thread_area, IA-32 clone,
 * and 32-bit sigframe / rt_sigframe / sigreturn / rt_sigreturn.
 * ========================================================================= */
static uint32_t l_ia32_restorer[MAX_PROCESSES][HO_SIG_MAX];
static uint32_t l_ia32_sigflags[MAX_PROCESSES][HO_SIG_MAX];
static uint64_t l_ia32_samask[MAX_PROCESSES][HO_SIG_MAX];
static struct l_ia32_stack32 l_ia32_altstack[MAX_PROCESSES];

static uint32_t l_ia32_sigflags_get_fn(struct process *grp, int sig) {
  if (!grp || grp->pid < 0 || grp->pid >= MAX_PROCESSES ||
      sig <= 0 || sig >= HO_SIG_MAX)
    return 0;
  return l_ia32_sigflags[grp->pid][sig];
}

static uint64_t l_ia32_samask_get_fn(struct process *grp, int sig) {
  if (!grp || grp->pid < 0 || grp->pid >= MAX_PROCESSES ||
      sig <= 0 || sig >= HO_SIG_MAX)
    return 0;
  return l_ia32_samask[grp->pid][sig];
}

void linux_compat_ia32_restorer_set(struct process *grp, int sig, uint32_t r) {
  if (!grp || grp->pid < 0 || grp->pid >= MAX_PROCESSES ||
      sig <= 0 || sig >= HO_SIG_MAX)
    return;
  l_ia32_restorer[grp->pid][sig] = r;
}

uint32_t linux_compat_ia32_restorer_get(struct process *grp, int sig) {
  if (!grp || grp->pid < 0 || grp->pid >= MAX_PROCESSES ||
      sig <= 0 || sig >= HO_SIG_MAX)
    return 0;
  return l_ia32_restorer[grp->pid][sig];
}

void linux_compat_ia32_sig_copy(struct process *parent, struct process *child) {
  if (!parent || !child || parent->pid < 0 || parent->pid >= MAX_PROCESSES ||
      child->pid < 0 || child->pid >= MAX_PROCESSES)
    return;
  for (int i = 0; i < HO_SIG_MAX; i++) {
    l_ia32_restorer[child->pid][i] = l_ia32_restorer[parent->pid][i];
    l_ia32_sigflags[child->pid][i] = l_ia32_sigflags[parent->pid][i];
    l_ia32_samask[child->pid][i] = l_ia32_samask[parent->pid][i];
  }
}

void linux_compat_ia32_sig_clear(struct process *grp) {
  if (!grp || grp->pid < 0 || grp->pid >= MAX_PROCESSES) return;
  for (int i = 0; i < HO_SIG_MAX; i++) {
    l_ia32_restorer[grp->pid][i] = 0;
    l_ia32_sigflags[grp->pid][i] = 0;
    l_ia32_samask[grp->pid][i] = 0;
  }
  l_ia32_altstack[grp->pid].ss_sp = 0;
  l_ia32_altstack[grp->pid].ss_flags = 2; /* SS_DISABLE */
  l_ia32_altstack[grp->pid].ss_size = 0;
}

int linux_compat_ia32_sigaltstack(struct process *p, struct trap_frame *tf) {
  if (!p || p->pid < 0 || p->pid >= MAX_PROCESSES) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  uint64_t uss = l_arg(tf, 0);
  uint64_t uold = l_arg(tf, 1);
  struct l_ia32_stack32 oldst = l_ia32_altstack[p->pid];
  if (oldst.ss_sp == 0 && oldst.ss_size == 0) oldst.ss_flags = 2;
  if (uss) {
    struct l_ia32_stack32 st;
    if (l_copy_from_user(p, &st, uss, sizeof st) != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
    if ((uint32_t)st.ss_flags & ~(uint32_t)(1 | 2 | 0x80000000u)) {
      tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
      return 1;
    }
    if (st.ss_flags & 1) {
      tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
      return 1;
    }
    if (st.ss_flags & 2) {
      l_ia32_altstack[p->pid].ss_sp = 0;
      l_ia32_altstack[p->pid].ss_flags = 2;
      l_ia32_altstack[p->pid].ss_size = 0;
    } else {
      if (st.ss_size < 2048u) {
        tf->regs[0] = (uint64_t)(int64_t)-ENOMEM;
        return 1;
      }
      l_ia32_altstack[p->pid].ss_sp = st.ss_sp;
      l_ia32_altstack[p->pid].ss_flags = 0;
      l_ia32_altstack[p->pid].ss_size = st.ss_size;
    }
  }
  if (uold && l_copy_to_user(p, uold, &oldst, sizeof oldst) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return 1;
  }
  tf->regs[0] = 0;
  return 1;
}

int linux_compat_ia32_sigaction(struct process *p, struct trap_frame *tf,
                                  int is_rt) {
  int sig = (int)(int32_t)l_arg(tf, 0);
  uint64_t uact = l_arg(tf, 1);
  uint64_t uold = l_arg(tf, 2);
  if (is_rt) {
    uint64_t setsize = l_arg(tf, 3);
    if (setsize != 8) {
      tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
      return 1;
    }
  }
  struct process *grp = process_group(p);
  if (!grp || grp->pid < 0 || grp->pid >= MAX_PROCESSES) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  struct ho_sigaction ha, ho;
  uint8_t *zh = (uint8_t *)&ha;
  for (unsigned i = 0; i < sizeof ha; i++) zh[i] = 0;
  zh = (uint8_t *)&ho;
  for (unsigned i = 0; i < sizeof ho; i++) zh[i] = 0;
  int have_act = 0;
  uint32_t new_flags = 0, new_restorer = 0;
  uint64_t new_mask = 0;
  if (uact) {
    have_act = 1;
    if (is_rt) {
      struct l_ia32_rt_sigaction ka;
      if (l_copy_from_user(p, &ka, uact, sizeof ka) != 0) {
        tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
        return 1;
      }
      ha.sa_handler = (ka.l_sa_handler == 0xffffffffu) ? (uint64_t)-1 : (uint64_t)ka.l_sa_handler;
      new_flags = ka.l_sa_flags;
      new_restorer = ka.l_sa_restorer;
      new_mask = ((uint64_t)ka.l_sa_mask[1] << 32) | (uint64_t)ka.l_sa_mask[0];
    } else {
      struct l_ia32_sigaction ka;
      if (l_copy_from_user(p, &ka, uact, sizeof ka) != 0) {
        tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
        return 1;
      }
      ha.sa_handler = (ka.l_sa_handler == 0xffffffffu) ? (uint64_t)-1 : (uint64_t)ka.l_sa_handler;
      new_flags = ka.l_sa_flags;
      new_restorer = ka.l_sa_restorer;
      new_mask = (uint64_t)ka.l_sa_mask;
    }
    ha.sa_mask[0] = new_mask;
    ha.sa_flags = (int)new_flags;
    ha.sa_restorer = new_restorer;
    if (ha.sa_handler > 1 && (!(new_flags & L_SA_RESTORER) || ha.sa_restorer == 0)) {
      ha.sa_restorer = L_IA32_VDSO_VA +
                       ((new_flags & L_SA_SIGINFO) ? L_IA32_VDSO_RTSIGRET_OFF
                                                   : L_IA32_VDSO_SIGRET_OFF);
    }
  }
  int rc = process_sigaction(sig, have_act ? &ha : 0, uold ? &ho : 0);
  if (rc < 0) {
    tf->regs[0] = (uint64_t)(int64_t)rc;
    return 1;
  }
  uint32_t old_flags = 0, old_rest = 0;
  uint64_t old_mask = 0;
  if (sig > 0 && sig < HO_SIG_MAX) {
    old_flags = l_ia32_sigflags[grp->pid][sig];
    old_rest = l_ia32_restorer[grp->pid][sig];
    old_mask = l_ia32_samask[grp->pid][sig];
    if (have_act) {
      l_ia32_sigflags[grp->pid][sig] = new_flags;
      l_ia32_restorer[grp->pid][sig] = new_restorer;
      l_ia32_samask[grp->pid][sig] =
          new_mask & ~((1ull << (L_SIGKILL - 1)) | (1ull << (L_SIGSTOP - 1)));
    }
  }
  if (uold) {
    if (is_rt) {
      struct l_ia32_rt_sigaction ko;
      ko.l_sa_handler = (uint32_t)ho.sa_handler;
      ko.l_sa_flags = old_flags;
      ko.l_sa_restorer = old_rest ? old_rest : (uint32_t)ho.sa_restorer;
      ko.l_sa_mask[0] = (uint32_t)old_mask;
      ko.l_sa_mask[1] = (uint32_t)(old_mask >> 32);
      if (l_copy_to_user(p, uold, &ko, sizeof ko) != 0) {
        tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
        return 1;
      }
    } else {
      struct l_ia32_sigaction ko;
      ko.l_sa_handler = (uint32_t)ho.sa_handler;
      ko.l_sa_mask = (uint32_t)old_mask;
      ko.l_sa_flags = old_flags;
      ko.l_sa_restorer = old_rest ? old_rest : (uint32_t)ho.sa_restorer;
      if (l_copy_to_user(p, uold, &ko, sizeof ko) != 0) {
        tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
        return 1;
      }
    }
  }
  tf->regs[0] = 0;
  return 1;
}

static uint16_t l_ia32_sanitize_seg(uint32_t cpu, uint16_t sel,
                                    const uint64_t tls_desc[3]) {
  if (sel == 0 || sel == X64_USER_DS) return sel;
  uint16_t idx = sel >> 3;
  if ((sel & 3u) != 3u || idx < X64_TLS_GDT_BASE_IDX ||
      idx >= X64_TLS_GDT_BASE_IDX + 3 || cpu >= MAX_CPUS)
    return 0;
  uint64_t d = tls_desc[idx - X64_TLS_GDT_BASE_IDX];
  return (d & (1ULL << 47)) ? sel : 0;
}

static void l_ia32_apply_tls_slot(struct process *p, int slot, uint64_t desc,
                                  uint32_t base_addr) {
  p->ia32_tls_desc[slot] = desc;
  p->ia32_tls_base[slot] = desc ? base_addr : 0u;
  uint64_t rfl = 0;
  __asm__ volatile("pushfq; pop %0; cli" : "=r"(rfl));
  uint32_t cpu = get_cpuid();
  if (cpu < MAX_CPUS)
    cpu_gdt[cpu][X64_TLS_GDT_BASE_IDX + slot] = desc;
  uint16_t sel = (uint16_t)(((X64_TLS_GDT_BASE_IDX + slot) << 3) | 3u);
  if (p->ia32_gs == sel) {
    p->ia32_gs_base = (uint64_t)p->ia32_tls_base[slot];
    uint16_t load_sel = desc ? sel : 0;
    __asm__ volatile("mov %0, %%gs" : : "r"(load_sel));
    uint64_t ugs = p->ia32_gs_base;
    __asm__ volatile("wrmsr" : : "a"((uint32_t)ugs),
                     "d"((uint32_t)(ugs >> 32)), "c"(0xC0000102u));
    if (cpu < MAX_CPUS) {
      uint64_t kgs = (uint64_t)(uintptr_t)&cpu_locals[cpu];
      __asm__ volatile("wrmsr" : : "a"((uint32_t)kgs),
                       "d"((uint32_t)(kgs >> 32)), "c"(0xC0000101u));
    }
  }
  if (rfl & 0x200ULL) __asm__ volatile("sti");
}

int linux_compat_ia32_set_thread_area(struct process *p, struct trap_frame *tf) {
  uint64_t udesc = l_arg(tf, 0);
  struct l_ia32_user_desc d;
  if (!p || !udesc || l_copy_from_user(p, &d, udesc, sizeof d) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return 1;
  }
  int slot = -1;
  if (d.entry_number == -1) {
    for (int i = 0; i < 3; i++) {
      if (p->ia32_tls_desc[i] == 0) { slot = i; break; }
    }
    if (slot < 0) {
      tf->regs[0] = (uint64_t)(int64_t)-ESRCH;
      return 1;
    }
    d.entry_number = X64_TLS_GDT_BASE_IDX + slot;
    if (l_copy_to_user(p, udesc, &d.entry_number, sizeof(int32_t)) != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
  } else {
    slot = d.entry_number - X64_TLS_GDT_BASE_IDX;
    if (slot < 0 || slot >= 3) {
      tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
      return 1;
    }
  }
  uint64_t desc = l_ia32_encode_user_desc(&d);
  l_ia32_apply_tls_slot(p, slot, desc, d.base_addr);
  tf->regs[0] = 0;
  return 1;
}

int linux_compat_ia32_get_thread_area(struct process *p, struct trap_frame *tf) {
  uint64_t udesc = l_arg(tf, 0);
  struct l_ia32_user_desc d;
  if (!p || !udesc || l_copy_from_user(p, &d, udesc, sizeof d) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return 1;
  }
  int slot = d.entry_number - X64_TLS_GDT_BASE_IDX;
  if (slot < 0 || slot >= 3) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  uint64_t desc = p->ia32_tls_desc[slot];
  if (desc == 0) {
    d.base_addr = 0;
    d.limit = 0;
    d.flags = L_UD_SEG_NOT_PRESENT | L_UD_READ_EXEC_ONLY;
  } else {
    d.base_addr = p->ia32_tls_base[slot];
    d.limit = (uint32_t)((desc & 0xFFFFu) | ((desc >> 32) & 0xF0000u));
    uint32_t fl = 0;
    uint8_t access = (uint8_t)(desc >> 40);
    uint8_t gran = (uint8_t)(desc >> 48);
    if (gran & 0x40u) fl |= L_UD_SEG_32BIT;
    if (gran & 0x80u) fl |= L_UD_LIMIT_IN_PAGES;
    if (gran & 0x10u) fl |= L_UD_USEABLE;
    if (!(access & 0x80u)) fl |= L_UD_SEG_NOT_PRESENT;
    if (access & 0x08u) {
      fl |= (2u << L_UD_CONTENTS_SHIFT);
      if (!(access & 0x02u)) fl |= L_UD_READ_EXEC_ONLY;
    } else {
      if (access & 0x04u) fl |= (1u << L_UD_CONTENTS_SHIFT);
      if (!(access & 0x02u)) fl |= L_UD_READ_EXEC_ONLY;
    }
    d.flags = fl;
  }
  tf->regs[0] = (l_copy_to_user(p, udesc, &d, sizeof d) == 0)
                    ? 0
                    : (uint64_t)(int64_t)-EFAULT;
  return 1;
}

int linux_compat_ia32_clone_settls(struct process *caller, struct process *child,
                                   uint64_t udesc_va) {
  if (!caller || !child || !udesc_va) return -EINVAL;
  struct l_ia32_user_desc d;
  if (l_copy_from_user(caller, &d, udesc_va, sizeof d) != 0)
    return -EFAULT;
  int slot = -1;
  if (d.entry_number == -1) {
    for (int i = 0; i < 3; i++) {
      if (child->ia32_tls_desc[i] == 0) { slot = i; break; }
    }
    if (slot < 0) slot = 0;
    d.entry_number = X64_TLS_GDT_BASE_IDX + slot;
  } else {
    slot = d.entry_number - X64_TLS_GDT_BASE_IDX;
    if (slot < 0 || slot >= 3) return -EINVAL;
  }
  uint64_t desc = l_ia32_encode_user_desc(&d);
  child->ia32_tls_desc[slot] = desc;
  child->ia32_tls_base[slot] = desc ? d.base_addr : 0u;
  uint16_t sel = (uint16_t)(((X64_TLS_GDT_BASE_IDX + slot) << 3) | 3u);
  if (child->ia32_gs == sel || child->ia32_gs == 0) {
    child->ia32_gs = desc ? sel : 0;
    child->ia32_gs_base = (uint64_t)child->ia32_tls_base[slot];
  }
  return 0;
}

int linux_compat_ia32_clone(struct process *p, struct trap_frame *tf) {
  /* i386 clone(120): ebx=flags, ecx=stack, edx=ptid, esi=tls, edi=ctid */
  uint64_t flags = l_arg(tf, 0) & 0xffffffffULL;
  uint64_t stack = l_arg(tf, 1);
  uint64_t ptid = l_arg(tf, 2);
  uint64_t tls = l_arg(tf, 3);
  uint64_t ctid = l_arg(tf, 4);
  if ((flags & CLONE_SETTLS) && tls) {
    struct l_ia32_user_desc probe;
    if (l_copy_from_user(p, &probe, tls, sizeof probe) != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
    if (probe.entry_number != -1 &&
        (probe.entry_number < X64_TLS_GDT_BASE_IDX ||
         probe.entry_number >= X64_TLS_GDT_BASE_IDX + 3)) {
      tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
      return 1;
    }
  }
  uint64_t pidfd_uptr = (flags & L_CLONE_PIDFD) ? ptid : 0;
  return l_thr_clone_common(p, tf, flags, flags & L_CLONE_CSIGNAL, stack, ptid,
                            ctid, tls, pidfd_uptr, 0);
}

int linux_compat_ia32_clone3(struct process *p, struct trap_frame *tf) {
  return l_thr_clone3(p, tf);
}

int linux_compat_ia32_set_tid_address(struct process *p, struct trap_frame *tf) {
  if (!p) { tf->regs[0] = (uint64_t)(int64_t)-EINVAL; return 1; }
  p->clear_child_tid = l_arg(tf, 0);
  tf->regs[0] = (uint64_t)(int64_t)linux_ns_gettid(p);
  return 1;
}

int linux_compat_ia32_set_robust_list(struct process *p, struct trap_frame *tf) {
  /* 32-bit robust_list_head is 12 bytes (3 x u32). Accept len == 12 cleanly. */
  if ((uint32_t)l_arg(tf, 1) != 12u) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  uint64_t head = l_arg(tf, 0);
  if (head && vm_touch(p, head, 12, 0) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return 1;
  }
  int slot = l_thr_slot_of(p, 1);
  if (slot >= 0) {
    l_thr[slot].robust_head = head;
    l_thr[slot].robust32 = 1;
  }
  tf->regs[0] = 0;
  return 1;
}

int linux_compat_ia32_get_robust_list(struct process *p, struct trap_frame *tf) {
  int32_t pid = (int32_t)l_arg(tf, 0);
  uint64_t uhead = l_arg(tf, 1);
  uint64_t ulen = l_arg(tf, 2);
  struct process *t = 0;
  if (pid == 0)
    t = current_process();
  else if (pid > 0 && pid < MAX_PROCESSES)
    t = process_get_pcb(pid);
  if (!t) {
    tf->regs[0] = (uint64_t)(int64_t)-ESRCH;
    return 1;
  }
  if (process_group(t)->pid != process_group(p)->pid) {
    tf->regs[0] = (uint64_t)(int64_t)-EPERM;
    return 1;
  }
  int slot = l_thr_slot_of(t, 0);
  uint32_t head = (slot >= 0 && l_thr[slot].robust32)
                      ? (uint32_t)l_thr[slot].robust_head
                      : 0;
  uint32_t len = 12;
  if (uhead && l_copy_to_user(p, uhead, &head, 4) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return 1;
  }
  if (ulen && l_copy_to_user(p, ulen, &len, 4) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
    return 1;
  }
  tf->regs[0] = 0;
  return 1;
}

int linux_compat_ia32_futex(struct process *p, struct trap_frame *tf) {
  return l_thr_futex(p, tf);
}

static void l_ia32_fill_sc(struct l_ia32_sigcontext *sc, struct process *p,
                           struct trap_frame *tf, uint64_t mask,
                           uint64_t fault_addr) {
  sc->gs = p->ia32_gs;
  sc->fs = p->ia32_fs;
  sc->es = X64_USER_DS;
  sc->ds = X64_USER_DS;
  sc->di = (uint32_t)tf->regs[5];
  sc->si = (uint32_t)tf->regs[4];
  sc->bp = (uint32_t)tf->regs[6];
  sc->sp = (uint32_t)tf->lr;
  sc->bx = (uint32_t)tf->regs[1];
  sc->dx = (uint32_t)tf->regs[3];
  sc->cx = (uint32_t)tf->regs[2];
  sc->ax = (uint32_t)tf->regs[0];
  sc->trapno = (uint32_t)tf->vector;
  sc->err = (uint32_t)tf->error_code;
  sc->ip = (uint32_t)tf->elr;
  sc->cs = (uint16_t)tf->cs;
  sc->flags = (uint32_t)tf->spsr;
  sc->sp_at_signal = (uint32_t)tf->lr;
  sc->ss = (uint16_t)tf->ss;
  sc->fpstate = 0;
  sc->oldmask = (uint32_t)mask;
  sc->cr2 = (uint32_t)fault_addr;
}

static int l_sf_plant_ia32(struct process *p, struct process *cur,
                           struct process *grp, struct trap_frame *tf, int sig,
                           int code, uint64_t fault_addr) {
  (void)cur;
  uint64_t handler = grp->sig_handler[sig];
  int flags = l_ia32_sigflags_get_fn(grp, sig);
  int is_rt = (flags & L_SA_SIGINFO) != 0;
  uint32_t restorer = linux_compat_ia32_restorer_get(grp, sig);
  if (!restorer && (flags & L_SA_RESTORER))
    restorer = (uint32_t)grp->sig_restorer;
  if (!restorer)
    restorer = (uint32_t)(L_IA32_VDSO_VA +
                          (is_rt ? L_IA32_VDSO_RTSIGRET_OFF : L_IA32_VDSO_SIGRET_OFF));
  if (!l_user_ok(p, restorer, 4, 0)) {
    l_sf_fail(p, sig, tf, "ia32-restorer", restorer);
    return 0;
  }

  uint64_t sp = (uint32_t)tf->lr;
  uint64_t asp = 0, asize = 0;
  int astate = 2;
  int on_altstack = 0;
  if (p->pid >= 0 && p->pid < MAX_PROCESSES &&
      l_ia32_altstack[p->pid].ss_sp != 0 &&
      l_ia32_altstack[p->pid].ss_flags == 0) {
    asp = l_ia32_altstack[p->pid].ss_sp;
    asize = l_ia32_altstack[p->pid].ss_size;
    astate = 0;
  }
  if ((flags & L_SA_ONSTACK) != 0 && astate == 0 && asp && asize >= 2048u &&
      (sp < asp || sp > asp + asize)) {
    sp = (uint32_t)(asp + asize);
    on_altstack = 1;
  }

  uint64_t mask = linux_compat_sigmask_get(p);
  uint32_t fsz = is_rt ? (uint32_t)sizeof(struct l_ia32_rt_sigframe)
                       : (uint32_t)sizeof(struct l_ia32_sigframe);
  if (sp < (uint64_t)fsz + 64u) {
    l_sf_fail(p, sig, tf, "ia32-sp-tight", sp);
    return 0;
  }
  uint32_t base = (uint32_t)(((sp - fsz) & ~0xFu) - 4u);
  if (vm_touch(p, base, fsz, 1) != 0 || vm_touch(p, (uint64_t)base - 320u, fsz + 320u, 1) != 0) {
    l_sf_fail(p, sig, tf, "ia32-touch", base);
    return 0;
  }

  if (is_rt) {
    struct l_ia32_rt_sigframe sf;
    uint8_t *zb = (uint8_t *)&sf;
    for (unsigned i = 0; i < sizeof sf; i++) zb[i] = 0;
    sf.pretcode = restorer;
    sf.sig = sig;
    sf.pinfo = base + (uint32_t)__builtin_offsetof(struct l_ia32_rt_sigframe, info);
    sf.puc = base + (uint32_t)__builtin_offsetof(struct l_ia32_rt_sigframe, uc);
    sf.info.si_signo = sig;
    sf.info.si_code = code;
    if (sig == HO_SIGSEGV || sig == HO_SIGBUS || sig == HO_SIGFPE ||
        sig == HO_SIGILL || sig == 5 /* SIGTRAP */) {
      sf.info._fields[0] = (uint32_t)fault_addr;
    } else {
      sf.info._fields[0] = (uint32_t)grp->pid;
      sf.info._fields[1] = 0u;
    }
    sf.uc.uc_flags = 0;
    sf.uc.uc_link = 0;
    if (asp && asize) {
      sf.uc.uc_stack.ss_sp = (uint32_t)asp;
      sf.uc.uc_stack.ss_flags = on_altstack ? 1 : astate;
      sf.uc.uc_stack.ss_size = (uint32_t)asize;
    } else {
      sf.uc.uc_stack.ss_flags = 2; /* SS_DISABLE */
    }
    l_ia32_fill_sc(&sf.uc.uc_mcontext, p, tf, mask, fault_addr);
    sf.uc.uc_sigmask[0] = (uint32_t)mask;
    sf.uc.uc_sigmask[1] = (uint32_t)(mask >> 32);
    if (vm_kwrite(p, base, &sf, (int)sizeof sf) != 0) return 0;
    tf->regs[3] = sf.pinfo;
    tf->regs[2] = sf.puc;
  } else {
    struct l_ia32_sigframe sf;
    uint8_t *zb = (uint8_t *)&sf;
    for (unsigned i = 0; i < sizeof sf; i++) zb[i] = 0;
    sf.pretcode = restorer;
    sf.sig = sig;
    l_ia32_fill_sc(&sf.sc, p, tf, mask, fault_addr);
    sf.extramask = (uint32_t)(mask >> 32);
    if (vm_kwrite(p, base, &sf, (int)sizeof sf) != 0) return 0;
  }

  tf->regs[0] = (uint64_t)(uint32_t)sig;
  tf->elr = handler;
  tf->lr = base;
  tf->cs = X64_USER32_CS;
  tf->ss = X64_USER_DS;
  tf->spsr &= ~(uint64_t)0x400ULL;
  arch_set_user_sp(base);
  return 1;
}

int linux_compat_ia32_sigreturn(struct process *p, struct trap_frame *tf,
                                  int is_rt) {
  struct process *cur = current_process();
  uint32_t sp = (uint32_t)tf->lr;
  if (!cur || !p || sp < 16u) {
    tf->regs[0] = (uint64_t)(int64_t)-EINVAL;
    return 1;
  }
  struct l_ia32_sigcontext sc;
  uint64_t mask = 0;
  if (is_rt) {
    uint32_t base = sp - 4u;
    struct l_ia32_ucontext uc;
    if (l_copy_from_user(p, &uc,
                         (uint64_t)base +
                             __builtin_offsetof(struct l_ia32_rt_sigframe, uc),
                         sizeof uc) != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
    sc = uc.uc_mcontext;
    mask = ((uint64_t)uc.uc_sigmask[1] << 32) | (uint64_t)uc.uc_sigmask[0];
  } else {
    uint32_t base = sp - 8u;
    uint32_t extramask = 0;
    if (l_copy_from_user(p, &sc,
                         (uint64_t)base +
                             __builtin_offsetof(struct l_ia32_sigframe, sc),
                         sizeof sc) != 0 ||
        l_copy_from_user(p, &extramask,
                         (uint64_t)base +
                             __builtin_offsetof(struct l_ia32_sigframe, extramask),
                         sizeof extramask) != 0) {
      tf->regs[0] = (uint64_t)(int64_t)-EFAULT;
      return 1;
    }
    mask = ((uint64_t)extramask << 32) | (uint64_t)sc.oldmask;
  }

  tf->regs[5] = sc.di;
  tf->regs[4] = sc.si;
  tf->regs[6] = sc.bp;
  tf->regs[1] = sc.bx;
  tf->regs[3] = sc.dx;
  tf->regs[2] = sc.cx;
  tf->regs[0] = sc.ax;
  tf->elr = sc.ip;
  tf->lr = sc.sp;
  tf->cs = X64_USER32_CS;
  tf->ss = X64_USER_DS;
  tf->spsr = (tf->spsr & ~0xCD5ULL) | ((uint64_t)sc.flags & 0xCD5ULL) | 0x200ULL;
  arch_set_user_sp(sc.sp);

  {
    uint64_t rfl = 0;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(rfl));
    uint32_t cpu = get_cpuid();
    uint16_t ngs = l_ia32_sanitize_seg(cpu, sc.gs, p->ia32_tls_desc);
    uint16_t nfs = l_ia32_sanitize_seg(cpu, sc.fs, p->ia32_tls_desc);
    p->ia32_gs = ngs;
    p->ia32_fs = nfs;
    if (ngs >= (X64_TLS_GDT_BASE_IDX << 3)) {
      int slot = (ngs >> 3) - X64_TLS_GDT_BASE_IDX;
      p->ia32_gs_base = (uint64_t)p->ia32_tls_base[slot];
    } else if (ngs == 0) {
      p->ia32_gs_base = 0;
    }
    __asm__ volatile("mov %0, %%fs; mov %1, %%gs" : : "r"(nfs), "r"(ngs));
    uint64_t ugs = p->ia32_gs_base;
    __asm__ volatile("wrmsr" : : "a"((uint32_t)ugs),
                     "d"((uint32_t)(ugs >> 32)), "c"(0xC0000102u));
    if (cpu < MAX_CPUS) {
      uint64_t kgs = (uint64_t)(uintptr_t)&cpu_locals[cpu];
      __asm__ volatile("wrmsr" : : "a"((uint32_t)kgs),
                       "d"((uint32_t)(kgs >> 32)), "c"(0xC0000101u));
    }
    if (rfl & 0x200ULL) __asm__ volatile("sti");
  }

  linux_compat_sigmask_set(p, mask);
  if (cur->sig_in_handler > 0) cur->sig_in_handler--;
  return 1;
}
#else /* !__x86_64__ */
/*
 * aarch64: no Linux ABI, so no signal frames and no futex queue.  Shared code
 * (pipe.c and the compat callers) checks these weak hooks, and the unit tier
 * links the PI-futex suite; keep both resolving so an ARM build is not
 * undefined-symbol-clean by accident.  linux_compat_sig_deliverable() is 0
 * because ARM has no Linux-ABI signal delivery; the trace is x64-only.
 */
__attribute__((weak)) int linux_compat_sig_deliverable(struct process *p) {
  (void)p;
  return 0;
}
void futex_trace_note(struct futex_ev *ev) { (void)ev; }

/* Weak fallback when linux_compat_arm64.c is not linked. */
__attribute__((weak)) int linux_compat_sigreturn(struct process *p, struct trap_frame *tf) {
  (void)p;
  (void)tf;
  return 0;
}

#ifdef KERNEL_MODE_UNIT_TEST
/* The PI-futex suite drives x86-64 futex words (see unit_test.c guard). */
int linux_compat_pi_test_acquire(uint32_t *word, uint32_t pid, int trylock) {
  (void)word;
  (void)pid;
  (void)trylock;
  return 0;
}
int linux_compat_pi_test_release(uint32_t *word, uint32_t pid) {
  (void)word;
  (void)pid;
  return 0;
}
uint32_t linux_compat_pi_test_cas(uint32_t *word, uint32_t expect,
                                  uint32_t desire) {
  (void)word;
  (void)expect;
  (void)desire;
  return 0;
}
int linux_compat_futex_bucket_selftest(void) { return 0; }
#endif
#endif /* __x86_64__ */
