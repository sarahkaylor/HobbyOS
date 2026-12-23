/* Lock-scope audit + the blocking lock (ylock_t).
 *
 * Two things live here on purpose, because they are two halves of one idea:
 *
 *   1. THE MEASUREMENT.  The kernel is only allowed to mask interrupts when it
 *      genuinely has to (state an interrupt handler also touches).  Everywhere
 *      else it must use ylock_t, which never masks IRQs, or a plain
 *      spinlock_t, which is short.  Masking IRQs to protect a lock that only
 *      process context ever takes is the defect this file makes visible:
 *      it serialises unrelated threads, stops device interrupts from entering
 *      the kernel on that core, and -- when the holder sleeps in a device
 *      read -- strands the whole machine.
 *
 *   2. THE GUARD RAIL.  Converting call sites once is not enough; the next
 *      agent session will add `spinlock_acquire_irqsave` around new state and
 *      quietly undo it.  So the audit runs in EVERY build, and the test tiers
 *      assert on its counters.  The three failures it can name are:
 *
 *        [BLOCKHOLD]      a thread reached a blocking point holding a
 *                         spinlock.  That is the wedge: the holder parks and
 *                         never releases, and every other CPU queues behind it.
 *        [LOCKERR]        a lock was taken in a context its class forbids:
 *                         MUTEX-IN-IRQ (an IRQ handler cannot park) or
 *                         MUTEX-UNDER-PROCLOCK (the documented inversion that
 *                         closes a cycle against any proc_lock holder doing
 *                         filesystem work).
 *        [MUTEX-SELF]     a CPU re-acquired a lock it already held.  Before
 *                         this instrument that was a silent, unnamed hang; the
 *                         ARM unit suite was wedged on exactly such a site.
 *
 * THE CLOCK.  The IRQ-off gate must measure time the GUEST spent with
 * interrupts masked, and the kernel's cheap clock (timer_get_us) is a TSC wall
 * clock, so it counts anything the host does while this vCPU is not running.
 * Two things had to be told apart on the nested-KVM linuxci runner, where the
 * gate was red on every branch with a 110-125 ms window attributed to no lock
 * (docs/lock-scope.md §4a):
 *
 *   1. vCPU preemption.  KVM publishes per-vCPU steal time in the record the
 *      CPU already registers for PV TLB flush; timer_steal_us() reads it and
 *      each window is charged (wall - steal).  It turned out to be 22 us of a
 *      117 ms window -- so not this -- but the subtraction is right, and it is
 *      what keeps a genuinely oversubscribed runner from failing the gate.
 *   2. What the window actually contained.  The instrument therefore records
 *      the call site that masked and the console bytes the window pushed
 *      (cons_hw_bytes), and prints both with the raw wall window.  That is how
 *      the 117 ms was named: virtio_gpu_flush_rects() copying a screen into a
 *      device BAR pixel by pixel with interrupts off, 20x cheaper under TCG
 *      because a store there is a host write and not an exit.  The fix belongs
 *      in that code, and the budget did not move.
 *
 * Counters are plain per-CPU writes; nothing here feeds a scheduling decision.
 */

#include <stdint.h>
#include "lock.h"
#include "kline.h"
#include "console.h"
#include "process.h"
#include "timer.h"

extern uint32_t get_cpuid(void);
extern void uart_puts(const char *s);
extern void print_int(int v);

#define LS_HELD_SLOTS 8

/* ---------------------------------------------------------------------------
 * Registry: lock -> {name, rank, class}.
 *
 * Two-probe open addressing keyed on the address, because the class check runs
 * on every acquisition and a linear scan over ~600 file-slot locks would cost
 * more than the lock.  Re-registration overwrites in place.
 * ------------------------------------------------------------------------- */
#define LS_REG_SLOTS 4096 /* power of two */
/* Open addressing needs a probe budget deeper than the worst run in the table.
 * With the file-table's 512 stride-walked locks the 4-probe original dropped a
 * registration once the merge brought the lock count up (measured: 1 drop,
 * reg_used well under LS_REG_SLOTS -- a cluster, not a full table).  A cluster
 * is exactly what the "never fail silently" rule must not turn into a lost
 * audit row: probe 16 before declaring the table unable to hold the lock. */
#define LS_REG_PROBES 16

struct ls_reg {
  const void *lk;
  const char *name;
  int rank;
  int cls;
};

static struct ls_reg ls_reg[LS_REG_SLOTS];
/* Registration must never fail silently: a lock the audit does not know is a
 * lock whose class check and BLOCKHOLD coverage quietly do not exist.  Counted
 * and printed in [LOCKHEALTH] so a table too small is a visible defect. */
static volatile uint32_t ls_reg_dropped;
/* Filled slots, so "the table is 90% full" is visible before it starts dropping. */
static volatile uint32_t ls_reg_used;

static uint32_t ls_hash(const void *p) {
  /* Fibonacci (multiplicative) hashing on the ADDRESS, taking the TOP bits.
   * The first version mixed with v>>3 and masked the LOW bits, which clusters
   * catastrophically for array-of-struct locks: registration walks a stride the
   * table also strides by, so 512 file-slot locks landed on 256 buckets and the
   * 4-probe insert silently dropped later registrations (measured: the test
   * suite's own locks vanished and a rank violation read as 0).  Take the high
   * bits of a multiplicative spread instead -- that is independent of stride. */
  uint64_t v = (uint64_t)(uintptr_t)p;
  uint64_t h = v * 0x9E3779B97F4A7C15ULL;
  return (uint32_t)(h >> 52) & (LS_REG_SLOTS - 1);
}

void lock_register(const void *lock, const char *name, int rank, int cls) {
  if (!lock || !name)
    return;
  uint32_t h = ls_hash(lock);
  for (uint32_t i = 0; i < LS_REG_PROBES; i++) {
    struct ls_reg *e = &ls_reg[(h + i) & (LS_REG_SLOTS - 1)];
    if (e->lk == lock) { /* re-registration: update in place */
      e->name = name;
      e->rank = rank;
      e->cls = cls;
      return;
    }
    if (e->lk == 0) {
      e->lk = lock;
      e->name = name;
      e->rank = rank;
      e->cls = cls;
      ls_reg_used++;
      return;
    }
  }
  /* Table full or four collisions.  Counted, never silent (see above). */
  ls_reg_dropped++;
}

static const struct ls_reg *ls_lookup(const void *lock) {
  if (!lock)
    return 0;
  uint32_t h = ls_hash(lock);
  for (uint32_t i = 0; i < LS_REG_PROBES; i++) {
    const struct ls_reg *e = &ls_reg[(h + i) & (LS_REG_SLOTS - 1)];
    if (e->lk == lock)
      return e;
    if (e->lk == 0)
      return 0;
  }
  return 0;
}

const char *lock_name(const void *lock) {
  const struct ls_reg *e = ls_lookup(lock);
  return e ? e->name : "?";
}

int lock_rank(const void *lock) {
  const struct ls_reg *e = ls_lookup(lock);
  return e ? e->rank : -1;
}

int lock_class(const void *lock) {
  const struct ls_reg *e = ls_lookup(lock);
  return e ? e->cls : -1;
}

/* ---------------------------------------------------------------------------
 * Per-CPU audit state.
 * ------------------------------------------------------------------------- */
/* C1-k7 (docs/cp-k7.md §3): one cache-line-aligned record per CPU.  These
 * were [MAX_CPUS] arrays -- ls_in_irq was eight bytes for all eight CPUs --
 * that every trap (in_irq) and every spinlock acquire/release (the held
 * stack, the IRQ-off window) wrote, so each write pulled a line another CPU
 * had just written. */
struct ls_cpu_state {
  volatile uint64_t held[LS_HELD_SLOTS];
  volatile uint64_t held_pc[LS_HELD_SLOTS];
  volatile uint64_t irqoff_start, irqoff_total, irqoff_max, irqoff_max_lock, irqoff_max_pc;
  /* Host steal inside IRQ-off windows: wall_us - steal_us is the number the
   * gate uses.  Kept per CPU as a separate total so "the runner descheduled
   * this vCPU" stays visible instead of silently vanishing from the report. */
  volatile uint64_t irqoff_start_steal, irqoff_steal_total, irqoff_wall_max;
  /* Console bytes pushed inside the window, and the same for the worst one:
   * a console byte is a port exit (see console.h cons_hw_bytes), so this is
   * what tells "the code computed with interrupts masked" from "the code
   * printed with interrupts masked". */
  volatile uint64_t irqoff_start_bytes, irqoff_max_bytes, irqoff_cons_total;
  /* Call site that opened and closed the worst window.  When no lock is held
   * at either end (worst_lock=-) this is the only thing that can name the
   * code, and it is what a symbol lookup needs. */
  volatile uint64_t irqoff_start_pc, irqoff_max_begin_pc, irqoff_max_end_pc;
  volatile uint64_t preempt_site;
  volatile int32_t preempt;
  volatile uint8_t held_n, irqoff_nest, irqoff_active, in_irq;
} __attribute__((aligned(64)));
static struct ls_cpu_state ls_pc[MAX_CPUS];

static volatile uint32_t ls_blockhold;
static volatile uint32_t ls_selflock;
static volatile uint32_t ls_classerr;
static volatile uint32_t ls_irqmask_calls;
static volatile uint32_t ls_ylock_spins;
static volatile uint32_t ls_ylock_steals;
uint32_t lock_audit_ylock_stalls(void) { return ls_ylock_spins; }
uint32_t lock_audit_ylock_steals(void) { return ls_ylock_steals; }

/* Report memo: one line per (site, lock) pair is enough to name a bug once. */
#define LS_MEMO 24
static struct {
  const char *what;
  const void *lk;
} ls_memo[LS_MEMO];

/* Returns 1 when this (what, lock) pair has not been reported yet. */
static int ls_memo_new(const char *what, const void *lk) {
  for (uint32_t i = 0; i < LS_MEMO; i++) {
    if (ls_memo[i].what == what && ls_memo[i].lk == lk)
      return 0;
    if (!ls_memo[i].what) {
      ls_memo[i].what = what;
      ls_memo[i].lk = lk;
      return 1;
    }
  }
  return 0; /* memo full: stay quiet rather than flood the console */
}

static void ls_report(const char *tag, const char *what, const void *lk,
                      uint64_t a, uint64_t b) {
  struct kline k;
  kl_init(&k);
  kl_s(&k, tag);
  if (what) {
    kl_s(&k, " site=");
    kl_s(&k, what);
  }
  if (lk) {
    kl_s(&k, " lock=");
    kl_s(&k, lock_name(lk));
    kl_s(&k, " addr=");
    kl_hex(&k, (uint64_t)(uintptr_t)lk);
  }
  if (a) {
    kl_s(&k, " pc=");
    kl_hex(&k, a);
  }
  if (b) {
    kl_s(&k, " extra=");
    kl_hex(&k, b);
  }
  kl_s(&k, " cpu=");
  kl_i(&k, (long)get_cpuid());
  kl_s(&k, "\n");
  kl_emit(&k);
}

/* Kernel preemption reference count, per CPU (see lock.h).  Disabling
 * preemption does NOT disable interrupts: the tick still runs and device
 * interrupts still enter the kernel; it only defers the context switch. */
/* (ls_pc[c].preempt) */


static inline uint32_t ls_cpu(void);

void kernel_preempt_disable(void) {
  uint32_t c = ls_cpu();
  if (ls_pc[c].preempt++ == 0)
    ls_pc[c].preempt_site = (uint64_t)(uintptr_t)__builtin_return_address(0);
}

void kernel_preempt_enable(void) {
  uint32_t c = ls_cpu();
  if (ls_pc[c].preempt > 0) {
    if (--ls_pc[c].preempt == 0)
      ls_pc[c].preempt_site = 0;
  } else {
    ls_pc[c].preempt = 0; /* unbalanced enable: clamp rather than go negative */
    ls_pc[c].preempt_site = 0;
  }
}

/* GB-308: name the ACQUIRING function, not the lock primitive.
 *
 * Every site this file records was taken with __builtin_return_address(0)
 * inside spin_acquire_raw(), i.e. it always pointed at an instruction in
 * spinlock_acquire() itself -- a [BLOCKHOLD] line that says "a spinlock" and
 * never which lock or which caller.  The primitive knows its own caller, so it
 * calls this once the acquire has succeeded and both the held row and the
 * preempt site name the line that took the lock.
 */
void lock_audit_site_override(uint64_t pc) {
  uint32_t c = ls_cpu();
  if (c >= MAX_CPUS)
    return;
  uint8_t n = ls_pc[c].held_n;
  if (n > 0 && n <= LS_HELD_SLOTS)
    ls_pc[c].held_pc[n - 1] = pc;
  if (ls_pc[c].preempt > 0)
    ls_pc[c].preempt_site = pc;
}

int kernel_preempt_count(void) { return ls_pc[ls_cpu()].preempt; }

void kernel_preempt_reset(void) { ls_pc[ls_cpu()].preempt = 0; }

static inline uint32_t ls_cpu(void) {
  uint32_t c = get_cpuid();
  return c < MAX_CPUS ? c : (MAX_CPUS - 1);
}

void lock_audit_irq_enter(void) { ls_pc[ls_cpu()].in_irq = 1; }
void lock_audit_irq_exit(void) { ls_pc[ls_cpu()].in_irq = 0; }
int lock_audit_in_irq(void) { return ls_pc[ls_cpu()].in_irq != 0; }

/* The IRQ-off call site, one level up from the audit call: the audit is
 * called from spinlock_acquire_irqsave/release_irqrestore in the arch locks.c
 * (a separate translation unit, so no inlining), and level 1 is the code that
 * decided to mask.  Host builds have no frames to walk. */
#ifdef HOST_TEST
#define LS_SITE_PC() 0ULL
#else
#define LS_SITE_PC() ((uint64_t)(uintptr_t)__builtin_return_address(1))
#endif

void lock_audit_irqoff_begin(int we_masked) {
  uint32_t c = ls_cpu();
  uint8_t n = ls_pc[c].irqoff_nest;
  ls_pc[c].irqoff_nest = (uint8_t)(n + 1);
  if (n == 0 && we_masked) {
    ls_pc[c].irqoff_start = timer_get_us();
    /* Snapshot the steal clock in the same breath (see the window end). */
    ls_pc[c].irqoff_start_steal = timer_steal_us();
    /* ... and the console byte count: port exits are not guest compute. */
    ls_pc[c].irqoff_start_bytes = cons_hw_bytes(c);
    ls_pc[c].irqoff_start_pc = LS_SITE_PC();
    ls_pc[c].irqoff_active = 1;
  }
}

void lock_audit_irqoff_end(int we_unmask) {
  uint32_t c = ls_cpu();
  uint8_t n = ls_pc[c].irqoff_nest;
  if (n == 0) { /* unmatched restore: ignore, never underflow */
    ls_pc[c].irqoff_active = 0;
    return;
  }
  ls_pc[c].irqoff_nest = (uint8_t)(n - 1);
  if (n == 1 && ls_pc[c].irqoff_active && we_unmask) {
    uint64_t wall = timer_get_us() - ls_pc[c].irqoff_start;
    /* Time the host had this vCPU runnable-but-descheduled is not time the
     * guest spent with interrupts masked, and it is precisely what a TSC
     * wall clock cannot tell apart from guest work.  On the nested-KVM CI
     * runner it was the whole finding: 117 ms "IRQ-off" windows that measure
     * 3.4-5.5 ms under TCG, with no lock attributed (lockscale.c header).
     * Subtract it, and report it separately -- the runner's oversubscription
     * stays measurable, it just stops being charged to the lock scope. */
    uint64_t steal = timer_steal_us() - ls_pc[c].irqoff_start_steal;
    if (steal > wall) /* coarse record or a clock that went backwards */
      steal = wall;
    uint64_t d = wall - steal;
    /* Console bytes this window pushed to the wire (wrap-safe: 32-bit
     * counter, difference taken in 32 bits). */
    uint32_t bytes = (uint32_t)((uint32_t)cons_hw_bytes(c) -
                                (uint32_t)ls_pc[c].irqoff_start_bytes);
    ls_pc[c].irqoff_cons_total += bytes;
    ls_pc[c].irqoff_steal_total += steal;
    if (wall > ls_pc[c].irqoff_wall_max)
      ls_pc[c].irqoff_wall_max = wall;
    ls_pc[c].irqoff_total += d;
    if (d > ls_pc[c].irqoff_max) {
      ls_pc[c].irqoff_max = d;
      ls_pc[c].irqoff_max_bytes = bytes;
      ls_pc[c].irqoff_max_begin_pc = ls_pc[c].irqoff_start_pc;
      ls_pc[c].irqoff_max_end_pc = LS_SITE_PC();
      /* Blame the outermost lock still held when the window closes: it is the
       * one that decided to mask.  Read the stack before it is popped. */
      uint8_t hn = ls_pc[c].held_n;
      ls_pc[c].irqoff_max_lock = hn ? ls_pc[c].held[0] : 0;
      ls_pc[c].irqoff_max_pc = hn ? ls_pc[c].held_pc[0] : 0;
    }
    ls_pc[c].irqoff_active = 0;
  }
}

void lock_audit_held_push(const void *lock, uint64_t pc) {
  uint32_t c = ls_cpu();
  /* Unregistered locks are leaves by convention; tracking them would fill the
   * stack with "?" entries and make a later report name nothing useful. */
  if (lock_class(lock) < 0)
    return;
  uint8_t n = ls_pc[c].held_n;
  if (n >= LS_HELD_SLOTS)
    return; /* saturate: diagnostics only, never blocks the kernel */
  ls_pc[c].held[n] = (uint64_t)(uintptr_t)lock;
  ls_pc[c].held_pc[n] = pc;
  ls_pc[c].held_n = (uint8_t)(n + 1);
}

void lock_audit_held_pop(const void *lock) {
  uint32_t c = ls_cpu();
  uint8_t n = ls_pc[c].held_n;
  if (n == 0)
    return;
  uint64_t a = (uint64_t)(uintptr_t)lock;
  if (ls_pc[c].held[n - 1] == a) {
    ls_pc[c].held_n = (uint8_t)(n - 1);
    return;
  }
  if (lock_class(lock) < 0)
    return;
  /* Not innermost: either a non-LIFO release (the rank tracker owns that
   * verdict) or the holder was migrated -- an interrupt-window I/O wait can
   * unmask interrupts, the tick can schedule the holder onto another CPU, and
   * its entry stays on the old one.  Drop it where it actually is, so a
   * phantom entry cannot make a later [BLOCKHOLD] name the wrong lock. */
  for (int i = (int)n - 2; i >= 0; i--) {
    if (ls_pc[c].held[i] == a) {
      for (int j = i; j < (int)n - 1; j++) {
        ls_pc[c].held[j] = ls_pc[c].held[j + 1];
        ls_pc[c].held_pc[j] = ls_pc[c].held_pc[j + 1];
      }
      ls_pc[c].held_n = (uint8_t)(n - 1);
      return;
    }
  }
  for (uint32_t oc = 0; oc < MAX_CPUS; oc++) {
    if (oc == c)
      continue;
    uint8_t m = ls_pc[oc].held_n;
    for (int i = (int)m - 1; i >= 0; i--) {
      if (ls_pc[oc].held[i] == a) {
        for (int j = i; j < (int)m - 1; j++) {
          ls_pc[oc].held[j] = ls_pc[oc].held[j + 1];
          ls_pc[oc].held_pc[j] = ls_pc[oc].held_pc[j + 1];
        }
        ls_pc[oc].held_n = (uint8_t)(m - 1);
        return;
      }
    }
  }
}

int lock_audit_held_depth(void) { return ls_pc[ls_cpu()].held_n; }

/* cp-fat: the acquire site recorded for `lock` on this CPU's held stack, or 0
 * when this CPU does not hold it (diagnostics: names a leaked hold). */
uint64_t lock_audit_held_site(const void *lock) {
  uint32_t c = ls_cpu();
  uint8_t n = ls_pc[c].held_n;
  for (int i = (int)n - 1; i >= 0; i--)
    if (ls_pc[c].held[i] == (uint64_t)(uintptr_t)lock)
      return ls_pc[c].held_pc[i];
  return 0;
}

const char *lock_audit_held_outermost(void) {
  uint32_t c = ls_cpu();
  if (!ls_pc[c].held_n)
    return "-";
  return lock_name((const void *)(uintptr_t)ls_pc[c].held[0]);
}

/* ---------------------------------------------------------------------------
 * Blocking-point check: the defect behind every "owner asleep in a spinlock".
 *
 * Called just before the kernel stops running this thread.  Holding an
 * IRQ-class spinlock here means the holder may park with interrupts masked and
 * never release -- every other CPU then queues behind it forever.  A ylock_t
 * is not on this stack (it pops before parking), so legal parking never trips
 * this.
 * ------------------------------------------------------------------------- */
void lock_audit_block_point(const char *what) {
  /* A thread that parks while still holding a plain (preempt-only) spinlock
   * pins this CPU's preempt count forever: the tick sees a non-zero count and
   * refuses to switch, so the whole core stops scheduling.  Report it by name
   * and then forget the count -- leaking the lock is already a bug (the
   * holder is parked), but leaking the CPU too turns a deadlock into silence. */
  int pc = kernel_preempt_count();
  if (pc > 0) {
    ls_blockhold++;
    if (ls_memo_new("preempt", (void *)0x9E11)) {
      uint32_t hc = ls_cpu();
      uint8_t hn = ls_pc[hc].held_n;
      /* hn == 0 is the interesting case: the held stack is empty, so the
         reference belongs to an acquisition that has already popped (or
         never pushed) -- report the recorded 0->1 site, which is the only
         thing that names the leak. */
      ls_report("[BLOCKHOLD]", what,
                hn ? (const void *)(uintptr_t)ls_pc[hc].held[hn - 1] : (const void *)0,
                hn ? ls_pc[hc].held_pc[hn - 1] : ls_pc[hc].preempt_site,
                (uint64_t)pc);
    }
    kernel_preempt_reset();
  }
  uint32_t c = ls_cpu();
  uint8_t n = ls_pc[c].held_n;
  for (uint8_t i = 0; i < n && i < LS_HELD_SLOTS; i++) {
    const void *lk = (const void *)(uintptr_t)ls_pc[c].held[i];
    if (lock_class(lk) != LOCK_CLASS_IRQ)
      continue; /* unregistered / process-class: not this rule's business */
    ls_blockhold++;
    if (ls_memo_new(what, lk))
      ls_report("[BLOCKHOLD]", what, lk, ls_pc[c].held_pc[i], 0);
    return; /* one report per blocking point is enough */
  }
}

uint32_t lock_audit_blockholds(void) { return ls_blockhold; }
uint32_t lock_audit_selflocks(void) { return ls_selflock; }
uint32_t lock_audit_classerrs(void) { return ls_classerr; }
uint32_t lock_audit_irqmask_calls(void) { return ls_irqmask_calls; }

/* Used by the unit tier's own regression test, which performs ONE documented
 * irqsave-on-a-process-lock to prove the detector fires.  Forgiving exactly
 * that one keeps the end-of-suite gate meaningful: it still fails on any
 * acquisition the test did not ask for. */
void lock_audit_forgive_irqmask(uint32_t n) {
  while (n-- && ls_irqmask_calls > 0)
    ls_irqmask_calls--;
}
uint32_t lock_audit_reg_dropped(void) { return ls_reg_dropped; }
uint32_t lock_audit_reg_used(void) { return ls_reg_used; }

void lock_audit_note_irqsave_acquire(const void *lock, uint64_t pc) {
  if (lock_class(lock) != LOCK_CLASS_PROCESS)
    return;
  ls_irqmask_calls++;
  if (ls_memo_new("irqsave", lock))
    ls_report("[LOCKERR]", "IRQSAVE-ON-PROCESS-LOCK", lock, pc, 0);
}

void lock_audit_count_irqsave_on_process(void) { ls_irqmask_calls++; }

uint64_t lock_audit_irqoff_max_us(void) {
  uint64_t m = 0;
  for (uint32_t c = 0; c < MAX_CPUS; c++)
    if (ls_pc[c].irqoff_max > m)
      m = ls_pc[c].irqoff_max;
  return m;
}

uint64_t lock_audit_irqoff_total_us(void) {
  uint64_t t = 0;
  for (uint32_t c = 0; c < MAX_CPUS; c++)
    t += ls_pc[c].irqoff_total;
  return t;
}

/* Host steal removed from the IRQ-off windows (all CPUs).  Reported next to
 * the corrected totals so the correction is auditable: max+total are guest
 * execution time, steal is what the host took, wall_max is the raw TSC
 * window.  A large steal with a small max is an oversubscribed runner; a
 * large max is a code defect and still fails the gate. */
uint64_t lock_audit_irqoff_steal_us(void) {
  uint64_t t = 0;
  for (uint32_t c = 0; c < MAX_CPUS; c++)
    t += ls_pc[c].irqoff_steal_total;
  return t;
}

uint64_t lock_audit_irqoff_wall_max_us(void) {
  uint64_t m = 0;
  for (uint32_t c = 0; c < MAX_CPUS; c++)
    if (ls_pc[c].irqoff_wall_max > m)
      m = ls_pc[c].irqoff_wall_max;
  return m;
}

/* Console bytes pushed inside IRQ-off windows (all CPUs), and the same for the
 * worst window.  Non-zero means the worst window is a console write, not a
 * lock section: each byte is a port exit the host serves (10-50 us on a loaded
 * KVM host), which is why the same window measures 0.7 us/byte under TCG and
 * ~14 us/byte under nested KVM. */
uint64_t lock_audit_irqoff_cons_bytes(void) {
  uint64_t t = 0;
  for (uint32_t c = 0; c < MAX_CPUS; c++)
    t += ls_pc[c].irqoff_cons_total;
  return t;
}

uint64_t lock_audit_irqoff_max_bytes(void) {
  uint64_t m = 0, mx = 0;
  for (uint32_t c = 0; c < MAX_CPUS; c++)
    if (ls_pc[c].irqoff_max > mx) {
      mx = ls_pc[c].irqoff_max;
      m = ls_pc[c].irqoff_max_bytes;
    }
  return m;
}

void lock_audit_reset_counters(void) {
  ls_blockhold = 0;
  ls_selflock = 0;
  ls_classerr = 0;
  ls_irqmask_calls = 0;
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    ls_pc[c].irqoff_total = 0;
    ls_pc[c].irqoff_max = 0;
    ls_pc[c].irqoff_steal_total = 0;
    ls_pc[c].irqoff_wall_max = 0;
    ls_pc[c].irqoff_max_bytes = 0;
    ls_pc[c].irqoff_cons_total = 0;
    ls_pc[c].irqoff_max_begin_pc = 0;
    ls_pc[c].irqoff_max_end_pc = 0;
  }
  for (uint32_t i = 0; i < LS_MEMO; i++) {
    ls_memo[i].what = 0;
    ls_memo[i].lk = 0;
  }
}

/* One machine-readable line.  The unit tier asserts BLOCKHOLD=0 SELF=0
 * CLASSERR=0; the integration tier additionally bounds IRQOFFMAX_US. */
void lock_print_report(void) {
  struct kline k;
  kl_init(&k);
  kl_s(&k, "\n[LOCKHEALTH] blockhold=");
  kl_i(&k, (long)ls_blockhold);
  kl_s(&k, " selflock=");
  kl_i(&k, (long)ls_selflock);
  kl_s(&k, " classerr=");
  kl_i(&k, (long)ls_classerr);
  kl_s(&k, " irqsave_proc=");
  kl_i(&k, (long)ls_irqmask_calls);
  kl_s(&k, " irqoff_max_us=");
  kl_i(&k, (long)lock_audit_irqoff_max_us());
  kl_s(&k, " irqoff_total_us=");
  kl_i(&k, (long)lock_audit_irqoff_total_us());
  kl_s(&k, " irqoff_steal_us=");
  kl_i(&k, (long)lock_audit_irqoff_steal_us());
  kl_s(&k, " irqoff_wall_max_us=");
  kl_i(&k, (long)lock_audit_irqoff_wall_max_us());
  kl_s(&k, " irqoff_max_bytes=");
  kl_i(&k, (long)lock_audit_irqoff_max_bytes());
  kl_s(&k, " irqoff_cons_bytes=");
  kl_i(&k, (long)lock_audit_irqoff_cons_bytes());
  kl_s(&k, " reg_used=");
  kl_i(&k, (long)ls_reg_used);
  kl_s(&k, " reg_dropped=");
  kl_i(&k, (long)ls_reg_dropped);
  kl_s(&k, "\n");
  kl_emit(&k);

  /* Worst window per CPU, with the lock that owned it: the actionable half. */
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    if (!ls_pc[c].irqoff_max)
      continue;
    struct kline r;
    kl_init(&r);
    kl_s(&r, "[LOCKHEALTH-IRQOFF] cpu=");
    kl_i(&r, (long)c);
    kl_s(&r, " max_us=");
    kl_i(&r, (long)ls_pc[c].irqoff_max);
    kl_s(&r, " total_us=");
    kl_i(&r, (long)ls_pc[c].irqoff_total);
    kl_s(&r, " steal_us=");
    kl_i(&r, (long)ls_pc[c].irqoff_steal_total);
    kl_s(&r, " wall_max_us=");
    kl_i(&r, (long)ls_pc[c].irqoff_wall_max);
    kl_s(&r, " bytes=");
    kl_i(&r, (long)ls_pc[c].irqoff_max_bytes);
    kl_s(&r, " begin_pc=");
    kl_hex(&r, ls_pc[c].irqoff_max_begin_pc);
    kl_s(&r, " end_pc=");
    kl_hex(&r, ls_pc[c].irqoff_max_end_pc);
    kl_s(&r, " worst_lock=");
    const void *lw = (const void *)(uintptr_t)ls_pc[c].irqoff_max_lock;
    kl_s(&r, lw ? lock_name(lw) : "-");
    kl_s(&r, " pc=");
    kl_hex(&r, ls_pc[c].irqoff_max_pc);
    kl_s(&r, "\n");
    kl_emit(&r);
  }
}

/* ---------------------------------------------------------------------------
 * ylock_t: the blocking lock.
 * ------------------------------------------------------------------------- */
#define YL_WAIT_SLOTS 12
#define YLOCK_HELD_BIT    0x80000000ULL
#define YLOCK_RECLAIM_TOK YLOCK_HELD_BIT /* gen=0, seq=0, pid=0: reclaim in progress */
#define YLOCK_PID_MASK    0xFFFFULL
#define YLOCK_SEQ_SHIFT   16
#define YLOCK_SEQ_MASK    0x7FFFU

_Static_assert(MAX_PROCESSES <= 65535, "ylock_t state packs pid in 16 bits");

static volatile uint32_t ls_ylock_gen;

static inline uint64_t ylock_make_token(int32_t pid) {
  uint32_t g = __atomic_add_fetch(&ls_ylock_gen, 1, __ATOMIC_RELAXED);
  if (g == 0)
    g = __atomic_add_fetch(&ls_ylock_gen, 1, __ATOMIC_RELAXED);
  uint32_t p = (pid > 0 && pid < MAX_PROCESSES) ? (uint32_t)pid : 0u;
  uint32_t seq = p ? (process_slot_seq((int)p) & YLOCK_SEQ_MASK) : 0u;
  return ((uint64_t)g << 32) | YLOCK_HELD_BIT |
         ((uint64_t)seq << YLOCK_SEQ_SHIFT) | (uint64_t)p;
}

/* Every initialised ylock, so a wedge can name the lock that is stuck and who
 * is queued on it.  A deadlock report without the waiters is a report that
 * cannot be acted on -- this table is why the next one can be. */
#define LS_YLOCK_MAX 320
static ylock_t *ls_ylocks[LS_YLOCK_MAX];
static volatile int ls_ylock_n;

void ylock_init(ylock_t *lock) {
  lock->state = 0;
  lock->locked = 0;
  lock->owner = 0;
  lock->owner_pid = 0;
  lock->nwait = 0;
  lock->whead = 0;
  lock->wtail = 0;
  lock->wlost = 0;
  for (int i = 0; i < YL_WAIT_SLOTS; i++)
    lock->wait_pid[i] = -1;
  int n = ls_ylock_n;
  if (n < LS_YLOCK_MAX) {
    ls_ylocks[n] = lock;
    ls_ylock_n = n + 1;
  }
}

/* Report every ylock that is HELD or has waiters.  Called from the wedge
 * report, so it must not take any lock: it reads the fields directly and
 * tolerates the trash a racing release leaves behind. */
/* Report every registered SPINLOCK that is held.  A spinlock whose owner is a
 * parked thread is a deadlock with no other explanation, and this is the only
 * place that can say so: the ylock dump above covers blocking locks, this
 * covers the rest. */
void lock_audit_dump_locks(void) {
  for (uint32_t i = 0; i < LS_REG_SLOTS; i++) {
    const struct ls_reg *e = &ls_reg[i];
    if (!e->lk || e->cls != LOCK_CLASS_PROCESS)
      continue; /* IRQ-class ones are expected to be held briefly */
    const spinlock_t *l = (const spinlock_t *)e->lk;
    if (!l->locked)
      continue;
    uart_puts("  [SPINHELD] ");
    uart_puts(e->name);
    uart_puts(" owner_cpu=");
    print_int((int)l->owner - 1);
    uart_puts("\n");
  }
}

void lock_audit_dump_ylocks(void) {
  int n = ls_ylock_n;
  for (int i = 0; i < n; i++) {
    ylock_t *l = ls_ylocks[i];
    if (!l)
      continue;
    int held = (__atomic_load_n(&l->state, __ATOMIC_RELAXED) != 0);
    int nw = __atomic_load_n(&l->nwait, __ATOMIC_RELAXED);
    if (!held && nw <= 0)
      continue;
    uart_puts("  [YLOCK] ");
    uart_puts(lock_name(l));
    uart_puts(" held=");
    print_int(held);
    uart_puts(" owner_cpu=");
    print_int((int)l->owner - 1);
    uart_puts(" nwait=");
    print_int(nw);
    uart_puts(" waiters=");
    if (nw > 0) {
      uint8_t w = l->wtail;
      for (int k = 0; k < YL_WAIT_SLOTS && w != l->whead; k++) {
        print_int(l->wait_pid[w]);
        uart_puts(",");
        w = (uint8_t)((w + 1) % YL_WAIT_SLOTS);
      }
    } else {
      uart_puts("-");
    }
    uart_puts("\n");
  }
}

int ylock_tryacquire(ylock_t *lock) {
  uint32_t c = get_cpuid();
  int32_t pid = (c < MAX_CPUS) ? __atomic_load_n(&cpu_current_pids[c], __ATOMIC_RELAXED) : 0;
  if (pid < 0 || pid >= MAX_PROCESSES)
    pid = 0;
  uint64_t tok = ylock_make_token(pid);
  uint64_t expect = 0;
  if (!__atomic_compare_exchange_n(&lock->state, &expect, tok, 0,
                                   __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return 0;
  /* Diagnostic mirrors (non-authoritative; state is the sole lock word). */
  __atomic_store_n(&lock->owner, c + 1, __ATOMIC_RELAXED);
  __atomic_store_n(&lock->owner_pid, pid, __ATOMIC_RELAXED);
  __atomic_store_n(&lock->locked, 1, __ATOMIC_RELEASE);
  return 1;
}

#if defined(KERNEL_MODE_UNIT_TEST) || defined(HOST_TEST)
uint64_t ylock_seed_owner_for_test(ylock_t *lock, uint32_t owner_cpu,
                                   int32_t pid) {
  uint64_t tok = ylock_make_token(pid);
  __atomic_store_n(&lock->owner, owner_cpu, __ATOMIC_RELAXED);
  __atomic_store_n(&lock->owner_pid, pid, __ATOMIC_RELAXED);
  __atomic_store_n(&lock->locked, 1, __ATOMIC_RELAXED);
  __atomic_store_n(&lock->state, tok, __ATOMIC_RELEASE);
  return tok;
}
#endif

/* Relax between acquire attempts.  `yield` on aarch64 is a hint, not a
 * context switch: the spinner keeps its CPU, which is the contract. */
static inline void spin_pause(void) {
#if defined(__aarch64__)
  __asm__ volatile("yield" ::: "memory");
#else
  __builtin_ia32_pause();
#endif
}

/* Is the thread identified by `tok` genuinely dead and off every CPU?
 *
 * Conservative by construction:
 *  - unlocked (0) or reclaim-in-progress (YLOCK_RECLAIM_TOK) -> never dead;
 *  - unrecorded owner (pid <= 0) -> NEVER guessed dead;
 *  - slot recycled (process_slot_seq(pid) != tok_seq) -> original owning
 *    instance is gone even if a brand-new live process now holds the pid;
 *  - otherwise the PCB must be FREE/EXITED/THREAD_DONE AND no CPU may still
 *    be actively executing `pid` (a killed thread finishing ext2_write() in
 *    kernel still owns the lock until it calls ylock_release()). */
static int ylock_token_owner_dead(uint64_t tok) {
  if (tok == 0 || tok == YLOCK_RECLAIM_TOK)
    return 0;
  int32_t pid = (int32_t)(tok & YLOCK_PID_MASK);
  if (pid <= 0 || pid >= MAX_PROCESSES)
    return 0;
  uint32_t tok_seq = (uint32_t)((tok >> YLOCK_SEQ_SHIFT) & YLOCK_SEQ_MASK);
  uint32_t cur_seq = process_slot_seq((int)pid) & YLOCK_SEQ_MASK;
  if (cur_seq != tok_seq)
    return 1;
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    if (__atomic_load_n(&cpu_current_pids[c], __ATOMIC_ACQUIRE) == (int)pid)
      return 0;
  }
  struct process *p = process_get_pcb((int)pid);
  if (!p)
    return 1;
  int st = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
  if (st != PROC_STATE_FREE && st != PROC_STATE_EXITED &&
      st != PROC_STATE_THREAD_DONE)
    return 0;
  /* Re-check cpu_current_pids AFTER seeing dead state so a thread marked
     EXITED/THREAD_DONE by process_kill_group_sig while still executing on a
     CPU inside the critical section is never stolen mid-flight. */
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    if (__atomic_load_n(&cpu_current_pids[c], __ATOMIC_ACQUIRE) == (int)pid)
      return 0;
  }
  return 1;
}

int ylock_owner_dead(ylock_t *lock) {
  if (!lock)
    return 0;
  uint64_t tok = __atomic_load_n(&lock->state, __ATOMIC_ACQUIRE);
  return ylock_token_owner_dead(tok);
}

/* Reclaim a lock ONLY if `lock->state` still holds `expected_tok` (exact
 * (gen, seq, pid) identity) and that owner is dead and off every CPU.
 * Transitions `expected_tok -> YLOCK_RECLAIM_TOK` atomically so diagnostic
 * mirrors are cleared under exclusive ownership before releasing to 0,
 * making it mathematically impossible to steal a live lock or clobber a
 * subsequent acquirer's owner fields. */
int ylock_reclaim_token(ylock_t *lock, uint64_t expected_tok) {
  if (!lock || !ylock_token_owner_dead(expected_tok))
    return 0;
  uint64_t expect = expected_tok;
  if (!__atomic_compare_exchange_n(&lock->state, &expect, YLOCK_RECLAIM_TOK,
                                   0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    return 0; /* released, transferred to a live owner, or reclaimed first */
  int32_t dead = (int32_t)(expected_tok & YLOCK_PID_MASK);
  __atomic_store_n(&lock->owner, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&lock->owner_pid, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&lock->locked, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&lock->state, 0ULL, __ATOMIC_RELEASE);
  __atomic_add_fetch(&ls_ylock_steals, 1, __ATOMIC_SEQ_CST);
  if (ls_memo_new("steal", lock))
    ls_report("[YLOCK-STEAL]", lock_name(lock), lock,
              (uint64_t)(uint32_t)dead, 0);
  return 1;
}

int ylock_reclaim_if_owner_dead(ylock_t *lock) {
  if (!lock)
    return 0;
  uint64_t tok = __atomic_load_n(&lock->state, __ATOMIC_ACQUIRE);
  return ylock_reclaim_token(lock, tok);
}

void ylock_acquire(ylock_t *lock) {
  uint32_t c = get_cpuid();
  uint32_t me = c + 1;
  uint64_t site = (uint64_t)(uintptr_t)__builtin_return_address(0);

  if (ylock_tryacquire(lock)) {
    lock_audit_held_push(lock, site);
    return;
  }

  /* Self-deadlock: match by thread pid when available (another thread on the
     same CPU after preemption is NOT a self-deadlock), falling back to CPU id
     during early boot when pid <= 0. */
  {
    uint64_t cur_tok = __atomic_load_n(&lock->state, __ATOMIC_ACQUIRE);
    int32_t cur_pid = (cur_tok && cur_tok != YLOCK_RECLAIM_TOK)
                          ? (int32_t)(cur_tok & YLOCK_PID_MASK) : 0;
    int32_t my_pid = (c < MAX_CPUS)
                         ? __atomic_load_n(&cpu_current_pids[c], __ATOMIC_RELAXED) : 0;
    if ((my_pid > 0 && cur_pid == my_pid) ||
        (my_pid <= 0 && cur_tok != 0 && cur_tok != YLOCK_RECLAIM_TOK &&
         __atomic_load_n(&lock->owner, __ATOMIC_RELAXED) == me)) {
      ls_selflock++;
      if (ls_memo_new("self", lock))
        ls_report("[MUTEX-SELF]", lock_name(lock), lock, site, 0);
    }
  }

  /* Why this SPINS instead of parking.
   *
   * The earlier version parked the thread and had the releaser wake it.  That
   * is the right design for a kernel that can block anywhere, and this one
   * cannot: a process blocks by returning to its syscall boundary, so an
   * arch_yield() taken here -- deep inside fat16 -> fs -> syscall -- resumes
   * with the kernel return address in the frame the scheduler later iretq'd as
   * USER code.  Measured: "BADELR frame.elr=0x43A52BC74" for every process
   * that waited on a file, followed by an instruction abort at 0.
   *
   * So the wait is a spin, and the whole point of the lock survives: it does
   * NOT mask interrupts.  Device interrupts enter this CPU while a thread is
   * inside the filesystem, the tick can preempt the spinner, and no interrupt
   * latency is paid for a lock no handler takes.  The holder always makes
   * progress because the device waits in this kernel are bounded safe_wfi()
   * polls, never another park.
   *
   * Parking here becomes possible the day a lock can be dropped and the
   * syscall restarted; until then a spin that reports a stall is honest and a
   * park that corrupts a frame is not. */
  __atomic_add_fetch(&lock->nwait, 1, __ATOMIC_RELAXED);
  uint64_t spins = 0;
  for (;;) {
    if (ylock_tryacquire(lock))
      break;
    spin_pause();
#if defined(__x86_64__) && !defined(HOST_TEST)
    /* Syscall paths run with IF=0; service TLB shootdowns while waiting. */
    if ((spins & 63u) == 63u) {
      extern void vm_arch_tlb_poll(void);
      vm_arch_tlb_poll();
    }
#endif
    /* A dead owner is the wedge this lock cannot survive: nothing will ever
     * release it.  Checked after real spinning (spins > 0) so an uncontended
     * handover never enters the reclaim path unnecessarily, and reclaimed
     * strictly via 64-bit CAS on the exact observed (gen, seq, pid) token. */
    if (spins > 0 && (spins & 0x3FF) == 0 && ylock_reclaim_if_owner_dead(lock))
      continue;
    /* Publish liveness while spinning.  A syscall runs with interrupts masked
     * (SFMASK), so this wait is an IRQ-off poll exactly like nvme_wait_cid:
     * without a heartbeat refresh, a legitimate long wait on a slow ylock
     * holder (ext2_lock across an NVMe read) ages this CPU's heartbeat past
     * LOSTWAKE_DEAD_OWNER_MS, and a peer's lock breaker then treats this live
     * waiter as wedged and [STALLBREAK]-frees whatever spinlock it holds. */
    if ((spins & 0x3FFu) == 0) {
      extern volatile uint64_t cpu_heartbeat_ms[];
      uint32_t hc = get_cpuid();
      if (hc < MAX_CPUS)
        cpu_heartbeat_ms[hc] = timer_get_ms();
    }
    if ((++spins & 0xFFFFF) == 0) {
      /* ~1M iterations: report, but keep waiting -- the holder may be polling
       * a slow device.  Named, so a real wedge is actionable. */
      ls_ylock_spins++;
      if (ls_memo_new("stall", lock))
        ls_report("[YLOCK-STALL]", lock_name(lock), lock,
                  (uint64_t)lock->owner - 1, spins);
    }
    /* A wedge here is invisible to the idle-stuck dump: every CPU is SPINNING
     * on this lock rather than going idle, so the watchdog never fires and one
     * stall line is all the machine ever says.  Measured: RimWorld wedges with
     * exactly one [YLOCK-STALL] and no dump at all.  Past a threshold that no
     * honest device wait reaches, print the contention from the waiter. */
    if (spins >= (64ull << 20) && ls_memo_new("wedge", lock)) {
      ls_report("[YLOCK-WEDGE]", lock_name(lock), lock,
                (uint64_t)lock->owner - 1, (uint64_t)lock->nwait);
      {
        uint64_t wtok = __atomic_load_n(&lock->state, __ATOMIC_RELAXED);
        int32_t wpid = (wtok && wtok != YLOCK_RECLAIM_TOK)
                           ? (int32_t)(wtok & YLOCK_PID_MASK) : lock->owner_pid;
        struct kline ko;
        kl_init(&ko);
        kl_s(&ko, "[YLOCK-OWNER] ");
        kl_s(&ko, lock_name(lock));
        kl_s(&ko, " pid=");
        kl_i(&ko, (long)wpid);
        kl_s(&ko, " cpu=");
        kl_i(&ko, (long)lock->owner - 1);
        kl_s(&ko, " pcb_live=");
        kl_i(&ko, (wpid > 0 && process_get_pcb((int)wpid) != 0) ? 1 : 0);
        /* WHERE the holder is: an alive owner that never releases is either
         * inside a syscall (last_syscall names it) or not scheduled at all. */
        struct process *op = wpid > 0 ? process_get_pcb((int)wpid) : 0;
        if (op) {
          kl_s(&ko, " ost=");
          kl_i(&ko, (long)op->state);
          kl_s(&ko, " osys=");
          kl_i(&ko, (long)op->last_syscall);
        }
        kl_c(&ko, '\n');
        kl_emit(&ko);
      }
      /* cp-fat (P9-8): a filesystem-lock holder that is "RUNNING" on a halted
         CPU is waiting for the device token; name the token's holder. */
      {
        extern void blk_token_diag_row(const char *why);
        blk_token_diag_row("at-ylock-wedge");
      }
      lock_audit_dump_ylocks();
    }
  }
  __atomic_sub_fetch(&lock->nwait, 1, __ATOMIC_RELAXED);
  lock_audit_held_push(lock, site);
}

void ylock_release(ylock_t *lock) {
  /* Drop the diagnostic entry FIRST: the lock is no longer ours. */
  lock_audit_held_pop(lock);
#ifdef KERNEL_MODE_UNIT_TEST
  lockdbg_note_releasing((const spinlock_t *)lock);
#endif
  /* Clear diagnostic mirrors BEFORE releasing the authoritative `state` word
     so no subsequent acquirer can race against our zero stores. */
  __atomic_store_n(&lock->owner, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&lock->owner_pid, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&lock->locked, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&lock->state, 0ULL, __ATOMIC_RELEASE);
}

