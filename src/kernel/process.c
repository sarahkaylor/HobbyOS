#include "process.h"
#include "sig_trace.h"
#include "vdisplay.h"
#include "kline.h"
#include "futex_trace.h"
#include "frame.h"
#include "vm.h"
#include "fs.h"
#include "lock.h"
#include "mmu.h"
#include "setjmp.h"
#include "arch/cpu.h"
#include "timer.h"
#include "errno.h"
#include "syscall.h"
#include "virtio_blk.h"
#include "blk_cache.h"
#include "page_cache.h"
#include "kmem.h"
#include <stdint.h>

extern void shm_reap_dead(void) __attribute__((weak));

/* --- debugcon (0xE9) parking diagnostic: opt-in only (unconditional 0xE9
   writes caused ~6,000 QEMU BQL io_exits/s on kernel-thread resumes). --- */
#if defined(__x86_64__) && defined(DEBUGCON_PARK)
static void poke8(uint16_t port, uint8_t val) {
  __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port) : "memory");
}
static void dbgxc(char c) { poke8(0xe9, (uint8_t)c); }
static void dbgxh(uint64_t v, int nibs) {
  for (int i = nibs - 1; i >= 0; i--) {
    int d = (int)((v >> (4 * i)) & 0xf);
    dbgxc(d < 10 ? (char)('0' + d) : (char)('a' + d - 10));
  }
}
static void dbgpark(uint64_t sp) {
  dbgxc('P'); dbgxc('0'); dbgxc('x'); dbgxh(sp, 16); dbgxc('\n');
}
#elif defined(__x86_64__)
static inline void dbgpark(uint64_t sp) { (void)sp; }
#endif

extern void uart_puts(const char *s);
extern void uart_print_hex(uint64_t val);
extern void print_int(int val);

/* GB-060 (cheap half): a resume call that returns is a defect.

   `enter_user_space` iretqs into the target and must never come back.  Both
   resume boundaries used to answer a return with a bare `while (1);` /
   `while (1) {}` -- a CPU silently lost from the system, indistinguishable in
   a log from a CPU that faulted and halted.  On GB-057 that silence turned five
   probe runs into five different-looking freezes.  Report first through the
   COM1 raw sink: it takes no lock, so it cannot deadlock the console it is
   reporting on, and it lands in the gate log.

   Note this is deliberately NOT a lock release: if the resume returned, the
   process state is already suspect, and the honest move is to name the CPU and
   stop it rather than to hand a possibly-torn state to another core. */
/* GB-060: CPUs that have taken a fatal fault and stopped for good.

   Why this exists at all: every GB-057 freeze had the same shape -- one CPU
   stopped inside an IRQs-off critical section and the rest spinning behind it
   with interrupts off, so no timer fired anywhere and the machine could neither
   recover nor report.  Guards at individual triggers changed which lock was
   stranded (proc_lock, then a blk_cache bucket) but not that one was.  This
   database is what lets a *waiter* decide the holder is gone: a CPU recorded
   here never touches a lock again, so a lock it holds can be taken over safely.
   Set only by the fatal halt paths, never cleared -- a halted CPU stays halted
   until reboot, and clearing it would turn the steal into a race. */
volatile uint8_t cpu_halted[MAX_CPUS];

void cpu_halt_record(uint32_t cpu) {
  /* C0-console: a halting CPU's partial console line would otherwise stay in
     its line slot for ever (src/kernel/kconsole.c). */
  extern void cons_flush_local(void);
  cons_flush_local();
  if (cpu < MAX_CPUS)
    cpu_halted[cpu] = 1;
}

int cpu_is_halted(uint32_t cpu) { return cpu < MAX_CPUS ? cpu_halted[cpu] : 0; }

/* GB-068 (2026-10-19): a diagnostic record must be ONE write.  `uart_puts`
   takes uart_lock across the whole string, but these records used to be ten or
   more separate puts/print_int calls, each releasing the lock -- so another CPU
   interleaved at every boundary and the records shredded each other.  Measured
   on origin/main: 0 of 52 fault records parsed, with an `[ALIVE-SET]` line cut
   in half *inside* a fault record.  The fault path was already fixed this way;
   these two were the remaining shredders, and they were shredding the very
   evidence GB-068 needs. */
struct db_buf { char b[288]; int n; };
static void db_s(struct db_buf *f, const char *s2) {
  while (*s2 && f->n < (int)sizeof f->b - 1) f->b[f->n++] = *s2++;
}
static void db_i(struct db_buf *f, long v) {
  char t[24]; int k = 0; int neg = 0;
  if (v < 0) { neg = 1; v = -v; }
  if (v == 0) t[k++] = '0';
  while (v > 0 && k < 23) { t[k++] = (char)('0' + (v % 10)); v /= 10; }
  if (neg) db_s(f, "-");
  while (k > 0) { char c2 = t[--k]; int n2 = f->n; if (n2 < (int)sizeof f->b - 1) f->b[n2] = c2; f->n = n2 + 1; }
}
static void db_x(struct db_buf *f, unsigned long v) {
  char t[20]; int k = 0, i = 0;
  char o[20];
  o[i++] = '0'; o[i++] = 'x';
  if (!v) t[k++] = '0';
  while (v) { int d = (int)(v & 15); t[k++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v >>= 4; }
  while (k) o[i++] = t[--k];
  o[i] = 0;
  db_s(f, o);
}
static void db_emit(struct db_buf *f) {
  if (f->n < (int)sizeof f->b) f->b[f->n] = 0; else f->b[sizeof f->b - 1] = 0;
  uart_puts(f->b);
  f->n = 0;
}

/* GB-063: latch for the [ALIVE-SET] report (which live slots stop the wave from
   halting), one per idle stretch and cleared when work is found.  Declared up
   here because the end-of-wave branch that prints it lives near the top of
   schedule(): declaring it beside the other idle-path latches (as I first did)
   put the definition 1,200 lines below its first use, and the gate refused both
   arches for it. */
static int alive_reported;
/* GB-057: the latch alone does not bound this report.  Measured: 398 full
   [ALIVE-SET] dumps (6,246 slot lines, a fifth of a 31k-line serial) in one run,
   because the latch is cleared whenever the scheduler finds any work -- and in
   the end-of-wave thrash it finds work, runs nothing, and comes straight back.
   Each dump takes the console lock and pushes ~16 lines down a slow UART, which
   is exactly the kind of load that turns an idle loop into a stalled one.  A
   time floor bounds it whatever the scheduler does. */
static uint64_t alive_last_ms;
static uint64_t sched_last_pick_ms; /* C1-k6: the last successful pick, any CPU */
/* GB-057-a: the wave-end predicate is a NEGATIVE test -- anything not
   FREE/EXITED/ALLOCATED/THREAD_DONE counts as live work -- so PROC_STATE_BLOCKED
   (5) is counted, and a process blocked with no possible waker keeps `any_alive`
   true forever: `!any_alive` never fires, scheduler_finished() is never called,
   and the wave never halts.  That is the 7-of-8 shape of this ticket (probe42:
   `slot=12 pid=12 st=5 parent=-1 SPAWN.BIN`).  Rather than add BLOCKED to the
   exclusion list -- which would truncate waves whose children wait legitimately
   on a pipe -- stamp when the scheduler first observes the slot BLOCKED and
   exclude it only after WAVE_BLOCK_BUDGET_MS, loudly, naming the slot.  The stamp
   is lazy (one place, no park-site changes) and cleared the moment the state
   leaves BLOCKED, so a reused slot never inherits an old wait. */
#define WAVE_BLOCK_BUDGET_MS 60000ULL
static uint64_t wait_since_ms[MAX_PROCESSES];
static int orphan_reported[MAX_PROCESSES];

static inline void proc_clear_wait_stamp(int pid) {
  if (pid >= 0 && pid < MAX_PROCESSES) {
    wait_since_ms[pid] = 0;
    orphan_reported[pid] = 0;
  }
}

static inline void proc_epoll_forget(int pid) {
  extern void lt_epoll_forget(int pid) __attribute__((weak));
  if (lt_epoll_forget)
    lt_epoll_forget(pid);
  extern void linux_fifo_forget(int pid) __attribute__((weak));
  if (linux_fifo_forget)
    linux_fifo_forget(pid);
}

#ifdef KERNEL_MODE_UNIT_TEST
int process_test_orphan_wait_enabled(void) {
#ifdef KERNEL_MODE_TEST
  return 1;
#else
  return 0;
#endif
}
uint64_t process_test_wait_stamp(int pid) {
  return (pid >= 0 && pid < MAX_PROCESSES) ? wait_since_ms[pid] : 0;
}
void process_test_set_wait_stamp(int pid, uint64_t ms) {
  if (pid >= 0 && pid < MAX_PROCESSES) {
    wait_since_ms[pid] = ms;
    orphan_reported[pid] = (ms != 0);
  }
}
#endif
/* GB-057: latch for the [NOAS] skip report (a user slot picked with no address
   space -- mid-exec), cleared with the other latches when work is found. */
static int noas_reported;
/* GB-057: count of implausible-frame picks reported (bounded -- this is a
   rare-event report, not a per-pick log). */
volatile uint64_t sched_badelr_seen;


static void resume_returned_halt(int pid, const struct trap_frame *tf) {
  extern void panic_puts(const char *s);
  extern void panic_print_hex(uint64_t v);
  panic_puts("[KERNEL] resume call RETURNED (must never happen): cpu=");
  /* Read the CPU here rather than trusting the caller's argument: in the wild
     (probe v16) both call sites passed a garbage value that printed as
     cpu=0x24848B4800000120 next to a perfectly plausible pid.  A field that
     prints nonsense is worse than an absent one -- it invites a wrong
     conclusion about which CPU was lost. */
  panic_print_hex((uint64_t)get_cpuid());
  panic_puts(" pid=");
  panic_print_hex((uint64_t)(uint32_t)pid);
  /* GB-057: and the FRAME it failed to enter.  Returning from
     enter_user_space means the iretq did not take -- which happens when the
     frame is not a legal return (non-canonical RIP, bad CS/SS, nonsense RFLAGS).
     Without these four fields the line says a CPU was lost but not what it was
     handed, which is the difference between naming a bug and describing a
     symptom (probe22 printed only cpu and pid, and I could not tell which). */
  if (tf) {
    panic_puts(" frame.elr=");
    panic_print_hex(tf->elr);
    panic_puts(" frame.spsr=");
    panic_print_hex(tf->spsr);
#ifdef __x86_64__
    panic_puts(" frame.cs=");
    panic_print_hex(tf->cs);
    panic_puts(" frame.ss=");
    panic_print_hex(tf->ss);
#endif
  }
  /* GB-060: a CPU that has to stop must not take the machine with it.  If this
     CPU is holding proc_lock, hand it back -- but ONLY if the lock records us as
     the owner, because clearing a lock somebody else holds would turn a stall
     into a data race, which is strictly worse.  Measured rationale: every GB-057
     freeze ended this way, a stopped CPU holding proc_lock while seven others
     spun with interrupts off, so no timer fired anywhere and the box could not
     even report.  Releasing here lets the survivors run the lost-owner reaper
     and finish the wave (or reach the halt marker) instead of hanging. */
  {
    extern int spinlock_release_if_held_by_me(spinlock_t *lock);
    extern spinlock_t proc_lock;
    if (spinlock_release_if_held_by_me(&proc_lock)) {
      panic_puts(" -- released proc_lock (GB-060)\n");
    } else {
      panic_puts(" -- proc_lock not ours to release\n");
    }
  }
  panic_puts(" -- halting this CPU\n");
  /* GB-060: record it BEFORE stopping, so any CPU waiting on a lock this one
     holds can tell the holder is gone and take it over instead of spinning
     forever behind a core that will never run again. */
  cpu_halt_record(get_cpuid());
  for (;;) {
  }
}

#ifdef __x86_64__
/* x86_64 FPU/SSE state (src/kernel/arch/x64/fpu.c).  The context switch
   carries the x87+SSE register file through these hooks so state follows
   the process across preemption and cross-CPU migration (F1.5). */
extern void arch_fpu_save(struct process *p);
extern void arch_fpu_restore(struct process *p);
extern void arch_fpu_reset(struct process *p);
#endif

// Process table
/* Gate C2: frame-backed on both x86_64 and ARM64 so 2048 PCB slots (~26 MiB)
 * live in a whole 32 MiB frame-pool block rather than static kernel .bss. */
static struct process *proc_table;
/* GB-217: counted "process_create_v2: no address space" failures. */
static int gb217_noas;

/* GB-057: bounded count for the [IDLECLAIM] report (a leaked per-CPU claim seen
   on idle entry).  Rare-event report, not a per-idle log. */
static int idleclaim_reported;

/* GB-057: a CPU entering any idle/park path must not still claim a process.

   `set_current_process_pid(cpu, -1)` is the documented "no claim" state
   (process.c:261, "which slot claims `cpu` (-1 = none)"), and the claim guard in
   schedule() refuses to hand a slot to a CPU that still claims it.  So a leaked
   claim is two bugs at once: a slot nobody runs is counted alive (the wave never
   halts), and that process can never be picked again.

   Measured: probe32 `c4=16`, probe34 `c3=18`, probe35 `c4=17` -- always exactly
   one CPU, always a pid it is not running, while the monitor showed every CPU
   halted in safe_wfi.

   This must be called at EVERY idle/park site, which is what my first attempt got
   wrong: I instrumented only the schedule-idle loop (where the [IDLESTUCK] dump
   lives), and the report never fired because the leaking CPU parks somewhere else
   -- there are three `while(1) { safe_wfi(); }` loops in this file plus a bare
   `safe_wfi()` at 2725, and a CPU that parks in any of them keeps its claim.

   The pid range is the only condition; the slot's state is PRINTED rather than
   used to decide, because the first version's "must not be RUNNING" filter was a
   guess that silenced the report on a run where the leak was on screen two lines
   above. */
static void idle_claim_check(void) {
  extern int current_pid_of_cpu(uint32_t cpu);
  int leaked = current_pid_of_cpu(get_cpuid());
  if (leaked >= 0 && leaked < MAX_PROCESSES && idleclaim_reported < 40) {
    idleclaim_reported++;
    uart_puts("[IDLECLAIM] cpu=");
    print_int((int)get_cpuid());
    uart_puts(" still claims pid=");
    /* CORRECTION (GB-057): same misread as [ALIVE-SET] -- this reads under
       proc_lock, so a plain read is correct; the `<torn:>` detector I added here
       was based on a false premise and is removed. */
    print_int(proc_table[leaked].pid);
    uart_puts(" name=");
    uart_puts(proc_table[leaked].name);
    uart_puts(" state=");
    print_int(proc_table[leaked].state);
    uart_puts(" on idle entry\n");
  }
}

int cpu_current_pids[MAX_CPUS];
/* Per-CPU liveness heartbeat (ms), bumped by watchdog_tick on every timer
   IRQ and by the idle loop.  The lost-owner reaper treats a stale
   heartbeat as a dead owner (triple-fault reset or an IRQ-off frozen
   spin), so its RUNNING process becomes reclaimable instead of wedging
   every CPU in an [IDLESTUCK] storm forever. */
volatile uint64_t cpu_heartbeat_ms[MAX_CPUS];
spinlock_t proc_lock;

/* Per-CPU runqueues (64-byte aligned, LOCK_RANK_RQ = 15, LOCK_CLASS_IRQ). */
struct sched_rq rq[MAX_CPUS];
volatile uint32_t sched_total_ready;
static volatile uint64_t sched_online_mask_val = 1ULL;
static const char *const rq_lock_names[MAX_CPUS] = {
  "rq0", "rq1", "rq2", "rq3", "rq4", "rq5", "rq6", "rq7",
#if MAX_CPUS > 8
  "rq8", "rq9", "rq10", "rq11", "rq12", "rq13", "rq14", "rq15",
#endif
};

// Per-CPU idle time tracking (aggregated in ms)
static uint64_t cpu_idle_time[MAX_CPUS];

// CPUs observed running (idling) at least once, so sysinfo(5)/SysMon can
// report the real core count instead of the static MAX_CPUS ceiling.
// Mutated lock-free: each index is written only by its own CPU and the
// count uses an atomic add, so the idle path never takes a lock.
static uint8_t cpu_seen[MAX_CPUS];
static int cpus_seen_count;

/* ---------------------------------------------------------------------------
 * SMP-safe last-full-1-second window CPU telemetry accounting (SYS_SYSSTAT).
 * Leaf spinlock `acct_lock`: never acquires proc_lock, rq.lock, vm_lock, or
 * frame_lock; safe from IRQ and scheduler switch paths.
 * ------------------------------------------------------------------------- */
#define ACCT_WINDOW_US 1000000ULL

struct sched_acct_cpu {
  int32_t run_pid;
  int32_t run_tgid;
  uint64_t slice_t0;
  uint64_t busy_us;
};

struct sched_acct_proc {
  uint32_t gen;
  uint32_t last_pct_x10;
  uint64_t base_us;
};

static spinlock_t acct_lock;
static struct sched_acct_cpu acct_cpu[MAX_CPUS];
static uint64_t acct_grp_us[MAX_PROCESSES];
static uint32_t acct_slot_gen[MAX_PROCESSES];
static struct sched_acct_proc acct_proc[MAX_PROCESSES];
static volatile uint64_t acct_win_start_us;
static uint64_t acct_win_seq;
static uint64_t acct_cpu_base_us[MAX_CPUS];
static uint32_t acct_cpu_last_pct_x10[MAX_CPUS];
static int g_protected_init_pid;

static ylock_t sysstat_buf_lock;
static struct sys_stat *sysstat_stage;

static uint32_t acct_pct_x10(uint64_t delta_us, uint64_t elapsed_us,
                             uint32_t max_pct_x10) {
  if (elapsed_us == 0 || delta_us == 0)
    return 0;
  while (delta_us > (UINT64_MAX - elapsed_us / 2ULL) / 1000ULL) {
    delta_us >>= 1;
    elapsed_us >>= 1;
    if (elapsed_us == 0)
      return max_pct_x10;
  }
  uint64_t pct = (delta_us * 1000ULL + elapsed_us / 2ULL) / elapsed_us;
  if (pct > (uint64_t)max_pct_x10)
    pct = (uint64_t)max_pct_x10;
  return (uint32_t)pct;
}

static void acct_init_all(void) {
  spinlock_init(&acct_lock);
  ylock_init(&sysstat_buf_lock);
  sysstat_stage = 0;
  g_protected_init_pid = 0;
  __atomic_store_n(&acct_win_start_us, 0ULL, __ATOMIC_RELAXED);
  acct_win_seq = 0;
  for (int c = 0; c < MAX_CPUS; c++) {
    acct_cpu[c].run_pid = -1;
    acct_cpu[c].run_tgid = -1;
    acct_cpu[c].slice_t0 = 0;
    acct_cpu[c].busy_us = 0;
    acct_cpu_base_us[c] = 0;
    acct_cpu_last_pct_x10[c] = 0;
  }
  for (int i = 0; i < MAX_PROCESSES; i++) {
    acct_grp_us[i] = 0;
    acct_slot_gen[i] = 0;
    acct_proc[i].gen = 0;
    acct_proc[i].last_pct_x10 = 0;
    acct_proc[i].base_us = 0;
  }
}

static void acct_slot_reset(int pid) {
  if (pid <= 0 || pid >= MAX_PROCESSES)
    return;
  uint64_t f = spinlock_acquire_irqsave(&acct_lock);
  acct_slot_gen[pid]++;
  acct_grp_us[pid] = 0;
  acct_proc[pid].gen = acct_slot_gen[pid];
  acct_proc[pid].base_us = 0;
  acct_proc[pid].last_pct_x10 = 0;
  spinlock_release_irqrestore(&acct_lock, f);
}

static void acct_rollover_locked(uint64_t now) {
  uint64_t win_start = acct_win_start_us;
  if (win_start == 0) {
    for (int c = 0; c < MAX_CPUS; c++) {
      if (acct_cpu[c].run_pid >= 0 && acct_cpu[c].slice_t0 > 0 &&
          now > acct_cpu[c].slice_t0) {
        uint64_t d = now - acct_cpu[c].slice_t0;
        acct_cpu[c].busy_us += d;
        int tg = acct_cpu[c].run_tgid;
        if (tg > 0 && tg < MAX_PROCESSES)
          acct_grp_us[tg] += d;
        acct_cpu[c].slice_t0 = now;
      }
      acct_cpu_base_us[c] = acct_cpu[c].busy_us;
      acct_cpu_last_pct_x10[c] = 0;
    }
    for (int i = 1; i < MAX_PROCESSES; i++) {
      acct_proc[i].gen = acct_slot_gen[i];
      acct_proc[i].base_us = acct_grp_us[i];
      acct_proc[i].last_pct_x10 = 0;
    }
    __atomic_store_n(&acct_win_start_us, now ? now : 1ULL, __ATOMIC_RELEASE);
    return;
  }
  if (now <= win_start)
    return;
  uint64_t elapsed = now - win_start;
  if (elapsed < ACCT_WINDOW_US)
    return;

  /* Atomically split every currently-running CPU's in-flight slice at `now`. */
  for (int c = 0; c < MAX_CPUS; c++) {
    if (acct_cpu[c].run_pid >= 0 && acct_cpu[c].slice_t0 > 0 &&
        now > acct_cpu[c].slice_t0) {
      uint64_t live = now - acct_cpu[c].slice_t0;
      acct_cpu[c].slice_t0 = now;
      acct_cpu[c].busy_us += live;
      int tg = acct_cpu[c].run_tgid;
      if (tg > 0 && tg < MAX_PROCESSES)
        acct_grp_us[tg] += live;
    }
  }

  uint32_t ncpu = (uint32_t)process_get_num_cpus();
  if (ncpu == 0) ncpu = 1;
  if (ncpu > MAX_CPUS) ncpu = MAX_CPUS;
  uint32_t max_proc_pct = ncpu * 1000u;

  uint64_t total_busy = 0;
  uint32_t core_q[MAX_CPUS];
  uint64_t core_r[MAX_CPUS];
  uint32_t sum_q = 0;
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    uint64_t cur_busy = acct_cpu[c].busy_us;
    uint64_t delta = (cur_busy >= acct_cpu_base_us[c])
                         ? (cur_busy - acct_cpu_base_us[c]) : 0;
    acct_cpu_base_us[c] = cur_busy;
    if (c >= ncpu) {
      acct_cpu_last_pct_x10[c] = 0;
      core_q[c] = 0;
      core_r[c] = 0;
      continue;
    }
    if (delta > elapsed)
      delta = elapsed;
    total_busy += delta;
    if (delta == elapsed) {
      core_q[c] = 1000u;
      core_r[c] = 0;
    } else if (delta <= (~0ULL) / 1000ULL) {
      uint64_t num = delta * 1000u;
      core_q[c] = (uint32_t)(num / elapsed);
      core_r[c] = num % elapsed;
    } else {
      uint64_t d_hi = delta / 1000u;
      uint64_t e_hi = elapsed / 1000u;
      if (e_hi == 0) e_hi = 1;
      core_q[c] = (uint32_t)((d_hi * 1000u) / e_hi);
      if (core_q[c] > 1000u) core_q[c] = 1000u;
      core_r[c] = 0;
    }
    sum_q += core_q[c];
  }

  /* Apportion rounding residual via largest-remainder so sum(cpu_pct_x10)
   * equals the rounded total_busy percentage and never falls below any
   * migrated process's rounded percentage. */
  uint32_t want_total = acct_pct_x10(total_busy, elapsed, max_proc_pct);
  if (want_total > sum_q) {
    uint32_t need = want_total - sum_q;
    uint8_t used[MAX_CPUS];
    for (uint32_t c = 0; c < ncpu; c++)
      used[c] = 0;
    for (uint32_t step = 0; step < need; step++) {
      int best = -1;
      for (uint32_t c = 0; c < ncpu; c++) {
        if (used[c] || core_q[c] >= 1000u)
          continue;
        if (best < 0 || core_r[c] > core_r[best])
          best = (int)c;
      }
      if (best < 0)
        break;
      core_q[best]++;
      used[best] = 1;
    }
  }
  for (uint32_t c = 0; c < ncpu; c++)
    acct_cpu_last_pct_x10[c] = core_q[c];

  for (int i = 1; i < MAX_PROCESSES; i++) {
    uint64_t cur_us = acct_grp_us[i];
    uint64_t delta;
    if (acct_proc[i].gen == acct_slot_gen[i]) {
      delta = (cur_us >= acct_proc[i].base_us)
                  ? (cur_us - acct_proc[i].base_us) : 0;
    } else {
      delta = cur_us;
      acct_proc[i].gen = acct_slot_gen[i];
    }
    acct_proc[i].base_us = cur_us;
    uint32_t ppct = acct_pct_x10(delta, elapsed, max_proc_pct);
    if (ppct > want_total)
      ppct = want_total;
    acct_proc[i].last_pct_x10 = ppct;
  }

  __atomic_store_n(&acct_win_start_us, now, __ATOMIC_RELEASE);
  acct_win_seq++;
}

static uint64_t acct_switch_out_at(uint32_t cpu, uint64_t now) {
  if (cpu >= MAX_CPUS)
    return 0;
  uint64_t f = spinlock_acquire_irqsave(&acct_lock);
  if (acct_cpu[cpu].run_pid >= 0 && acct_cpu[cpu].slice_t0 > 0 &&
      now > acct_cpu[cpu].slice_t0) {
    uint64_t d = now - acct_cpu[cpu].slice_t0;
    acct_cpu[cpu].busy_us += d;
    int tg = acct_cpu[cpu].run_tgid;
    if (tg > 0 && tg < MAX_PROCESSES)
      acct_grp_us[tg] += d;
  }
  acct_cpu[cpu].run_pid = -1;
  acct_cpu[cpu].run_tgid = -1;
  acct_cpu[cpu].slice_t0 = 0;
  if (acct_win_start_us != 0 && now > acct_win_start_us &&
      now - acct_win_start_us >= ACCT_WINDOW_US) {
    acct_rollover_locked(now);
  }
  spinlock_release_irqrestore(&acct_lock, f);
  return now;
}

static void acct_switch_in_at(uint32_t cpu, int next, int tgid,
                              int same_as_prev, uint64_t prev_out_t,
                              uint64_t now) {
  if (cpu >= MAX_CPUS)
    return;
  uint64_t f = spinlock_acquire_irqsave(&acct_lock);
  if (acct_win_start_us == 0) {
    acct_rollover_locked(now);
  } else if (now > acct_win_start_us &&
             now - acct_win_start_us >= ACCT_WINDOW_US) {
    acct_rollover_locked(now);
  }
  acct_cpu[cpu].run_pid = next;
  acct_cpu[cpu].run_tgid = tgid;
  if (same_as_prev && prev_out_t > 0 && now >= prev_out_t) {
    uint64_t start_t = prev_out_t;
    if (start_t < acct_win_start_us)
      start_t = acct_win_start_us;
    acct_cpu[cpu].slice_t0 = start_t;
  } else {
    acct_cpu[cpu].slice_t0 = now ? now : 1ULL;
  }
  spinlock_release_irqrestore(&acct_lock, f);
}

static void acct_update_run_pid(uint32_t cpu, int new_pid, int new_tgid) {
  if (cpu >= MAX_CPUS)
    return;
  uint64_t f = spinlock_acquire_irqsave(&acct_lock);
  if (acct_cpu[cpu].run_pid >= 0) {
    acct_cpu[cpu].run_pid = new_pid;
    acct_cpu[cpu].run_tgid = new_tgid;
  }
  spinlock_release_irqrestore(&acct_lock, f);
}

void process_set_protected_init(int pid) {
  g_protected_init_pid = pid;
}

int process_get_protected_init(void) {
  return g_protected_init_pid;
}

void process_set_kernel_name(int pid, const char *name) {
  if (pid <= 0 || pid >= MAX_PROCESSES || !name)
    return;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  struct process *p = &proc_table[pid];
  if (p->is_kernel_process && p->state != PROC_STATE_FREE &&
      p->state != PROC_STATE_EXITED) {
    int i = 0;
    for (; i < 31 && name[i]; i++)
      p->name[i] = name[i];
    p->name[i] = '\0';
  }
  spinlock_release_irqrestore(&proc_lock, flags);
}

#ifdef KERNEL_MODE_UNIT_TEST
void sched_acct_test_reset(uint64_t start_us) {
  uint64_t f = spinlock_acquire_irqsave(&acct_lock);
  acct_win_seq = 0;
  __atomic_store_n(&acct_win_start_us, start_us ? start_us : 1ULL,
                   __ATOMIC_RELEASE);
  for (int c = 0; c < MAX_CPUS; c++) {
    acct_cpu[c].run_pid = -1;
    acct_cpu[c].run_tgid = -1;
    acct_cpu[c].slice_t0 = 0;
    acct_cpu[c].busy_us = 0;
    acct_cpu_base_us[c] = 0;
    acct_cpu_last_pct_x10[c] = 0;
  }
  for (int i = 0; i < MAX_PROCESSES; i++) {
    acct_grp_us[i] = 0;
    acct_proc[i].gen = acct_slot_gen[i];
    acct_proc[i].base_us = 0;
    acct_proc[i].last_pct_x10 = 0;
  }
  spinlock_release_irqrestore(&acct_lock, f);
}

void sched_acct_test_switch_in(uint32_t cpu, int pid, int tgid,
                               uint64_t now_us) {
  acct_switch_in_at(cpu, pid, tgid, 0, 0, now_us);
}

void sched_acct_test_switch_out(uint32_t cpu, uint64_t now_us) {
  (void)acct_switch_out_at(cpu, now_us);
}

void sched_acct_test_rollover(uint64_t now_us) {
  uint64_t f = spinlock_acquire_irqsave(&acct_lock);
  acct_rollover_locked(now_us);
  spinlock_release_irqrestore(&acct_lock, f);
}
#endif

// ---------------------------------------------------------------------------
// Helper: byte-by-byte memory copy (no libc available, avoids SIMD issues)
// ---------------------------------------------------------------------------
static void kmemcpy(void *dst, const void *src, uint64_t n) {
  uint64_t *d = (uint64_t *)dst;
  const uint64_t *s = (const uint64_t *)src;
  uint64_t i = 0;
  for (; i < n / 8; i++) {
    d[i] = s[i];
  }
  uint8_t *d8 = (uint8_t *)dst;
  const uint8_t *s8 = (const uint8_t *)src;
  for (uint64_t j = i * 8; j < n; j++) {
    d8[j] = s8[j];
  }
}

static void kmemset(void *dst, uint8_t val, uint64_t n) {
  uint64_t v64 = 0;
  for (int i = 0; i < 8; i++)
    v64 |= ((uint64_t)val << (i * 8));

  uint64_t *d = (uint64_t *)dst;
  uint64_t i = 0;
  for (; i < n / 8; i++) {
    d[i] = v64;
  }
  uint8_t *d8 = (uint8_t *)dst;
  for (uint64_t j = i * 8; j < n; j++) {
    d8[j] = val;
  }
}

/* C1-k5 (docs/cp-k5.md §1): the per-slot fd tables.  MAX_OPEN_FDS ints per
 * slot (16 KiB on x86_64) used to live inline in struct process; at 4096 fds
 * x 512 slots that is 8 MiB, and the x86_64 image has ~25 MiB left below
 * CP_KHOLE_HI (linker_x64.ld's ASSERT).  So on x86_64 every slot's open_fds
 * points into ONE whole 32 MiB frame-pool block taken here, right after
 * frame_init().  A whole block, not an 8 MiB frame run: the block layer's
 * invariant (free blocks + whole-unit blocks == all blocks, frame_test.c) holds
 * only while nothing outside a whole unit is allocated this early, and a
 * partial block would break it (measured: frame_test.c:118/:196).  The other
 * 24 MiB of the block are unused.  It is never freed; a second process_init()
 * (trap_test's mock setup re-runs frame_init, which forgets every allocation)
 * re-reserves the same block, and that call resets every slot anyway.  No
 * block is a loud halt: a NULL table would fault on the first open.  ARM
 * keeps a static array of its 256-fd tables (192 KiB, the old inline size). */
#define FDT_SLOT_BYTES ((uint64_t)MAX_OPEN_FDS * sizeof(int))
_Static_assert(FDT_SLOT_BYTES * MAX_PROCESSES <= FRAME_BLOCK_SIZE,
               "the fd tables must fit one frame block");
static int fdt_block = -1; /* the block of the first process_init() */

static int process_reserve_or_alloc_block(int *blk_slot, const char *what) {
  if (*blk_slot >= 0) {
    uint64_t lo = frame_block_base_phys(*blk_slot);
    frame_reserve_range(lo, lo + FRAME_BLOCK_SIZE);
  } else {
    *blk_slot = frame_block_alloc_first_free();
  }
  if (*blk_slot < 0) {
    uart_puts("[C2] FATAL: no frame block for ");
    uart_puts(what);
    uart_puts("\n");
    for (;;)
      ;
  }
  return *blk_slot;
}

_Static_assert((uint64_t)sizeof(struct process) * MAX_PROCESSES <= FRAME_BLOCK_SIZE,
               "proc_table must fit one frame block");
_Static_assert((uint64_t)sizeof(struct ho_spawn_ex) * MAX_PROCESSES < FRAME_BLOCK_SIZE,
               "spawn_ex_pool must fit inside spawn_block");
static int proc_block = -1;
static int spawn_block = -1;

static void process_tables_alloc(void) {
  int pb = process_reserve_or_alloc_block(&proc_block, "proc_table");
  proc_table = (struct process *)phys_to_virt(frame_block_base_phys(pb));
  kmemset(proc_table, 0, (uint64_t)sizeof(struct process) * MAX_PROCESSES);

  int sb = process_reserve_or_alloc_block(&spawn_block, "spawn pools");
  uint8_t *sbase = (uint8_t *)phys_to_virt(frame_block_base_phys(sb));
  kmemset(sbase, 0, FRAME_BLOCK_SIZE);
  spawn_ex_pool = (struct ho_spawn_ex *)(void *)sbase;
}

void *process_spawn_args_region(uint64_t bytes) {
  if (spawn_block < 0) return 0;
  uint64_t off = ((uint64_t)sizeof(struct ho_spawn_ex) * MAX_PROCESSES + 15ULL) & ~15ULL;
  if (off + bytes > FRAME_BLOCK_SIZE) {
    uart_puts("[C2] FATAL: spawn_args_pool exceeds spawn_block\n");
    for (;;)
      ;
  }
  uint8_t *sbase = (uint8_t *)phys_to_virt(frame_block_base_phys(spawn_block));
  return (void *)(sbase + off);
}

static void process_fdt_alloc(void) {
  int fb = process_reserve_or_alloc_block(&fdt_block, "per-process fd tables");
  uint8_t *base = (uint8_t *)phys_to_virt(frame_block_base_phys(fb));
  for (int i = 0; i < MAX_PROCESSES; i++)
    proc_table[i].open_fds = (int *)(void *)(base + (uint64_t)i * FDT_SLOT_BYTES);
}

static volatile int g_live_proc_count = 0;

static inline void proc_clear_slot_hints(int pid) {
  if (pid >= 0 && pid < MAX_PROCESSES) {
    uint64_t bit = 1ull << (pid & 63);
    int w = pid >> 6;
    if (__atomic_load_n(&proc_live_mask[w], __ATOMIC_RELAXED) & bit)
      __atomic_fetch_and(&proc_live_mask[w], ~bit, __ATOMIC_RELEASE);
    if (__atomic_load_n(&sched_sleep_hint[w], __ATOMIC_RELAXED) & bit)
      __atomic_fetch_and(&sched_sleep_hint[w], ~bit, __ATOMIC_RELEASE);
  }
}

static inline void proc_set_free_locked(struct process *q) {
  if (q->state != PROC_STATE_FREE && !q->is_thread) {
    if (__atomic_sub_fetch(&g_live_proc_count, 1, __ATOMIC_RELAXED) < 0)
      __atomic_store_n(&g_live_proc_count, 0, __ATOMIC_RELAXED);
  }
  q->state = PROC_STATE_FREE;
  proc_clear_slot_hints(q->pid);
  proc_clear_wait_stamp(q->pid);
  proc_epoll_forget(q->pid);
  sched_dequeue(q);
}

/* M6/L32 & Gate C1/C2 (pidfd): every pid slot carries a non-zero allocation
 * sequence number so signal diagnostics and pidfd_open/waitid(P_PIDFD) can
 * detect when a slot has been freed and handed to a new process or thread. */
static uint32_t pid_alloc_seq[MAX_PROCESSES];

static inline void proc_hint_live(int pid) {
  if (pid >= 0 && pid < MAX_PROCESSES) {
    uint64_t bit = 1ull << (pid & 63);
    int w = pid >> 6;
    if (!(__atomic_load_n(&proc_live_mask[w], __ATOMIC_RELAXED) & bit))
      __atomic_fetch_or(&proc_live_mask[w], bit, __ATOMIC_RELEASE);
  }
}

static inline void proc_alloc_leader_locked(struct process *q) {
  if (q->state == PROC_STATE_FREE)
    __atomic_add_fetch(&g_live_proc_count, 1, __ATOMIC_RELAXED);
  q->is_thread = 0;
  q->state = PROC_STATE_ALLOCATED;
  proc_clear_wait_stamp(q->pid);
  proc_hint_live(q->pid);
  if (q->pid > 0 && q->pid < MAX_PROCESSES) {
    if (++pid_alloc_seq[q->pid] == 0) pid_alloc_seq[q->pid] = 1;
  }
}

// ---------------------------------------------------------------------------
// Process Init
// ---------------------------------------------------------------------------
/**
 * Initializes the process subsystem.
 * Sets up the process table, memory locks, and per-CPU current PID trackers.
 */
void process_init(void) {
  spinlock_init(&proc_lock);
  __atomic_store_n(&g_live_proc_count, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&sched_total_ready, 0u, __ATOMIC_RELAXED);
  __atomic_store_n(&sched_online_mask_val, 1ULL, __ATOMIC_RELAXED);
  for (int i = 0; i < MAX_CPUS; i++)
    __atomic_store_n(&cpu_seen[i], 0, __ATOMIC_RELAXED);
  __atomic_store_n(&cpu_seen[0], 1, __ATOMIC_RELAXED);
  __atomic_store_n(&cpus_seen_count, 1, __ATOMIC_RELAXED);
/* IRQ class: the timer tick takes it from the scheduler (see lock.h).  This
   is exactly the lock that must stay an irqsave spinlock. */
  lock_register(&proc_lock, "proc_lock", LOCK_RANK_PROC, LOCK_CLASS_IRQ);
  for (int i = 0; i < MAX_CPUS; i++) {
    spinlock_init(&rq[i].lock);
    lock_register(&rq[i].lock, rq_lock_names[i], LOCK_RANK_RQ, LOCK_CLASS_IRQ);
    rq[i].non_empty_mask = 0;
    rq[i].nr_running = 0;
    rq[i].pick_epoch = 0;
    rq[i].enq_seq = 0;
    for (int b = 0; b < SCHED_PRIO_LEVELS; b++) {
      rq[i].head[b] = -1;
      rq[i].tail[b] = -1;
    }
  }
  for (int w = 0; w < PROC_HINT_WORDS; w++) {
    __atomic_store_n(&sched_ready_hint[w], 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&sched_sleep_hint[w], 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&proc_live_mask[w], 0ull, __ATOMIC_RELAXED);
  }
  /* P2.2 (design section 2): the frame bitmap is the single source of
     truth for pool state; the 32 MiB block layer is layered on it. */
  frame_init();
  process_tables_alloc();
  process_fdt_alloc();
  acct_init_all();
  for (int i = 0; i < MAX_PROCESSES; i++) {
    proc_table[i].pid = i;
    proc_table[i].state = PROC_STATE_FREE;
    proc_table[i].parent_pid = -1;
    proc_table[i].exe_path[0] = '\0';
    proc_table[i].user_l2_table = 0;
    proc_table[i].phys_block_idx = -1;
    proc_table[i].user_phys_base = 0;
    proc_table[i].num_open_fds = 0;
    proc_table[i].wake_ms = 0;
    /* P1: group/thread/futex state (design section 1). */
    proc_table[i].tgid = i;
    proc_table[i].is_thread = 0;
    proc_table[i].live_threads = 0;
    proc_table[i].tls_base = 0;
    proc_table[i].gs_base = 0;
    proc_table[i].futex_uaddr = 0;
    proc_table[i].thread_ret = 0;
    /* Per-CPU runqueue, priority & affinity defaults. */
    proc_table[i].cpu_affinity = ~0ULL;
    proc_table[i].nice = 0;
    proc_table[i].sched_prio = sched_nice_to_prio(0);
    proc_table[i].rq_cpu = -1;
    proc_table[i].last_cpu = -1;
    proc_table[i].rq_prev = -1;
    proc_table[i].rq_next = -1;
    proc_table[i].enqueued_epoch = 0;
    /* P5 (D7): signal/env state on every slot ("" env = empty set, no
       pending, all dispositions default). */
    proc_table[i].env[0] = '\0';
    proc_table[i].envc = 0;
    proc_table[i].sig_pending = 0;
    proc_table[i].sig_pending_dir = 0;
    proc_table[i].sig_restorer = 0;
    proc_table[i].sig_in_handler = 0;
    proc_table[i].sig_frame = 0;
    proc_table[i].sig_park_kind = 0;
    proc_table[i].sig_suspended = 0;
    proc_table[i].sig_saved_mask = 0;
    proc_table[i].sig_poll_mask_active = 0;
    proc_table[i].sig_poll_saved_mask = 0;
    proc_table[i].sig_park_nr = 0;
    for (int j = 0; j < HO_SIG_MAX; j++) {
      proc_table[i].sig_handler[j] = 0;
    }
    for (int j = 0; j < MAX_OPEN_FDS; j++) {
      proc_table[i].open_fds[j] = -1;
    }
    process_k5_reset(&proc_table[i]);
  }
  for (int i = 0; i < MAX_CPUS; i++) {
    set_current_process_pid(i, -1);
  }
}

#ifdef __x86_64__
/* GB-152: struct cpu_local is declared once in process.h. */
#endif

void set_current_process_pid(uint32_t cpu, int pid) {
  __atomic_store_n(&cpu_current_pids[cpu], pid, __ATOMIC_SEQ_CST);
#ifdef __x86_64__
  struct process *p = (pid >= 0 && pid < MAX_PROCESSES) ? &proc_table[pid] : 0;
  cpu_locals[cpu].current_proc = p;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

#ifdef __x86_64__
/* C6-p7b: a kernel task's stack outlives its claim.
 *
 * A kernel task runs in ring 0 on its own stack (process_create_kernel), so
 * an interrupt it takes -- the int 0x81 of a yield, the 100 Hz broadcast
 * 0x81, the blk-cache wait's yield -- pushes its frame onto THAT stack and
 * schedule() runs there.  schedule() saves the task, makes it READY (or
 * leaves it parked), claims the next slot and drops proc_lock, and only then
 * runs the switch tail -- resume diagnostics, vm_touch, the next thread's
 * signal delivery, enter_user_space's frame check -- still on the task's
 * stack, until enter_user_space moves RSP or iretqs.  The claim
 * (cpu_current_pids) is already gone, so another CPU may pick the task in
 * that window and resume it at its saved RSP: the resume copies its frame to
 * [rsp-320, rsp) and the task then runs below rsp -- over the frames this
 * CPU is still executing.  Measured (integ9 Gate P5, fullscreen row): CPU 7
 * (now "pid 9", icewm) and CPU 6 (pid 270, the image-prefetch task) both in
 * spin_acquire_raw(&proc_lock) on ONE stack (trap frame 0xFFFF800023FFD7F0
 * on both), CPU 7 #PF at the __builtin_return_address(1) walk (saved RBP
 * 0x46, an RFLAGS image), CPU 6 #GP on a spilled CPU index that held a stack
 * address; then [UNOWNED-FREED] on proc_lock and P5's next spawn -EAGAIN.
 *
 * The pin (cpu_locals[cpu].kstack_pin = slot + 1) is set under proc_lock by
 * the CPU that gives the task up and cleared by enter_user_space once that
 * CPU is done with the stack (or by start_scheduler after a longjmp off it).
 * The pick sites read it under proc_lock and leave a pinned task for a later
 * pass (the pin lasts microseconds: the rest of one switch tail).  The task is
 * READY, so the idle loop's lock-free look keeps coming back for it. */
volatile uint64_t kstack_share_count; /* resumes of a pinned task (see report) */
volatile uint64_t kstack_pin_skips;   /* picks that left a pinned task for later */

/* cpu_local is packed (fixed gs: offsets), so no __atomic on its fields: an
   aligned qword store/load is single-copy atomic on x86_64, the setter and
   the pick sites are ordered by proc_lock, and the barriers keep the compiler
   from moving the accesses across the surrounding code. */
static void kstack_pin_set(uint32_t cpu, int slot) {
  if (cpu < MAX_CPUS) {
    cpu_locals[cpu].kstack_pin = (uint64_t)(slot + 1);
    __asm__ volatile("" ::: "memory");
  }
}

static void kstack_pin_clear(uint32_t cpu) {
  if (cpu < MAX_CPUS) {
    __asm__ volatile("" ::: "memory");
    cpu_locals[cpu].kstack_pin = 0;
    __asm__ volatile("" ::: "memory");
  }
}

/* The CPU other than `self` that is still on slot's stack, or -1. */
static int kstack_pin_holder(int slot, uint32_t self) {
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    if (c == self)
      continue;
    __asm__ volatile("" ::: "memory");
    if (cpu_locals[c].kstack_pin == (uint64_t)(slot + 1))
      return (int)c;
  }
  return -1;
}

/* Under proc_lock: `cpu` is about to resume kernel slot `slot` while CPU
   `holder` still runs on that slot's stack.  Bounded rows, always counted. */
static void kstack_share_report(const char *site, int slot, int holder, uint32_t cpu) {
  uint64_t n = __atomic_add_fetch(&kstack_share_count, 1, __ATOMIC_RELAXED);
  if (n > 16 && (n & 1023) != 0)
    return;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[KSTACK-SHARE] site=");
  kl_s(&kl, site);
  kl_s(&kl, " cpu=");
  kl_i(&kl, (long)cpu);
  kl_s(&kl, " slot=");
  kl_i(&kl, (long)slot);
  kl_s(&kl, " ");
  kl_s(&kl, proc_table[slot].name[0] ? proc_table[slot].name : "?");
  kl_s(&kl, " still on its stack: cpu=");
  kl_i(&kl, (long)holder);
  kl_s(&kl, " n=");
  kl_i(&kl, (long)n);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}
#endif

/* P2.2 (S2): which slot claims `cpu` (-1 = none); the x64 shootdown
 * send path scans these (design section 7.2). */
int current_pid_of_cpu(uint32_t cpu) {
  if (cpu >= MAX_CPUS)
    return -1;
  return cpu_current_pids[cpu];
}

/* P2.2 (S2): release whatever memory backing a slot holds -- the v1
 * 32 MiB block and/or the v2 address space.  Caller holds proc_lock;
 * returns 1 when something was released (the exactly-once token for the
 * group teardown).  Lock order proc_lock -> vm_lock -> frame_lock
 * (design section 5.5). */
static int proc_release_mem_locked(struct process *q) {
  int block = q->phys_block_idx;
  struct addr_space *as = q->as;
  /* GB-216: a thread's `as` is BORROWED from its group (process_thread_create:
     t->as = grp->as).  Releasing it here tore down a live group's address
     space through a dead thread's PCB -- measured: the THRD_T suite's 20th
     test forks, process_create_v2 reuses a freed thread slot, this function
     tears down tgid=2's AS (nr=3 res=35), and vm_as_clone_into then sees
     src->ver == 0.  Drop the pointer unconditionally; free the space only
     when this PCB owns it. */
  q->as = 0;
  if (q->is_thread)
    as = 0;
  if (q->vfork_own_as) {
    /* C1-thr (defensive: teardown releases first): a still-borrowing vfork
       child owns only its parked AS, never the parent's it points at. */
    as = q->vfork_own_as;
    q->vfork_own_as = 0;
  }
  if (block < 0 && !as)
    return 0;
  /* L85: never free an address space another CPU still translates through.
     process_still_running() answers from cpu_current_pids, which is a
     scheduling record -- and group ASes are shared by up to 26 threads, so a
     group whose LEADER slot looks idle can still be the live translation of a
     worker on another CPU.  mmu.c already reports that shape as [FREERACE]
     ("freeing root=... while cpu=N still translates through it"); this turns
     the report into the refusal it always deserved.  Keeping `q->as` attached
     makes the caller skip the slot/block reuse and retry on a later pass.
     The CALLING cpu is excluded: it is tearing down its own AS and
     vm_arch_teardown() already leaves v2 mode for that case. */
  if (as) {
    int c = vm_arch_root_cpu(as->root_phys);
    if (c >= 0 && c != (int)get_cpuid()) {
      /* C1-k4: keep it attached, as the comment above promises.  The
         pointer used to be dropped (q->as = 0 above) on this refusal: the
         AS leaked, and a member still running in it (an exit_group whose
         claim drain timed out) faulted "in=V1 live=0" in its own mapped
         text -- C4-x2 P4 run 8, winedevice.exe. */
      q->as = as;
      return 0;
    }
    /* C1-thr: a CLONE_VFORK child still running in this AS (its parent
       group died under it) keeps it alive until it execs or exits. */
    for (int i = 1; i < MAX_PROCESSES; i++) {
      struct process *b = &proc_table[i];
      if (b != q && b->vfork_own_as && b->as == as) {
        q->as = as;
        return 0;
      }
    }
  }
  q->phys_block_idx = -1;
  if (block >= 0)
    frame_block_free(block);
  if (as)
    vm_as_teardown(as);
  return 1;
}

// ---------------------------------------------------------------------------
// Current process accessor
// ---------------------------------------------------------------------------
/**
 * Returns a pointer to the process structure of the process currently running
 * on this CPU.
 */
struct process *current_process(void) {
#ifdef __x86_64__
  struct process *proc;
  __asm__ volatile("mov %%gs:40, %0" : "=r"(proc));
  return proc;
#else
  uint32_t cpu = get_cpuid();
  if (cpu >= MAX_CPUS)
    return 0;

  // NO LOCK HERE — accessing per-CPU current PID is safe
  int pid = cpu_current_pids[cpu];
  if (pid >= 0 && pid < MAX_PROCESSES) {
    return &proc_table[pid];
  }
  return 0;
#endif
}

/**
 * Gets the physical base address of a process's memory region.
 */
uint64_t process_get_phys_base(int pid) {
  if (pid < 0 || pid >= MAX_PROCESSES)
    return 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  uint64_t base = proc_table[pid].user_phys_base;
  spinlock_release_irqrestore(&proc_lock, flags);
  return base;
}

/**
 * Sets the entry point and stack pointer for a process, and marks it as READY.
 */
void process_set_entry(int pid, uint64_t elr, uint64_t sp) {
  if (pid < 0 || pid >= MAX_PROCESSES)
    return;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  proc_table[pid].context[31] = elr;        // ELR (entry point)
  proc_table[pid].context[33] = sp;         // SP_EL0 (stack pointer)
  /* M6/L36: context[30] is the frame's own user-RSP slot (restore_context
     loads tf->lr from it).  It MUST agree with context[33]: a signal
     delivered at this process's first resume plants its frame at tf->lr, so
     a stale value here moves the handler -- and the rt_sigreturn that
     follows -- onto another process's stack.  Fresh contexts are zeroed, so
     without this the first resume carries lr=0. */
#if defined(__x86_64__)
  proc_table[pid].context[30] = sp;
#else
  proc_table[pid].context[30] = 0;          // ARM64 x30 (LR) = 0 at entry
#endif
#if defined(__x86_64__)
  /* GB-014: on x64 this slot is RFLAGS, not ARM's SPSR. Zero is NOT a valid
   * set of flags to iretq with: bit 1 is architecturally reserved and MUST be
   * 1, so `iretq` with RFLAGS=0 raises #GP with error code 0 and the user
   * process never executes a single instruction -- which is exactly what every
   * staged ELF program did (measured: #GP vector 13, GP ERROR: 0x00000000,
   * first fetch absent from a 199k-line in_asm capture). 0x202 = IF | bit1,
   * the same value the normal x64 create path uses at context[32].
   * On ARM this slot stays 0 (SPSR = EL0t, the correct EL0 state). */
  proc_table[pid].context[32] = 0x202;
#else
  proc_table[pid].context[32] = 0;          // SPSR = EL0t
#endif
  proc_table[pid].context[34] = 0;          // x64: force is_kernel_process classification
  proc_table[pid].context[35] = 0;          //      (a fresh user program resumes as 0x1B/0x23)
  proc_mark_ready(&proc_table[pid]); // Mark as runnable!
  spinlock_release_irqrestore(&proc_lock, flags);
}

// ---------------------------------------------------------------------------
// Process Create — allocate a PID and a 2MB physical region
// ---------------------------------------------------------------------------
/**
 * Allocates a new process entry from the process table and a 2MB physical
 * memory region.
 *
 * Slot 0 is reserved and never allocated: user-visible process IDs start at
 * 1 so that pid 0 can never be confused with "no process".  Callers test
 * spawn() results with pid <= 0, waitpid(0) means "wait for any child", and
 * PROCTEST asserts getpid() != 0 — all of which rely on a live child never
 * being pid 0.
 *
 * Returns:
 *   New PID (>= 1) on success, -1 on failure.
 */

/* Create a process.  Never waits for memory: a full physical pool makes
 * this fail so the caller can retry.  (A bounded sleep here was tried
 * and removed: the yield parks a kernel-mode context — boot thread or
 * spawn worker — in WFE, and preemption of those contexts corrupted
 * their saved state, producing instruction aborts at ELR=0.  Callers
 * that can wait do so by retrying the whole spawn.) */
/* (The v1/v2 bodies live in process_create_internal_ver below; these
 * thin wrappers keep the historical entry points.) */

/* True while any core is still executing this pid: a process that has
 * just set its own state to EXITED keeps running its exit path until the
 * context switch completes, so its slot and physical block must not be
 * handed to a new process yet. */
/* GB-179: forward declaration -- defined near the scheduler loop (the GB-057
   deadclaim test the reaper reuses). */
int slot_claimed_only_by_halted_cpus(int k);

static int process_still_running(int pid) {
  for (int c = 0; c < MAX_CPUS; c++) {
    if (cpu_current_pids[c] == pid)
      return 1;
  }
  return 0;
}

/* GB-179: reap parked slots without waiting for a spawn.  Same admission
 * rules as the spawn-time reclaim in process_create_internal(): an EXITED slot
 * whose parent is gone can never be waitpid()ed, and a THREAD_DONE slot can go
 * once it is off every CPU and its group is dead.  Without this the 63-program
 * wave parks 18 EXITED + 40 THREAD_DONE slots and only a later spawn frees
 * them -- a table that is full has no later spawn.  Caller holds proc_lock. */
static int proc_reap_parked_locked(void) {
  int n = 0;
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *q = &proc_table[i];
    /* GB-179: a CPU that recorded its own halt will never run the slot again,
       so a claim held only by halted CPUs is dead (same rule as GB-057's
       [DEADCLAIM]).  Without this a THREAD_DONE slot claimed by a halted CPU
       parks for ever and keeps the table full. */
    int off_cpu = !process_still_running(i) ||
                  slot_claimed_only_by_halted_cpus(i);
    if (!off_cpu)
      continue;
    if (q->state == PROC_STATE_EXITED) {
      struct process *par =
        (q->parent_pid >= 0 && q->parent_pid < MAX_PROCESSES)
          ? &proc_table[q->parent_pid] : 0;
      if (par && par->state != PROC_STATE_FREE &&
          par->state != PROC_STATE_EXITED) {
        /* Live parent: keep the zombie PCB + exit_status for waitpid(), but
           release its address space / frames immediately once off-CPU so
           OOM-killed or exited children do not pin RAM until waitpid(). */
        if (q->teardown_done && !q->is_thread &&
            (q->as || q->phys_block_idx >= 0)) {
          if (proc_release_mem_locked(q))
            n++;
        }
        continue;
      }
      proc_release_mem_locked(q);
      proc_set_free_locked(q);
      q->exit_status = 0;
      n++;
    } else if (q->state == PROC_STATE_THREAD_DONE) {
      /* H4-kglitch: a leader-exited anchor whose group is mid-exit
         (exit_owner set) is not a tombstone yet: it becomes EXITED when
         the teardown ends, and freeing it here lost the child to waitpid. */
      if (!q->is_thread && (q->live_threads != 0 || q->exit_owner))
        continue;
      if (!q->is_thread && (q->phys_block_idx >= 0 || q->as))
        proc_release_mem_locked(q);
      proc_set_free_locked(q);
      n++;
    } else if (q->state == PROC_STATE_FREE && !q->is_thread &&
               (q->as || q->phys_block_idx >= 0)) {
      /* C1-k4: a group reaped by reap_deliver_locked (its parent was
         parked in wait4) goes FREE with its address space still attached,
         and kept it until the slot was handed out again.  With cyclic pids
         over 512 slots that is up to ~500 dead address spaces: measured
         (linux_probe_exitgroup X6) a 5.3 GiB drop in free memory after 140
         short-lived children.  Release it as soon as the slot is off every
         CPU (proc_release_mem_locked still refuses while a CPU translates
         through the root). */
      if (proc_release_mem_locked(q))
        n++;
    }
  }
  return n;
}

/* ---------------------------------------------------------------------------
 * P1 (docs/browser/p1-threads-design.md sections 1/3/5/6): threads & groups.
 * A thread IS a PCB slot sharing its leader's address space; the leader PCB
 * is the group anchor and owns all shared state.
 * ------------------------------------------------------------------------- */

/* Shared-state routing (D7): map any member to its group anchor; a leader
 * (or plain process) maps to itself; NULL passes through so existing null
 * checks keep their meaning. */
struct process *process_group(struct process *p) {
  if (!p)
    return p;
  if (p->is_thread && p->tgid > 0 && p->tgid < MAX_PROCESSES)
    return &proc_table[p->tgid];
  return p;
}

/* TLS register access (design section 4).  mrs/msr tpidr_el0 and rdmsr/wrmsr
 * are legal under -mgeneral-regs-only (design section 0).  IA32_FS_BASE is
 * MSR 0xC0000100. */
static uint64_t tls_read_live(void) {
#ifdef __x86_64__
  uint32_t lo, hi;
  __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000100));
  return ((uint64_t)hi << 32) | (uint64_t)lo;
#else
  uint64_t v;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v));
  return v;
#endif
}

static void tls_write_live(uint64_t v) {
#ifdef __x86_64__
  __asm__ volatile("wrmsr" : : "a"((uint32_t)v), "d"((uint32_t)(v >> 32)),
                   "c"(0xC0000100));
#else
  __asm__ volatile("msr tpidr_el0, %0" : : "r"(v));
#endif
}

#ifdef __x86_64__
/* cp P1: the user GS base.  In ring 0 GS_BASE (0xC0000101) is this CPU's
 * cpu_locals block and the RUNNING thread's user value waits in
 * IA32_KERNEL_GS_BASE (0xC0000102); every return to ring 3 executes swapgs
 * (src/kernel/arch/x64/trap.c), which makes it live.  So "install the user
 * GS base" is a write of KERNEL_GS_BASE while in the kernel. */
static void user_gs_write_live(uint64_t v) {
  __asm__ volatile("wrmsr" : : "a"((uint32_t)v), "d"((uint32_t)(v >> 32)),
                   "c"(0xC0000102));
}
#endif

/* True while any OTHER dead member of `grp` is still claimed by a CPU.  The
 * exit_group wait is tick-granular (design section 1): each RUNNING member is
 * preempted once by its own timer tick; parked members hold no claim and are
 * gone already. */
static void resched_cpu(uint32_t c);

/* C1-k4: send every CPU that runs a THREAD_DONE member of `grp` through
 * schedule() now, so it stops executing (and translating through) the dying
 * group.  Members were only preempted by their own next tick before. */
static void group_kick_members(struct process *grp, struct process *self) {
  uint32_t mask = 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    int pid = cpu_current_pids[c];
    if (pid <= 0 || pid >= MAX_PROCESSES || &proc_table[pid] == self)
      continue;
    if (proc_table[pid].tgid == grp->pid && c != get_cpuid())
      mask |= 1u << c;
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  for (uint32_t c = 0; c < MAX_CPUS; c++)
    if (mask & (1u << c))
      resched_cpu(c);
}

static int group_claims_pending(struct process *grp, struct process *self) {
  int pending = 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *m = &proc_table[i];
    if (m == self || m->tgid != grp->pid || m->state != PROC_STATE_THREAD_DONE)
      continue;
    if (process_still_running(m->pid)) {
      pending = 1;
      break;
    }
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return pending;
}

uint32_t process_slot_seq(int pid) {
  if (pid <= 0 || pid >= MAX_PROCESSES)
    return 0;
  return pid_alloc_seq[pid];
}

/* ---------------------------------------------------------------------------
 * P5 (D5.3/D5.4/D5.6): unified reap delivery + slot forensics.
 * ------------------------------------------------------------------------- */

/* D5.6: zombie accounting for the pressure forensics.  "zombie" = an
 * EXITED leader still waiting to be reaped by a live parent ("UI process
 * stopped reaping" is this number climbing).  Diagnostic only: unlocked
 * reads, called on exhaustion paths. */
static int zombie_slots_count(int *exited_out) {
  int z = 0, e = 0;
  for (int i = 0; i < MAX_PROCESSES; i++) {
    if (proc_table[i].state != PROC_STATE_EXITED)
      continue;
    e++;
    int par = proc_table[i].parent_pid;
    if (par > 0 && par < MAX_PROCESSES)
      z++;
  }
  if (exited_out)
    *exited_out = e;
  return z;
}

/* D5.7: the reap status word goes into the PARENT's memory while this
 * runs on the dying child's context.  v1: translation via user_phys_base
 * (same shape as before); v2: the page was materialized by
 * process_user_ok() above, bytes land through vm_kwrite. */
static void reap_status_write(struct process *parent, uint64_t va, int st) {
  if (parent->as) {
    vm_kwrite(parent, va, &st, 4);
    return;
  }
  uint64_t off = va - USER_VIRT_BASE;
  if (off + 4 <= USER_REGION_SIZE && parent->user_phys_base)
    *(int *)phys_to_virt(parent->user_phys_base + off) = st;
}

/* --- W2-5 (selfhost): wait4 rusage ----------------------------------- *\
 * LLVM's sys::Wait -> wait4 (Program.inc:413-468) reads, on the rare
 * ProcStat path, ru_utime + ru_stime (ProcessStatistics) and ru_maxrss
 * (PeakMemory); the rest of the struct rides along zeroed.  The kernel
 * keeps no per-process CPU/IO accounting (that is W2-17, getrusage with
 * real times), so utime/stime and every counter stay 0 -- documented
 * zeros.  The one honest value we DO know: a v1 process owns a full
 * pre-allocated 32 MiB physical block, so its resident set (== peak) is
 * USER_REGION_SIZE in KiB; v2 AS pages are not frame-counted here. */

/* C1-k5: CPU time is now real (schedule()'s accounting, see ru_charge_locked).
 * All of it is reported as ru_utime: the kernel cannot split user from system
 * time without hooks on every trap entry, and a total under utime is what
 * Linux's tick accounting also gives a compute-bound thread.  ru_stime stays
 * 0 (documented, docs/cp-k5.md §4). */
static uint64_t ru_slice_t0_peek(uint32_t cpu); /* C1-k5: schedule()'s stamp */
/* C1-k6: `us` is the total CPU time, `sys` its system part (clamped). */
static void ho_rusage_set(struct ho_rusage *ru, uint64_t us, uint64_t sys,
                          uint64_t nv, uint64_t niv, const struct process *who) {
  int64_t *w = (int64_t *)ru;
  for (int i = 0; i < (int)(sizeof(struct ho_rusage) / sizeof(int64_t)); i++)
    w[i] = 0;
  if (sys > us) sys = us;
  uint64_t usr = us - sys;
  ru->ru_utime_sec = (int64_t)(usr / 1000000u);
  ru->ru_utime_usec = (int64_t)(usr % 1000000u);
  ru->ru_stime_sec = (int64_t)(sys / 1000000u);
  ru->ru_stime_usec = (int64_t)(sys % 1000000u);
  ru->ru_nvcsw = (int64_t)nv;
  ru->ru_nivcsw = (int64_t)niv;
  if (who && !who->as)
    ru->ru_maxrss = (int64_t)(USER_REGION_SIZE / 1024);
}

/* wait4's rusage: the child's whole group plus its own reaped children
 * (Linux wait_task_zombie: RUSAGE_BOTH). */
static void ho_rusage_fill(struct ho_rusage *ru, const struct process *child) {
  if (!child) {
    ho_rusage_set(ru, 0, 0, 0, 0, 0);
    return;
  }
  ho_rusage_set(ru, child->ru_grp_us + child->ru_ch_us,
                child->ru_grp_sys_us + child->ru_ch_sys_us,
                child->ru_grp_nvcsw + child->ru_ch_nvcsw,
                child->ru_grp_nivcsw + child->ru_ch_nivcsw, child);
}

/* C1-k5: a reaped child's totals move into the parent group's RUSAGE_CHILDREN.
 * Caller holds proc_lock. */
static void ru_reap_charge_locked(struct process *pgrp, const struct process *child) {
  if (!pgrp || !child) return;
  pgrp->ru_ch_us += child->ru_grp_us + child->ru_ch_us;
  pgrp->ru_ch_sys_us += child->ru_grp_sys_us + child->ru_ch_sys_us;
  pgrp->ru_ch_nvcsw += child->ru_grp_nvcsw + child->ru_ch_nvcsw;
  pgrp->ru_ch_nivcsw += child->ru_grp_nivcsw + child->ru_ch_nivcsw;
}

/* C1-k6 (docs/cp-k6.md §5): the per-trap stamps (x86_64 general_interrupt_
 * handler: entry from user mode, and the return to that same user frame).
 * Kernel time between them is the slice's system time; schedule() charges
 * it with the slice (ru_charge_locked). */
void ru_trap_enter(void) {
  struct process *c = current_process();
  if (c) c->ru_kin_us = timer_get_us();
}
void ru_trap_exit(void) {
  struct process *c = current_process();
  if (c && c->ru_kin_us) {
    uint64_t now = timer_get_us();
    if (now > c->ru_kin_us) c->ru_ksl_us += now - c->ru_kin_us;
    c->ru_kin_us = 0;
  }
}

/* C1-k5: getrusage(2) for the compat layer.  who: 0 SELF, -1 CHILDREN,
 * 1 THREAD (anything else is the caller's -EINVAL).  O(1): the group
 * totals are kept by schedule(), so no slot walk.  The running slice of the
 * calling thread is included (it has not been charged yet). */
void process_rusage(struct process *p, int who, struct ho_rusage *ru) {
  struct process *g = process_group(p);
  if (!p || !g) {
    ho_rusage_set(ru, 0, 0, 0, 0, 0);
    return;
  }
  uint64_t live = 0, live_sys = 0;
  {
    uint32_t cpu = get_cpuid();
    uint64_t t0 = cpu < MAX_CPUS ? ru_slice_t0_peek(cpu) : 0;
    uint64_t now = timer_get_us();
    if (t0 && now > t0 && current_process() == p) {
      live = now - t0;
      /* C1-k6: this call is itself kernel time of the live slice */
      live_sys = p->ru_ksl_us + (p->ru_kin_us && now > p->ru_kin_us ? now - p->ru_kin_us : 0);
      if (live_sys > live) live_sys = live;
    }
  }
  if (who == 1)
    ho_rusage_set(ru, p->ru_run_us + live, p->ru_sys_us + live_sys, p->ru_nvcsw,
                  p->ru_nivcsw, g);
  else if (who == -1)
    ho_rusage_set(ru, g->ru_ch_us, g->ru_ch_sys_us, g->ru_ch_nvcsw, g->ru_ch_nivcsw, 0);
  else
    ho_rusage_set(ru, g->ru_grp_us + live, g->ru_grp_sys_us + live_sys,
                  g->ru_grp_nvcsw, g->ru_grp_nivcsw, g);
}

/* Byte-wise 144-byte store into user memory (never a whole-struct cast).
 * v2: pages were demand-materialized by process_user_ok (OQ5), bytes land
 * through vm_kwrite; v1: translate via user_phys_base like
 * reap_status_write.  Safe both on the caller's own context (immediate
 * reap) and cross-context (delayed reap delivery). */
static void user_rusage_store(struct process *p, uint64_t va,
                              const struct ho_rusage *ru) {
  if (p->as) {
    vm_kwrite(p, va, ru, sizeof *ru);
    return;
  }
  uint64_t off = va - USER_VIRT_BASE;
  if (off + sizeof(*ru) <= USER_REGION_SIZE && p->user_phys_base) {
    const uint8_t *src = (const uint8_t *)ru;
    uint8_t *dst = (uint8_t *)phys_to_virt(p->user_phys_base + off);
    for (int k = 0; k < (int)sizeof(*ru); k++)
      dst[k] = src[k];
  }
}

/* --- P5 S3 (D8): delivery-engine helpers ----------------------------- */

/* D6 (frozen table): the fault class (SIGILL/SIGABRT/SIGBUS/SIGSEGV) is
 * accepted-and-recorded but never delivered to a handler, and SIGUSR1/
 * SIGUSR2 delivery is deliberately deferred (D13/OQ3) — a mis-delivered
 * suspend/resume signal must never let WTF's suspend() proceed.  Pending
 * bits for these accumulate harmlessly; everything else delivers.
 *
 * D6/L12: the real-time range 32..63 is now named explicitly.  glibc's
 * pthread_cancel raises SIGCANCEL(32), pthread_setxid broadcasts
 * SIGSETXID(33) and Mono suspends threads on SIGRTMIN(35).  Each carries a
 * handler installed through rt_sigaction, so they are catchable, and
 * without this branch they were stored and never delivered (the 32-slot
 * mask and sig_known() were the other two walls).  The native set below is
 * unchanged. */
static int sig_deliverable(int sig) {
  if (sig <= 0 || sig >= HO_SIG_MAX)
    return 0;
  if (sig >= 32)
    return 1; /* real-time range: SIGCANCEL/SIGSETXID/SIGRTMIN */
  switch (sig) {
  case HO_SIGILL:
  case HO_SIGABRT:
  case HO_SIGBUS:
  case HO_SIGFPE:
  case HO_SIGSEGV:
  case HO_SIGUSR1:
  case HO_SIGUSR2:
  case HO_SIGSTOP:
    return 0;
  default:
    return 1;
  }
}

/* D8.3: a leader parked in a restartable slice (select/poll/sleep: BLOCKED
 * with a wake_ms deadline/slice) is woken NOW so handler delivery happens
 * at the park restart (the syscall rewinds and re-probes; the deadline is
 * not consumed).  Blocked pipe / futex / WAIT_* parks keep their state:
 * their delivery defers until the syscall completes (D8.4).  Caller holds
 * proc_lock. */
static void sig_wake_leader_locked(struct process *grp, int sig) {
  if (!grp || grp->is_thread || grp->is_kernel_process)
    return;
  if (!sig_deliverable(sig) || grp->sig_in_handler)
    return;
  if (grp->state == PROC_STATE_BLOCKED && grp->wake_ms > 0) {
    grp->wake_ms = 0;
    proc_mark_ready(grp);
  }
}

/* D5.3/D5.4: THE unified child-death delivery -- called from every death
 * path (group_teardown for normal exit/exit_group, process_kill_group_sig
 * for kill/fatal signals).  Wakes a parent parked in WAIT_CHILD (matched
 * on the pid its saved context requested), writes the status word, flips
 * the zombie to FREE on delivery, and sets SIGCHLD pending on the parent
 * group.  Caller holds proc_lock; never blocks, O(slots). */
static void reap_deliver_locked(struct process *grp) {
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *parent = &proc_table[i];
    if (parent->state != PROC_STATE_WAIT_CHILD ||
        process_group(parent)->pid != grp->parent_pid)
      continue;
    int want = (int)parent->context[0];
    if (want > 0 && want != grp->pid)
      continue;
    parent->context[0] = grp->pid;         /* waitpid return value */
    if (grp->state != PROC_STATE_FREE)    /* C1-k5: charge the reap once */
      ru_reap_charge_locked(process_group(parent), grp);
    uint64_t stp = parent->wait_status_va; /* saved status pointer */
    parent->wait_status_va = 0;
    if (stp) {
      /* D5.7/OQ5: route the user-range check through P2's helper
         (materializes for v2), then write cross-context. */
      if (process_user_ok(parent, stp, 4, 1) == 0)
        reap_status_write(parent, stp, grp->exit_status);
    }
    /* W2-5: a wait4-blocked parent asked for this child's rusage; fill
       it (re-validated, cross-context) and consume the one-shot request
       so a later WAIT_CHILD wake cannot re-touch a stale pointer. */
    if (parent->wait4_rusage) {
      struct ho_rusage ru;
      ho_rusage_fill(&ru, grp);
      if (process_user_ok(parent, parent->wait4_rusage,
                          (uint64_t)sizeof(struct ho_rusage), 1) == 0)
        user_rusage_store(parent, parent->wait4_rusage, &ru);
      parent->wait4_rusage = 0;
    }
    proc_mark_ready(parent);
    /* Deliver the reap: the anchor's PCB slot is now reusable. */
    proc_set_free_locked(grp);
    grp->exit_status = 0;
  }
  /* D5.4/D8.3: SIGCHLD pending on the parent group so both routes (GLib
     handler, own reaper) observe the death promptly.  The S3 frame engine
     delivers the handler at the leader's next return-to-user boundary; a
     parent parked in a select/poll/sleep slice is woken here. */
  int pp = grp->parent_pid;
  if (pp > 0 && pp < MAX_PROCESSES) {
    struct process *pgp = process_group(&proc_table[pp]);
    if (pgp->state != PROC_STATE_FREE) {
      pgp->sig_pending |= (1ull << (HO_SIGCHLD - 1));
      /* D8.2 minimal siginfo: si_pid = the dead child, si_status = the
         waitpid status word recorded by group_teardown. */
      pgp->sig_child_pid = grp->pid;
      pgp->sig_child_status = grp->exit_status;
      sig_wake_leader_locked(pgp, HO_SIGCHLD);
      /* A compat parent parked in rt_sigsuspend (or another blocking park)
         must be woken just like process_signal_directed() wakes it: Linux
         delivers SIGCHLD through complete_signal(), which interrupts the
         park and kicks the CPU.  This path bypassed process_signal_directed,
         so a handled SIGCHLD stayed pending on the parent group and a
         sigsuspend (GNU timeout's wait loop) slept until its own alarm --
         every `timeout N cmd` returned 124 although the child had exited
         cleanly. */
      if (pgp->abi_flags & PROC_FLAG_LINUX_ABI) {
        extern void linux_compat_signal_interrupt(struct process *)
            __attribute__((weak));
        extern int linux_compat_sig_member_wants(struct process *, int)
            __attribute__((weak));
        if (linux_compat_signal_interrupt) {
          linux_compat_signal_interrupt(pgp);
          if (linux_compat_sig_member_wants &&
              (pgp->state == PROC_STATE_THREAD_DONE ||
               !linux_compat_sig_member_wants(pgp, HO_SIGCHLD))) {
            for (int i = 1; i < MAX_PROCESSES; i++) {
              struct process *m = &proc_table[i];
              if (m == pgp || m->tgid != pgp->pid || !m->is_thread)
                continue;
              if (m->state == PROC_STATE_FREE ||
                  m->state == PROC_STATE_EXITED ||
                  m->state == PROC_STATE_THREAD_DONE)
                continue;
              if (!linux_compat_sig_member_wants(m, HO_SIGCHLD))
                continue;
              linux_compat_signal_interrupt(m);
              sched_kick_pid_cpu(m->pid);
              break;
            }
          } else {
            sched_kick_pid_cpu(pgp->pid);
          }
          sched_wake_idle_cpu();
        }
      }
    }
  }
}

/* Find the nearest living ancestor group with is_subreaper != 0, or -1.
   Caller holds proc_lock. */
static int find_subreaper_ancestor_locked(struct process *dying) {
  int cur_pid = dying->parent_pid;
  for (int depth = 0; depth < MAX_PROCESSES; depth++) {
    if (cur_pid <= 0 || cur_pid >= MAX_PROCESSES)
      return -1;
    struct process *anc = process_group(&proc_table[cur_pid]);
    if (!anc || anc->state == PROC_STATE_FREE ||
        anc->state == PROC_STATE_EXITED || anc->teardown_done ||
        anc == dying)
      return -1;
    if (anc->is_subreaper)
      return anc->pid;
    cur_pid = anc->parent_pid;
  }
  return -1;
}

/* Reparent orphaned children of `dying` to the nearest living subreaper
   ancestor, or reap already-EXITED zombies (and clear parent_pid on live
   orphans) when no subreaper exists.  Also collects live children with armed
   PR_SET_PDEATHSIG so caller can deliver signals after dropping proc_lock.
   Caller holds proc_lock. */
#define PDEATH_BATCH 64
static void reparent_orphans_locked(struct process *dying, int from_kill,
                                    int *pd_pids, uint8_t *pd_sigs,
                                    int pd_cap, int *pd_n) {
  int reaper_pid = find_subreaper_ancestor_locked(dying);
  if (pd_n) *pd_n = 0;
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *ch = &proc_table[i];
    if (ch->is_thread || ch->state == PROC_STATE_FREE ||
        ch->parent_pid != dying->pid || ch == dying)
      continue;
    if (ch->state != PROC_STATE_EXITED && ch->state != PROC_STATE_THREAD_DONE &&
        ch->pdeathsig > 0 && pd_pids && pd_sigs && pd_n && *pd_n < pd_cap) {
      pd_pids[*pd_n] = ch->pid;
      pd_sigs[*pd_n] = ch->pdeathsig;
      (*pd_n)++;
    }
    if (reaper_pid > 0) {
      ch->parent_pid = reaper_pid;
      if (ch->state == PROC_STATE_EXITED)
        reap_deliver_locked(ch);
    } else if (ch->state == PROC_STATE_EXITED) {
      if (!from_kill || !process_still_running(i) ||
          slot_claimed_only_by_halted_cpus(i)) {
        if (from_kill)
          proc_release_mem_locked(ch);
        proc_set_free_locked(ch);
        ch->exit_status = 0;
      } else {
        ch->parent_pid = -1;
      }
    } else {
      ch->parent_pid = -1;
    }
  }
}

static void deliver_pdeathsig_list(const int *pids, const uint8_t *sigs, int n) {
  extern int linux_compat_pdeathsig_allowed(struct process *ch)
      __attribute__((weak));
  for (int i = 0; i < n; i++) {
    struct process *ch = process_get_pcb(pids[i]);
    if (!ch || ch->state == PROC_STATE_FREE || ch->state == PROC_STATE_EXITED ||
        ch->state == PROC_STATE_THREAD_DONE || !ch->pdeathsig)
      continue;
    if (linux_compat_pdeathsig_allowed && !linux_compat_pdeathsig_allowed(ch))
      continue;
    (void)process_signal(pids[i], (int)sigs[i]);
  }
}

/* Group teardown (design section 1): release the shared resources exactly
 * once -- close the group fd table, free the physical block, turn the anchor
 * into a reapable zombie (EXITED; straight to FREE when a parent was already
 * waiting) and deliver the waitpid result.  Runs on the last member's
 * context after the claim wait.  The phys_block_idx >= 0 -> -1 transition
 * (plus the P2.2 as != NULL -> NULL transition) is the exactly-once
 * token: a racing member that also reaches here returns immediately. */
static void group_teardown(struct process *grp, uint64_t code) {
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int block = grp->phys_block_idx;
  if (grp->teardown_done) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return;
  }
  /* GB-159: the exactly-once token is now a flag, not the AS/block pair.
     This CPU is still executing the exit path; a tick between clearing `as`
     and state=EXITED saves a kernel frame that schedule() then refuses to
     resume ([NOAS]: no AS, no v1 base), so the slot stays READY for ever and
     never prints an exit line.  The AS stays attached here and is released by
     the slot-reuse / zombie-reclaim paths, which only take it once
     process_still_running(i) is false -- i.e. no CPU still translates
     through it (the [FREERACE] at mmu.c:665). */
  grp->teardown_done = 1;
  grp->phys_block_idx = -1;
  /* C1-thr: a CLONE_VFORK child that exits hands the parent its memory back
     and lets the suspended parent thread run (Linux: mm_release at exit). */
  process_vfork_release_locked(grp);
  spinlock_release_irqrestore(&proc_lock, flags);

  /* Close the group's descriptors once.  SEC-9 (security-plan.md #9):
   * file_close() claims each fd slot under proc_lock, so a racing kill
   * teardown or sibling close() releases every g_fd exactly once. */
  for (int i = 0; i < MAX_OPEN_FDS; i++) {
    if (grp->open_fds[i] != -1)
      file_close(grp, i);
  }
  vdisp_on_process_exit(grp);

  flags = spinlock_acquire_irqsave(&proc_lock);
  if (block >= 0)
    frame_block_free(block);
  grp->state = PROC_STATE_EXITED;
  sched_dequeue(grp);
  grp->thread_ret = code;
  /* P2.3 (design section 5.4): a fault kill passes PROCESS_STATUS_SIGNAL
     with the signal number; it lands in the waitpid SIGNAL byte (low
     byte, Linux layout).  A normal exit code rides the high byte. */
  if ((int)code & PROCESS_STATUS_SIGNAL)
    grp->exit_status = (int)((int)code & 0x7f);
  else
    grp->exit_status = ((int)code & 0xff) << 8;

  /* Reparent orphaned children to the nearest living subreaper ancestor, or
     reap already-EXITED zombies when no subreaper exists. */
  int pd_pids[PDEATH_BATCH];
  uint8_t pd_sigs[PDEATH_BATCH];
  int pd_n = 0;
  reparent_orphans_locked(grp, 0, pd_pids, pd_sigs, PDEATH_BATCH, &pd_n);

  /* Wake a parent blocked in waitpid() and deliver the reap result.  The
     parent's saved context still holds the syscall args (context[0] = the
     requested pid; the status pointer is in wait_status_va), so a pid-specific wait
     is matched and the user status is filled in place -- through the
     PARENT'S mapping (this runs on the dying group's context, so a
     user-virtual write would land in the wrong block).  P5 (D5.3/D5.4):
     this is now the shared reap_deliver_locked helper, also called from
     the kill path -- the confirmed third-party-kill wakeup gap. */
  reap_deliver_locked(grp);
  /* GB-179: free parked slots now, not on the next spawn (which a full table
     may never reach).  This group's own slot stays EXITED until its CPU
     switches away -- process_still_running() guards it. */
  proc_reap_parked_locked();
  spinlock_release_irqrestore(&proc_lock, flags);
  deliver_pdeathsig_list(pd_pids, pd_sigs, pd_n);
  poll_notify(); /* wake pidfd poll/epoll and waitid waiters */
}

/* C1-thr: CYCLIC pid allocation (Linux alloc_pid: increasing, wrapping).
 * pid == PCB slot, and every slot search used to take the LOWEST free slot,
 * so a pid freed by a reap was the very next pid handed out.  wineserver
 * polls kill(old_pid, 0) on a dead client and then SIGKILLs it
 * (server/process.c process_sigkill): measured, that SIGKILL landed on the
 * next `wine` that had been given the same pid ("Process 3: wine exited
 * (signal 9)"), and pids 1 and 8 were reused inside one wineboot.  Now every
 * search (process create, its zombie/tombstone reclaim passes, and the
 * thread allocator) starts AFTER the pid handed out last and wraps, so a
 * freed pid comes back only after every other slot was tried.  Boot order is
 * unchanged (the cursor starts at 0: the first scan is 1, 2, 3, ...).
 * pid_cursor is only touched under proc_lock. */
static int pid_cursor;
static inline int pid_scan_slot(int k) { /* k = 1 .. MAX_PROCESSES-1 */
  return 1 + (pid_cursor + k - 1) % (MAX_PROCESSES - 1);
}

/* SYS_THREAD_CREATE slot search (design section 1): a FREE slot, else a
 * THREAD_DONE slot under the reclamation gate -- reusable only when
 * !process_still_running; a leader tombstone additionally requires every
 * member dead.  Caller holds proc_lock.  Returns a slot index or -1. */
static int thread_alloc_slot_locked(void) {
  /* C1-thr: cyclic, like process create (see pid_cursor): a tid is a pid. */
  for (int k = 1; k < MAX_PROCESSES; k++) {
    int i = pid_scan_slot(k);
    if (proc_table[i].state == PROC_STATE_FREE) {
      pid_cursor = i;
      return i;
    }
  }
  for (int k = 1; k < MAX_PROCESSES; k++) {
    int i = pid_scan_slot(k);
    struct process *q = &proc_table[i];
    if (q->state != PROC_STATE_THREAD_DONE || process_still_running(i))
      continue;
    if (!q->is_thread && (q->live_threads != 0 || q->exit_owner)) /* H4-kglitch */
      continue;
    if (!q->is_thread && (q->phys_block_idx >= 0 || q->as)) {
      /* Defensive: a leader tombstone must not leak its block/AS. */
      proc_release_mem_locked(q);
    }
    proc_set_free_locked(q);
    pid_cursor = i;
    return i;
  }
  return -1;
}

/* Number of free physical blocks.  Advisory: used by the boot-wave
 * loader to keep headroom for child processes (see program_loader.c).
 * P2.2: derived from the frame bitmap (a block is free when all 8192 of
 * its frames are). */
int phys_block_free_count(void) {
  return frame_phys_block_free_count();
}

/* Claim a free physical block for a new process, reclaiming the blocks
 * of unreapable zombies first (dead or missing parent — nearly every
 * boot-loaded program is in this class once it exits).  Zombies of a
 * LIVE parent are left alone: the parent may still waitpid() them.
 * The block layer lives on the frame bitmap now (P2.2/D3); the
 * first-fit order, the zombie reclamation and the re-hand semantics
 * are unchanged.  Caller holds proc_lock.  Returns the block index, or
 * -1 when the pool is genuinely empty. */
static int phys_block_alloc_locked(void) {
  int idx = frame_block_alloc_first_free();
  if (idx >= 0)
    return idx;
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *q = &proc_table[i];
    if (q->state != PROC_STATE_EXITED || process_still_running(i))
      continue;
    struct process *par =
      (q->parent_pid >= 0 && q->parent_pid < MAX_PROCESSES)
        ? &proc_table[q->parent_pid] : 0;
    if (par && par->state != PROC_STATE_FREE &&
        par->state != PROC_STATE_EXITED)
      continue; /* live parent: keep its zombie */
    /* P2.2 (design section 2.3): a reclaimable v2 zombie's AS frames +
       tables come back here, lazily (allocator pressure or slot reuse),
       exactly mirroring the v1 block behavior. */
    if (q->as) {
      struct addr_space *zas = q->as;
      q->as = 0;
      vm_as_teardown(zas);
    }
    if (q->phys_block_idx >= 0) {
      /* The zombie still holds its (marked) block: hand it over as-is,
         exactly like the v1 phys_blocks_used[] path did. */
      int idx2 = q->phys_block_idx;
      q->phys_block_idx = -1;
      proc_set_free_locked(q);
      return idx2;
    }
    proc_set_free_locked(q);
  }
  return -1;
}

/* Shared process-creation body.  Never waits for memory; see
 * process_create() for why.  P2.2 (S2): `ver` selects the backing --
 * AS_V1 takes a 32 MiB block (today's semantics), AS_V2 takes an
 * address space and no block. */
/* Number of free process slots (1..MAX_PROCESSES-1; slot 0 is reserved).
 * Exported for the loader's retry loop (program_loader.c) to tell a
 * DRAINING transient — slots free continuously as processes exit — from
 * a STUCK table with no progress (the famine signature: zero exits for
 * minutes).  Patient waits must only extend while the table drains. */
int process_free_slots(void) {
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int n = 0;
  for (int i = 1; i < MAX_PROCESSES; i++) {
    if (proc_table[i].state == PROC_STATE_FREE)
      n++;
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return n;
}

/* GB-217: an AS-pool entry is reclaimable when the pid has no owner left:
   no PCB (anchor or borrowing thread) points at an AS with this tgid, and no
   CPU still claims the pid (a slot in its deferred-release exit tail must not
   have its AS freed under it). */
int proc_as_pool_reclaimable(uint64_t tgid) {
  if (tgid == 0 || tgid >= MAX_PROCESSES)
    return 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int ret = 1;
  if (process_still_running((int)tgid))
    ret = 0;
  for (int i = 1; ret && i < MAX_PROCESSES; i++) {
    struct process *p = &proc_table[i];
    if (p->state == PROC_STATE_FREE || !p->as)
      continue;
    if (p->as->tgid == tgid) {
      ret = 0; /* a live PCB still translates through this AS */
      break;
    }
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return ret;
}

/* GB-217: name the slot whose pid was reused while its AS pool entry was
   still AS_V2.  Diagnostic only; called from vm_as_create without proc_lock
   (the create path does not hold it there). */
void proc_as_collision_note(uint64_t pid, uint64_t epoch) {
  if (pid >= MAX_PROCESSES)
    return;
  struct process *p = &proc_table[pid];
  struct kline k;
  kl_init(&k);
  kl_s(&k, "[GB124-AS] collision pid="); kl_i(&k, (long)pid);
  kl_s(&k, " state="); kl_i(&k, (long)p->state);
  kl_s(&k, " thread="); kl_i(&k, p->is_thread);
  kl_s(&k, " tgid="); kl_i(&k, (long)p->tgid);
  kl_s(&k, " td="); kl_i(&k, p->teardown_done);
  kl_s(&k, " as="); kl_hex(&k, (uint64_t)(uintptr_t)p->as);
  kl_s(&k, " epoch="); kl_i(&k, (long)epoch);
  kl_s(&k, " name="); kl_s(&k, p->name[0] ? p->name : "-");
  kl_s(&k, "\n");
  kl_emit(&k);
}

static int process_create_internal_ver(int ver) {
  /* P8.2 (soak famine class): the per-call trace prints below are
     unthrottled and every loader/spawn retry emits them — a slot shortage
     turned a 35-minute run into a 145k-line console storm that saturated
     the UART and stalled the exits that free slots.  Show the first few
     events for diagnosis, then stay silent (the failure-class prints are
     rate-limited separately at their sites). */
  static int create_trace_count;
  int trace = create_trace_count < 4;
  if (trace)
    create_trace_count++;
  if (trace)
    uart_puts("Inside process_create: acquiring lock...\n");
  int pid = -1;
  int block_idx = -1;
  uint64_t p_flags = spinlock_acquire_irqsave(&proc_lock);
  for (int k = 1; k < MAX_PROCESSES; k++) {
    int i = pid_scan_slot(k);
    if (proc_table[i].state == PROC_STATE_FREE) {
      /* GB-159: if the previous pid's CPU is still in its teardown tail, the
         slot is not reusable yet -- reusing it would collide the pid and free
         an AS a CPU still translates through.  The zombie/reclaim paths below
         do the same check. */
      if (process_still_running(i))
        continue;
      /* A reaped slot can still carry the deferred AS (see sys_wait4);
         release it before the slot is handed out, or the AS_V2 pool leaks a
         slot and every later spawn collides. */
      if (proc_table[i].phys_block_idx >= 0 || proc_table[i].as)
        proc_release_mem_locked(&proc_table[i]);
      pid = i;
      proc_alloc_leader_locked(&proc_table[i]);
      /* GB-068 probe: -1 distinguishes "never called the kernel" from
         "syscall 0", which 0 could not.  Not context[] -- zeroing the whole
         register context was measured to change nothing (68 -> 58 records of
         the same shape) and was reverted. */
      proc_table[i].last_syscall = -1;
      proc_table[i].last_ret = 0;
      proc_table[i].sys_ring_at = 0;
#ifdef RW_SC_RING
      proc_table[i].sc_hist_at = 0;
#endif
      break;
    }
  }

  if (pid >= 0)
    pid_cursor = pid;
  if (pid < 0) {
    /* No free slots: reclaim zombies that can never be reaped —
       processes whose parent no longer exists or never did (kernel
       kernel-loaded programs have parent_pid = -1, so nearly every
       boot-loaded program is in this class once it exits).  Zombies of a LIVE parent are
       left alone: the parent may still waitpid() them.  Slot 0 is
       reserved and never handed out here either. */
    for (int k = 1; k < MAX_PROCESSES && pid < 0; k++) {
      int i = pid_scan_slot(k);
      struct process *q = &proc_table[i];
      if (q->state != PROC_STATE_EXITED || process_still_running(i))
        continue;
      struct process *par =
        (q->parent_pid >= 0 && q->parent_pid < MAX_PROCESSES)
          ? &proc_table[q->parent_pid] : 0;
      if (par && par->state != PROC_STATE_FREE &&
          par->state != PROC_STATE_EXITED)
        continue; /* live parent: keep its zombie */
      proc_release_mem_locked(q);
      proc_set_free_locked(q);
      pid = i;
      proc_alloc_leader_locked(&proc_table[i]);
    }
    /* P1 (design section 1): THREAD_DONE slots are reusable only once the
       thread is off every CPU; a leader's slot additionally requires every
       group member dead (live_threads == 0). */
    for (int k = 1; k < MAX_PROCESSES && pid < 0; k++) {
      int i = pid_scan_slot(k);
      struct process *q = &proc_table[i];
      if (q->state != PROC_STATE_THREAD_DONE || process_still_running(i))
        continue;
      if (!q->is_thread && (q->live_threads != 0 || q->exit_owner)) /* H4-kglitch */
        continue;
      if (!q->is_thread && (q->phys_block_idx >= 0 || q->as))
        proc_release_mem_locked(q);
      proc_set_free_locked(q);
      pid = i;
      proc_alloc_leader_locked(&proc_table[i]);
    }
    if (pid >= 0)
      pid_cursor = pid;
    if (pid < 0) {
      spinlock_release_irqrestore(&proc_lock, p_flags);
      /* D5.6 slot forensics: how many slots are zombies (EXITED with a
         live parent: "UI process stopped reaping") vs all EXITED.  P8.2
         (famine): rate-limit to the first few events — unthrottled this
         line printed 138k times in a wedged soak and the console storm
         was itself the amplifier (it stalled the exits that free slots). */
      int exited = 0;
      int zombies = zombie_slots_count(&exited);
      static int slotflood_count;
      if (slotflood_count < 3) {
        slotflood_count++;
        /* GB-082: ONE uart_puts for the whole record.  Five separate calls let a
           peer CPU's output land between them and fuse two records on one line:
             [KERNEL] process_create: no free process slots! zombies=[LKSTEST] PASS fstat S_ISREG
           uart_puts holds uart_lock for the whole string, so build first, emit once. */
        char sb[64];
        int si = 0;
        const char *spre = "[KERNEL] process_create: no free process slots! zombies=";
        while (*spre && si < 52) sb[si++] = *spre++;
        int vals[2];
        vals[0] = zombies;
        vals[1] = exited;
        for (int k = 0; k < 2; k++) {
          char td[12];
          int ti = 0;
          int v = vals[k] < 0 ? -vals[k] : vals[k];
          if (vals[k] < 0 && si < 60) sb[si++] = '-';
          if (v == 0) td[ti++] = '0';
          while (v > 0 && ti < 11) { td[ti++] = (char)('0' + (v % 10)); v /= 10; }
          while (ti > 0 && si < 60) sb[si++] = td[--ti];
          if (k == 0) {
            const char *sep = " exited=";
            while (*sep && si < 60) sb[si++] = *sep++;
          }
        }
        sb[si++] = '\n';
        sb[si] = 0;
        uart_puts(sb);
      }
      return -1;
    }
  }

  // Allocate a physical block (v1) — a v2 process takes an address
  // space instead and never holds a 32 MiB block (design section 2.2).
  if (ver == AS_V1)
    block_idx = phys_block_alloc_locked();

  if (ver == AS_V1 && block_idx < 0) {
    proc_set_free_locked(&proc_table[pid]);
    uart_puts("[KERNEL] process_create: no free physical memory blocks!\n");
    /* Diagnostic: who is pinning the pool?  Rate-limited to the first few
       exhaustion events so a sustained leak does not flood the console. */
    static int dump_count = 0;
    if (dump_count < 3) {
      dump_count++;
      int used = frame_blocks_used_count();
      int zexited = 0;
      int zzombies = zombie_slots_count(&zexited);
      uart_puts("[BLOCKS] used=");
      print_int(used);
      uart_puts("/");
      print_int(frame_block_count());
      uart_puts(" zmb=");
      print_int(zzombies);
      uart_puts(" exd=");
      print_int(zexited);
      uart_puts(" holders:");
      for (int i = 1; i < MAX_PROCESSES; i++) {
        struct process *h = &proc_table[i];
        if (h->state == PROC_STATE_FREE && h->phys_block_idx < 0) continue;
        uart_puts(" pid=");
        print_int(i);
        uart_puts(" st=");
        print_int((int)h->state);
        uart_puts(" par=");
        print_int(h->parent_pid);
        uart_puts(" blk=");
        print_int(h->phys_block_idx);
        uart_puts(" run=");
        print_int(process_still_running(i));
        uart_puts(" nm=");
        uart_puts(h->name[0] ? h->name : "?");
      }
      uart_puts("\n");
    }
    spinlock_release_irqrestore(&proc_lock, p_flags);
    return -1;
  }

  struct process *p = &proc_table[pid];
  p->phys_block_idx = block_idx;
  p->user_phys_base = (block_idx >= 0) ? frame_block_base_phys(block_idx) : 0;
  spinlock_release_irqrestore(&proc_lock, p_flags);

  if (trace) {
    uart_puts("Inside process_create: lock released. pid=");
    print_int(pid);
    uart_puts(" block_idx=");
    print_int(block_idx);
    uart_puts("\n");
  }

  p->parent_pid = -1;
  p->is_kernel_process = 0;
  for (int i = 0; i < 32; i++) {
    p->name[i] = 0;
  }
  for (int i = 0; i < 256; i++) {
    p->args[i] = 0;
  }
  p->eargc = 0;
  p->eargv[0] = 0;
  p->cwd[0] = '/';
  p->cwd[1] = '\0';
  p->exe_path[0] = '\0';
  vdisp_pcb_init(p); /* icewm.md §9: no virtual display */
  p->num_open_fds = 0;
  p->wake_ms = 0;
  p->spawn_retval = -1;
  /* P1 (design section 1): a fresh process is its own group's only member. */
  p->tgid = pid;
  p->is_thread = 0;
  /* P1 (found by linux_probe_lowva): abi_flags is per-slot state that was
     never reset, so a new process inherited whatever the slot's previous
     owner was; the loader (compat track) and fork set it explicitly. */
  p->abi_flags = 0;
  p->oom_score_adj = 0;
  p->oom_killed = 0;
  p->is_subreaper = 0;
  p->pdeathsig = 0;
  p->pdeathsig_uid = 0;
  p->pdeathsig_gid = 0;
  p->live_threads = 1;
  p->tls_base = 0;
  p->gs_base = 0;
  p->ia32_tls_desc[0] = 0;
  p->ia32_tls_desc[1] = 0;
  p->ia32_tls_desc[2] = 0;
  p->ia32_tls_base[0] = 0;
  p->ia32_tls_base[1] = 0;
  p->ia32_tls_base[2] = 0;
  p->ia32_gs = 0;
  p->ia32_fs = 0;
  p->ia32_gs_base = 0;
  p->ia32_brk_base = 0;
  p->futex_uaddr = 0;
  p->clear_child_tid = 0;
  p->teardown_done = 0;
  p->thread_ret = 0;
  p->as = 0;
  p->cpu_affinity = ~0ULL;
  p->nice = 0;
  p->sched_prio = sched_nice_to_prio(0);
  p->rq_cpu = -1;
  p->last_cpu = -1;
  p->rq_prev = -1;
  p->rq_next = -1;
  p->enqueued_epoch = 0;
  {
    /* C1-thr: no compat futex/robust state survives from the slot's last
       occupant (linux_compat_thr_slot_reset). */
    extern void linux_compat_thr_slot_reset(struct process *)
        __attribute__((weak));
    if (linux_compat_thr_slot_reset)
      linux_compat_thr_slot_reset(p);
    /* H4-kglitch round 2: nor its signal mask, altstack or SA_* flags */
    extern void linux_compat_sig_slot_reset(struct process *)
        __attribute__((weak));
    if (linux_compat_sig_slot_reset)
      linux_compat_sig_slot_reset(p);
    extern void linux_compat_ia32_sig_clear(struct process *)
        __attribute__((weak));
    if (linux_compat_ia32_sig_clear)
      linux_compat_ia32_sig_clear(p);
  }
  p->vfork_own_as = 0; /* C1-thr: no borrowed AS, no vfork link */
  p->vfork_parent = 0;
  p->vfork_child = 0;
  p->vfork_ret = 0;
  p->sys_entry_pc = 0;
  p->poll_waiting = 0; /* C1-k4 */
  p->pw_pipe = 0;
  p->pw_key = 0;
  p->pw_total = 0;
  p->pw_done = 0;
  p->fault_si_set = 0;
  p->exit_owner = 0; /* C1-k4 */
  p->sig_park_kind = 0; /* C1-thr: a recycled slot's park state never leaks */
  p->sig_park_nr = 0;
  fd_cloexec_reset(p->fd_cloexec);
  p->echild_logged = 0; /* fresh PCB: the ECHILD diagnostic speaks once */
  /* P5 (D7/D3.1): fresh signal/env state — a recycled slot must never
     leak the previous occupant's dispositions, pending bits or env. */
  p->env[0] = '\0';
  p->envc = 0;
  p->sig_pending = 0;
  p->sig_pending_dir = 0;
  p->sig_restorer = 0;
  p->sig_in_handler = 0;
  p->sig_frame = 0;
  for (int i = 0; i < HO_SIG_MAX; i++) {
    p->sig_handler[i] = 0;
  }
  p->heap_brk = (ver == AS_V2) ? USER_HEAP_BASE_V2 : USER_HEAP_BASE;
  p->anon_map_count = 0;
  for (int i = 0; i < USER_ANON_MAX_REGS; i++) {
    p->anon_maps[i].addr = 0;
    p->anon_maps[i].len = 0;
  }
  for (int i = 0; i < MAX_OPEN_FDS; i++) {
    p->open_fds[i] = -1;
  }
  process_k5_reset(p); /* C1-k5: default RLIMIT_NOFILE, zero rusage */
  acct_slot_reset(pid);

  /* P2.2 (S2): v2 processes demand-commit (S3) and never touch a block;
     the eager 1 MiB + 256 KiB zeroing is the v1 contract only. */
  if (ver == AS_V1) {
    if (trace) {
      uart_puts("Inside process_create: clearing memory at ");
      uart_print_hex(p->user_phys_base);
      uart_puts("\n");
    }
    kmemset(phys_to_virt(p->user_phys_base), 0, USER_INITIAL_CLEAR_SIZE);
    kmemset(phys_to_virt(p->user_phys_base + USER_REGION_SIZE - USER_STACK_CLEAR_SIZE), 0, USER_STACK_CLEAR_SIZE);
    if (trace)
      uart_puts("Inside process_create: kmemset done.\n");
  }

#ifdef KERNEL_MODE_TEST
  /* GB-071 (family-B bootstrap): a fresh create shall start with rdi=0 (context[5]
     is zeroed next), so a non-zero high-band value HERE means this slot arrived with
     a stale kernel/stack-band context[5] that the next statement wipes — that
     arrival is the unnamed bootstrap.  One kline write. */
  if (p->context[5] >= 0x70000000ULL) {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[GB071-CREATE] pid=");
    kl_i(&kl, pid);
    kl_s(&kl, " ctx5=");
    kl_hex(&kl, p->context[5]);
    kl_s(&kl, "\n");
    kl_emit(&kl);
  }
#endif
  for (int i = 0; i < 36; i++) {
    p->context[i] = 0;
  }
#ifdef __x86_64__
  /* F1.5: fresh FPU image (zeroed + architectural defaults).  A PCB slot
     reused from a dead process must not leak its x87/SSE state into the new
     one, and the first SSE op must not fault: an all-zero MXCSR has every
     SIMD exception unmasked (#XM on the first inexact result). */
  arch_fpu_reset(p);
#else
  /* F1.5 (FPU): a fresh process starts with a zeroed FPSIMD file.  The
     slot can be a reuse of an exited process whose saved FP state must
     not leak into the new one — the first resume restores BEFORE any
     save has run for the new process, so zeroing here is what "fresh
     registers, default FPCR/FPSR" means. */
  for (int i = 0; i < 66; i++) {
    p->fpu_state[i] = 0;
  }
#endif

  /* P2.2 (S2): give the v2 slot its address space (root + region array).
     Failure frees the slot; the caller (loader v2) treats it as OOM. */
  if (ver == AS_V2) {
    struct addr_space *as = vm_as_create((uint64_t)pid);
    if (!as) {
      gb217_noas++;
      uint64_t f2 = spinlock_acquire_irqsave(&proc_lock);
      proc_set_free_locked(p);
      spinlock_release_irqrestore(&proc_lock, f2);
      uart_puts("[KERNEL] process_create_v2: no address space!\n");
      return -1;
    }
    p->as = as;
  }

  return pid;
}

int process_create(void) { return process_create_internal_ver(AS_V1); }
int process_create_nowait(void) { return process_create_internal_ver(AS_V1); }

/* P2.2 (S2): the v2 variant (loader v2 / MMTEST opt-in). */
int process_create_v2(void) { return process_create_internal_ver(AS_V2); }

/**
 * Creates a new kernel thread.
 * The thread will run in EL1t and use its dynamically allocated user memory as its stack.
 */
static int process_create_kernel_internal(void (*entry)(void*), void *arg,
                                          const char *name) {
  int pid = process_create();
  if (pid < 0) return -1;

  struct process *p = &proc_table[pid];
  p->is_kernel_process = 1;
  {
    const char *kn = (name && name[0]) ? name : "[kernel]";
    const char *kp = "[kernel]";
    int ki = 0;
    for (; kn[ki] && ki < 31; ki++)
      p->name[ki] = kn[ki];
    p->name[ki] = '\0';
    int pi = 0;
    for (; kp[pi] && pi < 31; pi++)
      p->exe_path[pi] = kp[pi];
    p->exe_path[pi] = '\0';
  }
  p->live_threads = 0; /* P1: kernel tasks have no group ("0 elsewhere") */
  p->nice = -15;
  p->sched_prio = sched_nice_to_prio(p->nice);

  // Set up EL1t execution context
  p->context[31] = (uint64_t)entry;        // ELR (entry point)
  /* The task's own stack: SP_EL0 for the ARM EL1t kernel tasks, and on
     x86_64 the stack every kernel task must run on -- a kernel task
     parked on the shared per-CPU kernel stack has its live frames
     overwritten by the next context descending that stack (and by
     enter_user_space's frame copies), which resumes it on a clobbered
     return chain.  Keep one page of headroom below the region end: a
     stack top exactly at user_phys_base + USER_REGION_SIZE leaves no
     slack, so any frame that reaches just past the top lands outside
     RAM on the last block (watched: enter_user_space's frame copy
     faulting at FAR=0xC0000030 with a block-31 thread).  The physical
     address is directly usable from the kernel: PD0/PD2..PD7
     identity-map all RAM at supervisor level (and the block is also
     mapped at USER_VIRT_BASE while the task is current). */
  /* P1 (S5): through the direct map.  The kernel task's stack must be
     reachable in EVERY root: an interrupt taken in the task pushes onto it,
     and schedule() can load a v2 root (no identity map) before it leaves
     that stack -- measured as a silent triple-fault reboot loop. */
  p->context[33] = phys_to_kva(p->user_phys_base + USER_REGION_SIZE - 0x1000);
  p->context[30] = p->context[33]; /* M6/L36: frame lr == resumed SP */
#ifdef __x86_64__
  p->context[32] = 0x202;                  // RFLAGS = IF (0x200) | Reserved (0x02)
  p->context[5] = (uint64_t)arg;           // rdi = first argument on x86_64
#else
  p->context[32] = 0x04;                   // SPSR = EL1t (Execution Level 1, use SP_EL0)
  p->context[0] = (uint64_t)arg;           // x0 = first argument on ARM64
#endif
  proc_mark_ready(p);
  /* L52: a fresh process must not wait for the 100 Hz tick to get a CPU. */
  sched_wake_idle_cpu();

  return pid;
}

int process_create_kernel(void (*entry)(void*), void *arg) {
  return process_create_kernel_internal(entry, arg, 0);
}

/* Alias kept for syscall-context callers (see process_create). */
int process_create_kernel_nowait(void (*entry)(void*), void *arg) {
  return process_create_kernel_internal(entry, arg, 0);
}

int process_create_kernel_named(void (*entry)(void*), void *arg,
                                const char *name) {
  return process_create_kernel_internal(entry, arg, name);
}

int process_create_kernel_nowait_named(void (*entry)(void*), void *arg,
                                       const char *name) {
  return process_create_kernel_internal(entry, arg, name);
}

void save_context(struct process *p, struct trap_frame *tf) {
  for (int i = 0; i < 30; i++) {
    p->context[i] = tf->regs[i];
  }
  p->context[30] = tf->lr;
  p->context[31] = tf->elr;
  p->context[32] = tf->spsr;
#ifdef __x86_64__
  /* In IA-32e mode an interrupt always pushes SS:RSP, even with no
     privilege change (Intel SDM 5.14.3), so the frame carries an
     RSP-at-interrupt field: [tf+304], the same field the wrapper stores
     the user RSP from and the resume tail reloads the park into.  Resume
     a kernel task at the RSP the hardware saved there -- measured
     against the QEMU -d int delivery log, [tf+304] matched the true
     interrupted RSP in every observed trap, while the old "frame ends
     at tf+320" arithmetic came out 8 low for some traps (the task
     resumed eight bytes low; its next `ret` popped live stack data and
     it executed .bss garbage). */
  if ((tf->cs & 3) == 0) {
    /* Preempted in KERNEL mode (any process — a user process inside a
       blocking syscall's busy-wait traps with CS=0x08 too): the resume
       stack is the interrupted KERNEL stack, [tf+304], the field the
       wrapper stores the RSP-at-interrupt into and the resume tail
       reloads the park from.  Measured against the QEMU -d int delivery
       log, [tf+304] matched the true interrupted RSP in every observed
       trap, while the old "frame ends at tf+320" arithmetic came out
       8 low for some traps (the task resumed eight bytes low; its next
       `ret` popped live stack data and it executed .bss garbage). */
    p->context[33] = ((uint64_t *)tf)[38];
  } else {
    /* Frame-carried user RSP.  The x64 trap wrapper stores the user RSP
       into tf->lr for BOTH user-mode and kernel-mode entries (a timer
       interrupt inside a syscall inherits the live gs:[24]), so a save
       that happens inside a restarted/blocking syscall carries the
       process's OWN RSP — unlike arch_get_user_sp(), which reads the
       per-CPU user_sp[] slot that a concurrent switch on this CPU may
       have overwritten.  This is what makes -2 syscall restarts survive
       a process switch (context[30] already rides tf->lr too). */
    p->context[33] = tf->lr;
  }
  /* Carry the interrupt selectors through the switch.  A USER process
     preempted while its syscall sits in a kernel-mode busy-wait (e.g.
     virtio_blk's safe_wfi() hlt loop) traps with CS=0x08, and resuming
     it with the user selectors stamps a kernel RIP with CS=0x1B — a
     user-mode iretq into kernel text that triple-faults the CPU
     (observed: user #PF at safe_wfi()+6 -> kernel #GP -> #DF -> reset).
     Resuming with the SAVED selectors (0x08) lets the interrupted
     kernel-mode code finish; the process's own trap exit then iretq's
     back to user normally.  Fresh contexts are zeroed, so 0 there means
     'classify by is_kernel_process'. */
  p->context[34] = tf->cs;
  p->context[35] = tf->ss;
#else
  p->context[33] = arch_get_user_sp();
#endif
#ifdef __x86_64__
  /* F1.5: mover of the process's x87+SSE file.  FXSAVE64 the LIVE registers
     into p's 512-byte image.  The kernel is compiled -mno-sse/-mno-x87 and
     never executes FP, so the register file still holds exactly the state
     the preempted process had.  For process_fork()'s save_context(child, tf)
     this is also what gives the child the parent's FP context (the parent is
     executing here, so its live registers ARE the inherited state). */
  arch_fpu_save(p);
#else
  /* F1.5 (FPU): the process's FPSIMD register file follows it across the
     switch.  Called with the process's FP state still live in the
     hardware register file — kernel C is compiled -mgeneral-regs-only,
     so nothing between the trap and this save has touched q0-q31 (a
     user process preempted inside a syscall is safe for the same reason:
     the kernel handlers never modify FP state).  fpu_save lives in the
     one deliberately SIMD-capable TU, src/kernel/arch/arm/fpu.s. */
  fpu_save(p->fpu_state);
#endif
  /* P1 (design section 4): on x86_64, IA32_FS_BASE is only writable via
     arch_prctl/process_set_tls so p->tls_base is already authoritative (do not
     read the live MSR there).  On AArch64, however, EL0 Linux glibc writes
     TPIDR_EL0 directly via `msr tpidr_el0, xN` with no syscall (verified in
     ld-linux-aarch64.so.1); capture it when saving the currently executing EL0
     thread so glibc TLS survives context switches and fork(). */
#ifndef __x86_64__
  if (p && !p->is_kernel_process && p == current_process() &&
      (tf->spsr & 0xFULL) == 0) {
    p->tls_base = tls_read_live();
  }
#endif
}

/* M6/L37: how far below the interrupted RSP the user-mode resume scratch
 * window sits.  The psABI reserves [rsp-128, rsp) for a leaf function's live
 * data, so a window that reaches above rsp-128 corrupts it.  This constant is
 * the single source of truth for the [RESUME-RZ] row; the asm below uses
 * `lea rdi, [r13 - 448]` == target_sp - (PROCESS_RESUME_RZ_SKIP + 320). */
#define PROCESS_RESUME_RZ_SKIP 128ULL

/* The last user-mode resumes: (pid, target_sp, frame RSP, uptime).  A fault
 * dump asks this ring whether the faulting thread had just been resumed at
 * (about) its faulting SP -- which is the fingerprint of the resume window
 * having overwritten the qwords at [rsp-0x50 .. rsp-0x140] with the trap
 * frame (tf->lr lands exactly at rsp-0x50). */
#define RESUME_RING 256
static struct {
  int pid;
  uint64_t target_sp;
  uint64_t frame_lr;
  uint64_t ms;
} g_rring[RESUME_RING];
static volatile unsigned g_rring_pos;

void resume_ring_note(int pid, uint64_t target_sp, uint64_t frame_lr) {
  unsigned i = __sync_fetch_and_add(&g_rring_pos, 1) % RESUME_RING;
  g_rring[i].pid = pid;
  g_rring[i].target_sp = target_sp;
  g_rring[i].frame_lr = frame_lr;
  g_rring[i].ms = (uint64_t)timer_get_ms();
}

/* 1 when `sp` is within 0x400 of a recorded resume of `pid` (the frame is
 * still on that stack), 0 otherwise; *dist is the absolute difference and
 * *ms the age of the winning row. */
int resume_ring_probe(int pid, uint64_t sp, uint64_t *dist, uint64_t *ms) {
  int hit = 0;
  uint64_t best = ~(uint64_t)0, best_ms = 0;
  uint64_t now = (uint64_t)timer_get_ms();
  for (unsigned k = 0; k < RESUME_RING; k++) {
    unsigned i = (g_rring_pos + RESUME_RING - 1 - k) % RESUME_RING;
    if (g_rring[i].pid != pid || g_rring[i].target_sp == 0)
      continue;
    uint64_t d = (sp > g_rring[i].target_sp) ? sp - g_rring[i].target_sp
                                            : g_rring[i].target_sp - sp;
    if (d <= 0x400 && d < best) {
      best = d;
      best_ms = now - g_rring[i].ms;
      hit = 1;
    }
  }
  *dist = hit ? best : 0;
  *ms = hit ? best_ms : 0;
  return hit;
}

void wd_dump_proc_table(void) {
  extern void panic_puts2(const char *s);
  extern void panic_print_hex2(uint64_t v);
  extern void print_int_raw2(int val);
  /* C1-k6 (docs/cp-k6.md §10): NO proc_lock.  This dump prints the whole
     table to COM2 one outb at a time; under proc_lock that held every other
     CPU spinning for the length of the dump, every watchdog cooldown, in
     the middle of a game (C9's P9 profile: wd_dump_proc_table under
     spin_acquire_raw).  A stall dump is a diagnostic: racy reads are fine,
     and it must not need the lock a stall may be holding. */
  extern int cpu_current_pids[MAX_CPUS];
  panic_puts2("   claim:");
  for (int c = 0; c < MAX_CPUS; c++) {
    panic_puts2(" c");
    print_int_raw2(c);
    panic_puts2("=");
    print_int_raw2(cpu_current_pids[c]);
  }
  panic_puts2("\n");
  for (int i = 0; i < MAX_PROCESSES; i++) {
    if (proc_table[i].state == PROC_STATE_FREE)
      continue;
    panic_puts2("   p");
    print_int_raw2(i);
    panic_puts2(" st=");
    print_int_raw2(proc_table[i].state);
    panic_puts2(" w=");
    print_int_raw2((int)proc_table[i].wake_ms);
    if (proc_table[i].name[0]) {
      panic_puts2(" ");
      panic_puts2(proc_table[i].name);
    }
    /* For every process, show the first words of its loaded image so a
       'stuck at user entry' process can be checked against real code
       (zeros / 0x90 NOP sled / garbage => image never landed). */
    if (!proc_table[i].is_kernel_process && proc_table[i].user_phys_base) {
      uint64_t pb = proc_table[i].user_phys_base;
      panic_puts2(" img=");
      panic_print_hex2(*(volatile uint64_t *)phys_to_virt(pb));
      panic_puts2("/");
      panic_print_hex2(*(volatile uint64_t *)phys_to_virt(pb + 8));
    }
    panic_puts2("\n");
  }
}

static void restore_context(struct process *p, struct trap_frame *tf) {
  for (int i = 0; i < 30; i++) {
    tf->regs[i] = p->context[i];
  }
  tf->lr = p->context[30];
  tf->elr = p->context[31];
  tf->spsr = p->context[32];
  arch_set_user_sp(p->context[33]);
#ifdef __x86_64__
  if (p->context[34] != 0 && p->context[35] != 0) {
    /* Preempted with the selectors captured by save_context — the process
       resumes in whatever mode it was interrupted in (a user process
       preempted inside a kernel-mode busy-wait resumes as kernel, CS=0x08,
       and its own trap exit later returns it to user). */
    tf->cs = p->context[34];
    tf->ss = p->context[35];
  } else if (p->is_kernel_process) {
    tf->cs = 0x08;
    tf->ss = 0x10;
  } else {
    tf->cs = (p->abi_flags & PROC_FLAG_LINUX_IA32) ? X64_USER32_CS : 0x1B;
    tf->ss = 0x23;
  }
  // Ensure that user-space always has the Interrupt Flag (IF, 0x200) set in RFLAGS
  if (!p->is_kernel_process) {
    tf->spsr |= 0x200;
  }
  /* F1.5: load the target's x87+SSE registers from its FXSAVE64 image.  Every
     resume path goes through here (schedule() and start_scheduler()'s idle
     loop), and nothing between this point and the iretq executes FP, so the
     state reaches the process intact — including a process saved on another
     CPU (cross-CPU migration). */
  arch_fpu_restore(p);
#else
  /* F1.5 (FPU): load the process's FPSIMD register file (saved by
     save_context) before it resumes.  The remaining switch tail
     (proc_lock release, enter_user_space's frame copy) is kernel C/asm
     that never touches FP state, so what lands here is what executes
     when the process runs again. */
  fpu_restore(p->fpu_state);
#endif
  /* P1 (design section 4): install the target's TLS register.  Kernel tasks
     keep tls_base = 0. */
#ifdef __x86_64__
  {
    uint32_t cpu = get_cpuid();
    if (!p->is_kernel_process && (p->abi_flags & PROC_FLAG_LINUX_IA32)) {
      if (cpu < MAX_CPUS) {
        cpu_gdt[cpu][X64_TLS_GDT_BASE_IDX + 0] = p->ia32_tls_desc[0];
        cpu_gdt[cpu][X64_TLS_GDT_BASE_IDX + 1] = p->ia32_tls_desc[1];
        cpu_gdt[cpu][X64_TLS_GDT_BASE_IDX + 2] = p->ia32_tls_desc[2];
      }
      uint16_t ds_sel = X64_USER_DS;
      uint16_t fs_sel = p->ia32_fs;
      uint16_t gs_sel = p->ia32_gs;
      /* Validate %fs/%gs selectors before loading so a stale/null-GDT selector
       * never causes #GP in ring 0: only 0, 0x23, or present TLS slot 38..40. */
      if (fs_sel != 0 && fs_sel != X64_USER_DS) {
        uint16_t idx = fs_sel >> 3;
        if ((fs_sel & 3u) != 3u || idx < X64_TLS_GDT_BASE_IDX ||
            idx >= X64_TLS_GDT_BASE_IDX + 3 || cpu >= MAX_CPUS ||
            !(cpu_gdt[cpu][idx] & (1ULL << 47)))
          fs_sel = 0;
      }
      if (gs_sel != 0 && gs_sel != X64_USER_DS) {
        uint16_t idx = gs_sel >> 3;
        if ((gs_sel & 3u) != 3u || idx < X64_TLS_GDT_BASE_IDX ||
            idx >= X64_TLS_GDT_BASE_IDX + 3 || cpu >= MAX_CPUS ||
            !(cpu_gdt[cpu][idx] & (1ULL << 47)))
          gs_sel = 0;
      }
      __asm__ volatile("mov %0, %%ds; mov %0, %%es; mov %1, %%fs; mov %2, %%gs"
                       : : "r"(ds_sel), "r"(fs_sel), "r"(gs_sel));
      if (fs_sel == 0 && p->tls_base != 0)
        tls_write_live(p->tls_base);
      /* Writing %gs overwrote IA32_GS_BASE; restore both KERNEL_GS_BASE and
       * kernel IA32_GS_BASE = &cpu_locals[cpu] immediately while IF=0. */
      user_gs_write_live(p->ia32_gs_base);
      if (cpu < MAX_CPUS) {
        uint64_t kgs = (uint64_t)(uintptr_t)&cpu_locals[cpu];
        __asm__ volatile("wrmsr" : : "a"((uint32_t)kgs),
                         "d"((uint32_t)(kgs >> 32)), "c"(0xC0000101u));
      }
    } else {
      uint16_t zero_sel = 0;
      uint16_t uds_sel = X64_USER_DS;
      if (!p->is_kernel_process)
        __asm__ volatile("mov %0, %%ds; mov %0, %%es" : : "r"(uds_sel));
      __asm__ volatile("mov %0, %%fs; mov %0, %%gs" : : "r"(zero_sel));
      tls_write_live(p->tls_base);
      user_gs_write_live(p->gs_base);
      if (cpu < MAX_CPUS) {
        uint64_t kgs = (uint64_t)(uintptr_t)&cpu_locals[cpu];
        __asm__ volatile("wrmsr" : : "a"((uint32_t)kgs),
                         "d"((uint32_t)(kgs >> 32)), "c"(0xC0000101u));
      }
    }
  }
#else
  tls_write_live(p->tls_base);
#endif
}

/* C1-k6 (docs/cp-k6.md §1): high-resolution timeouts.
 *
 * Every park deadline is compared in microseconds (proc_deadline_us), and a
 * per-CPU one-shot timer (x86: the LAPIC timer in one-shot mode on its own
 * vector, HRT_VECTOR in trap.c; ARM: none, the tick alone) fires at the
 * nearest one, so a 1 ms sleep no longer waits for the next 10 ms tick.
 *
 * hrt_armed_us[c] is the time CPU c's one-shot will fire (0 = not armed).
 * The invariant, under proc_lock: every pending deadline D has some CPU c
 * with now < hrt_armed_us[c] <= D, or a fire in flight that rescans.  It
 * holds because (1) a CPU that parks a thread with deadline D arms itself
 * for D unless another CPU already covers D (hrt_cover_locked, from
 * schedule()), and (2) a CPU whose one-shot fires rescans every sleeper and
 * covers the nearest remaining deadline (sched_hrt_fire).  A deadline that
 * goes away (the thread was woken some other way) costs at most one empty
 * fire.  The 100 Hz tick still runs and still checks every sleeper, so a
 * CPU that sits with interrupts off past its one-shot only delays a wake to
 * the next tick, as before. */
static void resched_cpu(uint32_t c);
static int scheduler_started_peek(void);
/* C1-k7 (docs/cp-k7.md §3): the per-CPU words every trap or schedule()
   touches live in one cache-line-aligned record per CPU (struct
   sched_trap_pc, process.h): as [MAX_CPUS] arrays all eight CPUs wrote the
   same line on every syscall.  sched_tpc[c].kick_pending: see
   sched_wake_idle_cpu. */
struct sched_trap_pc sched_tpc[MAX_CPUS];
/* C1-k6 round 2 (docs/cp-k6.md §12): the sync wake.  A wake made inside a
 * user thread's syscall (a pipe or AF_UNIX write, an eventfd write, a futex
 * wake, a poll notify) does not IPI an idle CPU at once: it is parked here,
 * and either this CPU's next schedule() -- because the waker is about to
 * block, the ping-pong shape of every wineserver request and reply -- runs
 * the woken thread itself (no IPI, no HLT exit on another vCPU), or the
 * syscall's return to user sends the IPI (trap.c general_interrupt_handler).
 * Linux's WF_SYNC wakeups for pipes do the same.  One deferred wake per CPU;
 * a second one is sent at once. */
/* sched_tpc[c].defer_slot: +1; 0 = none */
/* When the syscall that deferred returns to user mode, the wake waits at
   most SCHED_SYNC_WINDOW_US more for this thread's next park (Wine's client
   writes its request and reads the reply in two syscalls); this CPU's
   one-shot is armed for the end of the window, and the fire sends it. */
#define SCHED_SYNC_WINDOW_US 30
/* sched_tpc[c].defer_until: 0 = still in the syscall; .trap_depth: trap.c
   nesting depth; .trap_sys: the outer trap is a syscall */
static uint64_t sched_sync_local, sched_sync_ipi;
static uint64_t hrt_armed_us[MAX_CPUS];
static int hrt_boost_idx[MAX_CPUS]; /* +1; 0 = none (written by the fire) */
static uint64_t hrt_fires, hrt_fires_empty, hrt_arms;

__attribute__((weak)) int hrt_arch_arm_us(uint64_t deadline_us, uint64_t now_us) {
  (void)deadline_us;
  (void)now_us;
  return 0; /* no one-shot on this arch: the tick alone */
}

/* Max one-shot span: longer deadlines are approached in 1 s steps (the
   fire rescans and re-covers), which keeps a LAPIC count well inside 32 bits. */
#define HRT_MAX_SPAN_US 1000000ULL

static void hrt_cover_locked(uint32_t cpu, uint64_t d, uint64_t now) {
  if (!d || d <= now || cpu >= MAX_CPUS) return;
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    uint64_t a = hrt_armed_us[c];
    if (a > now && a <= d) return; /* already covered */
  }
  uint64_t at = d;
  if (at - now > HRT_MAX_SPAN_US) at = now + HRT_MAX_SPAN_US;
  if (hrt_arch_arm_us(at, now)) {
    hrt_armed_us[cpu] = at;
    hrt_arms++;
  }
}

/* Expire every due sleeper.  Returns how many were made READY; *first gets
 * the first one's slot (or -1) and *next the nearest deadline still
 * pending (0 = none).  Caller holds proc_lock. */
/* C1-k6 (docs/cp-k6.md §10): the nearest sleeper deadline the last full
 * scan saw (0 = none), lowered by every park schedule() covers, and when
 * that scan ran.  schedule() skips the 512-slot scan until one of them says
 * it is due: a deadline has come, or 10 ms have passed (the old tick-rate
 * scan, kept as the backstop).  Under proc_lock. */
static uint64_t sleep_next_us, sleep_full_us, sleep_sweep_us;

/* C1-k6 round 2: the READY hint (process.h proc_mark_ready) and the last
   full pick scan, which also repairs the hint (a READY slot whose bit is
   clear: a transition that did not use proc_mark_ready). */
uint64_t sched_ready_hint[PROC_HINT_WORDS];
uint64_t sched_sleep_hint[PROC_HINT_WORDS];
uint64_t proc_live_mask[PROC_HINT_WORDS];
static uint64_t sched_hint_full_us;
/* Per-CPU adaptive idle-poll state (KVM haltpoll): when polling == 1, an idle
 * CPU is actively watching sched_ready_hint[] with IF=1 and picks up newly
 * READY threads in <1 us without needing an IPI or waking from HLT. */
static struct {
  volatile uint32_t polling;
} __attribute__((aligned(64))) sched_idle_poll[MAX_CPUS];
#ifdef __x86_64__
static volatile uint32_t sched_idle_poll_cnt = 0;
#endif

static inline void sched_idle_poll_clear(uint32_t cpu) {
  if (__atomic_exchange_n(&sched_idle_poll[cpu].polling, 0u, __ATOMIC_SEQ_CST)) {
#ifdef __x86_64__
    __atomic_sub_fetch(&sched_idle_poll_cnt, 1u, __ATOMIC_RELEASE);
#endif
  }
}

int sched_has_ready_hint(void) {
  if (__atomic_load_n(&sched_total_ready, __ATOMIC_RELAXED) > 0)
    return 1;
  for (int w = 0; w < PROC_HINT_WORDS; w++)
    if (__atomic_load_n(&sched_ready_hint[w], __ATOMIC_RELAXED))
      return 1;
  return 0;
}

int sched_has_idle_cpu(void) {
#ifdef __x86_64__
  uint32_t ncpu = smp_init_count();
  if (ncpu == 0 || ncpu > MAX_CPUS) ncpu = MAX_CPUS;
  for (uint32_t c = 0; c < ncpu; c++) {
    if (cpu_current_pids[c] < 0)
      return 1;
  }
#endif
  return 0;
}

static inline void hint_clear_locked(int idx) {
  __atomic_fetch_and(&sched_ready_hint[idx >> 6], ~(1ull << (idx & 63)),
                     __ATOMIC_SEQ_CST);
}

static inline int process_expire_slot_locked(int i, uint64_t current_us,
                                             int *first, uint64_t *nearest) {
  int st = proc_table[i].state;
  if (st != PROC_STATE_BLOCKED && st != PROC_STATE_FUTEX) return -1;
  uint64_t d = proc_deadline_us(&proc_table[i]);
  if (!d) return -1;
  if (current_us < d) {
    if (!*nearest || d < *nearest) *nearest = d;
    return 0; /* still sleeping */
  }
  if (st == PROC_STATE_BLOCKED) {
    proc_mark_ready(&proc_table[i]);
    proc_table[i].wake_ms = 0;
  } else {
    /* P1.2 (design section 5): FUTEX waiters time out here.  The resume
       value rides the parked context (context[0], the waitpid pattern):
       -ETIMEDOUT.  A wake/timeout race goes to whoever holds proc_lock
       first. */
    proc_table[i].context[0] = (uint64_t)(int64_t)-ETIMEDOUT;
    {
      /* A timeout is a wake too: without a row here, "parked and then
         nothing" cannot be distinguished from "parked, timed out, and the
         program chose to park again on the same word". */
      struct futex_ev ev = {0};
      ev.op = FTR_TIMEOUT;
      ev.pid = proc_table[i].pid;
      ev.as = (uint64_t)(uintptr_t)proc_table[i].as;
      ev.uaddr = proc_table[i].futex_uaddr;
      futex_trace_note(&ev);
    }
    proc_table[i].futex_uaddr = 0;
    proc_table[i].futex_phys = 0;
    proc_table[i].wake_ms = 0;
    {
      extern void linux_compat_futex_timeout_locked(int pid) __attribute__((weak));
      if (linux_compat_futex_timeout_locked)
        linux_compat_futex_timeout_locked(i);
    }
    proc_mark_ready(&proc_table[i]);
  }
  if (first && *first < 0) *first = i;
  return 1; /* expired and woken */
}

static int process_check_sleeping_us(uint64_t current_us, int *first,
                                     uint64_t *next) {
  int woke = 0;
  uint64_t nearest = 0;
  if (first) *first = -1;
  int full_sweep = (sleep_sweep_us == 0 || current_us < sleep_sweep_us ||
                    current_us - sleep_sweep_us >= 250000ULL);
  if (full_sweep) {
    sleep_sweep_us = current_us;
    for (int i = 0; i < MAX_PROCESSES; i++) {
      int r = process_expire_slot_locked(i, current_us, first, &nearest);
      uint64_t bit = 1ull << (i & 63);
      int w = i >> 6;
      if (r == 0) {
        if (!(__atomic_load_n(&sched_sleep_hint[w], __ATOMIC_RELAXED) & bit))
          __atomic_fetch_or(&sched_sleep_hint[w], bit, __ATOMIC_RELEASE);
      } else {
        if (r == 1) woke++;
        if (__atomic_load_n(&sched_sleep_hint[w], __ATOMIC_RELAXED) & bit)
          __atomic_fetch_and(&sched_sleep_hint[w], ~bit, __ATOMIC_RELEASE);
      }
    }
  } else {
    for (int w = 0; w < PROC_HINT_WORDS; w++) {
      uint64_t m = __atomic_load_n(&sched_sleep_hint[w], __ATOMIC_ACQUIRE);
      while (m) {
        int b = __builtin_ctzll(m);
        uint64_t bit = 1ull << b;
        m &= m - 1;
        int i = (w << 6) + b;
        if (i >= MAX_PROCESSES) continue;
        int r = process_expire_slot_locked(i, current_us, first, &nearest);
        if (r == 1) woke++;
        if (r != 0)
          __atomic_fetch_and(&sched_sleep_hint[w], ~bit, __ATOMIC_RELEASE);
      }
    }
  }
  if (next) *next = nearest;
  sleep_next_us = nearest;
  sleep_full_us = current_us;
  return woke;
}

static void process_check_sleeping(void) {
  (void)process_check_sleeping_us(timer_get_us(), 0, 0);
}

/* C1-k6: the one-shot fired on this CPU (trap.c, interrupts off).  Expires
 * the due sleepers, covers the nearest remaining deadline, and remembers the
 * first woken slot so this CPU's next pick starts there (a sleeper whose
 * deadline the hardware timer met is run first, as Linux's wakeup preemption
 * would).  Returns the number woken. */
int sched_hrt_fire(void) {
  uint32_t cpu = get_cpuid();
  if (cpu >= MAX_CPUS || !scheduler_started_peek()) return 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  hrt_armed_us[cpu] = 0;
  uint64_t now = timer_get_us();
  int first = -1;
  uint64_t next = 0;
  int woke = 0;
  if ((sleep_next_us && now >= sleep_next_us) ||
      now - sleep_full_us >= 10000 || now < sleep_full_us) {
    woke = process_check_sleeping_us(now, &first, &next);
  } else {
    next = sleep_next_us;
  }
  {
    /* The Linux timer table (itimer, POSIX timers, timerfd) shares the
       one-shots; trap.c runs its tick after this returns. */
    extern uint64_t linux_compat_timer_next_us(void) __attribute__((weak));
    uint64_t tn = linux_compat_timer_next_us ? linux_compat_timer_next_us() : 0;
    if (tn > now && (!next || tn < next)) next = tn;
  }
  hrt_fires++;
  if (!woke) hrt_fires_empty++;
  if (first >= 0) hrt_boost_idx[cpu] = first + 1;
  if (next) hrt_cover_locked(cpu, next, timer_get_us());
  {
    /* C1-k6 round 2: keep a pending sync-wake window's end armed. */
    uint64_t until = sched_tpc[cpu].defer_until, tn = timer_get_us();
    if (sched_tpc[cpu].defer_slot && until > tn &&
        (hrt_armed_us[cpu] == 0 || hrt_armed_us[cpu] > until) &&
        hrt_arch_arm_us(until, tn))
      hrt_armed_us[cpu] = until;
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return woke;
}

static void sched_kick_cpu(uint32_t c);

/* C1-k6 round 2: wake slot `idx` (already READY) the sync way, see above. */
void sched_wake_sync(int idx) {
  uint32_t cpu = get_cpuid();
  if (idx >= 0 && idx < MAX_PROCESSES && cpu < MAX_CPUS) {
    /* If sched_enqueue_ready() already placed idx on a remote (e.g. idle) CPU,
     * wake that CPU directly instead of arming a redundant 30us LAPIC timer on self. */
    int8_t trq = __atomic_load_n(&proc_table[idx].rq_cpu, __ATOMIC_ACQUIRE);
    if (trq >= 0 && trq < MAX_CPUS && (uint32_t)trq != cpu) {
      if (__atomic_load_n(&cpu_current_pids[trq], __ATOMIC_SEQ_CST) < 0)
        sched_kick_cpu((uint32_t)trq);
      return;
    }
    if (sched_tpc[cpu].trap_depth == 1 && sched_tpc[cpu].trap_sys &&
        (__atomic_load_n(&proc_table[idx].cpu_affinity, __ATOMIC_RELAXED) & (1ULL << cpu)) &&
        __atomic_load_n(&sched_tpc[cpu].defer_slot, __ATOMIC_RELAXED) == 0) {
      struct process *c = current_process();
      if (c && !c->is_kernel_process) {
        sched_tpc[cpu].defer_until = 0;
        __atomic_store_n(&sched_tpc[cpu].defer_slot, idx + 1, __ATOMIC_RELAXED);
        return;
      }
    }
  }
  sched_wake_idle_cpu();
}

/* C1-k6 round 2: a return to user mode (or a one-shot fire, `fire`=1)
   with a deferred wake.  The first return opens the window and arms the
   one-shot for its end; a later one, or the fire, past the end sends the
   IPI.  `now_ipi` sends it at once (the idle loop: nobody here will park). */
void sched_sync_flush_ex(int now_ipi) {
  uint32_t cpu = get_cpuid();
  if (cpu >= MAX_CPUS || !__atomic_load_n(&sched_tpc[cpu].defer_slot, __ATOMIC_RELAXED))
    return;
  uint64_t now = timer_get_us();
  if (!now_ipi) {
    uint64_t until = sched_tpc[cpu].defer_until;
    if (until == 0) {
      until = now + SCHED_SYNC_WINDOW_US;
      sched_tpc[cpu].defer_until = until;
      /* Lowering this CPU's own armed time without proc_lock keeps the
         coverage invariant (an earlier fire only rescans). */
      uint64_t a = hrt_armed_us[cpu];
      if ((a == 0 || a <= now || a > until) && hrt_arch_arm_us(until, now))
        hrt_armed_us[cpu] = until;
      return;
    }
    if (now < until)
      return;
  }
  if (__atomic_exchange_n(&sched_tpc[cpu].defer_slot, 0, __ATOMIC_RELAXED)) {
    sched_sync_ipi++;
    sched_wake_idle_cpu();
  }
}
void sched_sync_flush(void) { sched_sync_flush_ex(0); }

void sched_sync_stats(uint64_t *local, uint64_t *ipi) {
  if (local) *local = sched_sync_local;
  if (ipi) *ipi = sched_sync_ipi;
}

/* C1-k6: cover a deadline that is not a park (an armed Linux timer). */
void sched_hrt_cover_ext(uint64_t deadline_us) {
  uint32_t cpu = get_cpuid();
  if (cpu >= MAX_CPUS || !deadline_us) return;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  hrt_cover_locked(cpu, deadline_us, timer_get_us());
  spinlock_release_irqrestore(&proc_lock, flags);
}

/* C1-k6 (docs/cp-k6.md §14, C3-fat's P9-8): a bounded halt.
 *
 * A kernel wait that halts in safe_wfi() (blk_token_acquire, the virtio /
 * NVMe polls, net) has been relying on the next interrupt to look again, and
 * an AP's only periodic interrupt is CPU 0's broadcast 0x81.  CPU 0 inside a
 * syscall runs with IF=0 (SFMASK), so a CPU 0 that spins there -- on a ylock
 * this halted CPU holds -- stops the tick for every AP, and the holder never
 * wakes to see its token: P9-8.  So a halt on behalf of a task (this CPU
 * claims a slot) first makes sure this CPU's own one-shot fires within
 * SCHED_WFI_BOUND_US; the idle loop (no claim) is left alone, it is woken by
 * the IPIs that hand it work.  Called by safe_wfi() with IF=0, just before
 * its `sti; hlt`.  An earlier armed deadline is kept; a later one is pulled
 * in, and the fire re-covers it (sched_hrt_fire rescans).  hrt_armed_us is
 * this CPU's own entry, and this CPU cannot hold proc_lock while it halts. */
#define SCHED_WFI_BOUND_US 1000ULL
static uint64_t hrt_wfi_arms;
void sched_wfi_bound(void) {
  if (!scheduler_started_peek()) return;
  uint32_t cpu = get_cpuid();
  if (cpu >= MAX_CPUS || cpu_current_pids[cpu] < 0) return;
  uint64_t now = timer_get_us();
  uint64_t a = hrt_armed_us[cpu];
  if (a > now && a <= now + SCHED_WFI_BOUND_US) return;
  if (hrt_arch_arm_us(now + SCHED_WFI_BOUND_US, now)) {
    hrt_armed_us[cpu] = now + SCHED_WFI_BOUND_US;
    hrt_wfi_arms++;
  }
}

#if defined(KERNEL_MODE_TEST) && defined(__x86_64__)
/* C1-k6: the wfibound probe's kernel half (test kernels only; private
 * syscall 0x4845 in linux_compat.c, src/user/linux_probe_wfibound.c).
 *   op 1: `a` halts in safe_wfi() from this syscall; returns the longest, us.
 *   op 2: the P9-8 waiter -- announce, then halt until op 3's flag is set (no
 *         wakeup is sent), at most 1 s; returns this CPU + 1 in the high
 *         half and the us it took after the flag in the low half (-ETIMEDOUT
 *         if never seen).
 *   op 3: the P9-8 spinner -- on CPU 0 only (else -EAGAIN), and only while
 *         op 2 waits on another CPU: IF=0, set the flag, spin (as CPU 0 does
 *         on a ylock inside a syscall: no tick for anyone) until op 2 saw
 *         it or 500 ms; returns the us it spun.
 *   op 4: hrt_wfi_arms. */
static volatile int wfib_waiting, wfib_flag, wfib_seen, wfib_cpu;
static volatile uint64_t wfib_flag_us;
int64_t sched_wfi_test_op(int op, int64_t a) {
  extern void safe_wfi(void);
  switch (op) {
  case 1: {
    uint64_t worst = 0;
    int n = (a < 1) ? 1 : (a > 2000 ? 2000 : (int)a);
    for (int i = 0; i < n; i++) {
      uint64_t t0 = timer_get_us();
      safe_wfi();
      uint64_t dt = timer_get_us() - t0;
      if (dt > worst) worst = dt;
    }
    return (int64_t)worst;
  }
  case 2: {
    wfib_flag = 0;
    wfib_seen = 0;
    wfib_cpu = (int)get_cpuid();
    __atomic_store_n(&wfib_waiting, 1, __ATOMIC_SEQ_CST);
    uint64_t t_end = timer_get_us() + 1000000;
    while (!__atomic_load_n(&wfib_flag, __ATOMIC_SEQ_CST) && timer_get_us() < t_end)
      safe_wfi();
    uint64_t now = timer_get_us();
    int saw = __atomic_load_n(&wfib_flag, __ATOMIC_SEQ_CST);
    __atomic_store_n(&wfib_seen, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&wfib_waiting, 0, __ATOMIC_SEQ_CST);
    if (!saw) return -ETIMEDOUT;
    return ((int64_t)(wfib_cpu + 1) << 32) | (int64_t)(uint32_t)(now - wfib_flag_us);
  }
  case 3: {
    if (get_cpuid() != 0) return -EAGAIN;
    if (!__atomic_load_n(&wfib_waiting, __ATOMIC_SEQ_CST) || wfib_cpu == 0) return -EAGAIN;
    __asm__ volatile("cli" ::: "memory");
    uint64_t t0 = timer_get_us();
    wfib_flag_us = t0;
    __atomic_store_n(&wfib_flag, 1, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&wfib_seen, __ATOMIC_SEQ_CST) && timer_get_us() - t0 < 500000)
      __asm__ volatile("pause" ::: "memory");
    uint64_t dt = timer_get_us() - t0;
    return (int64_t)dt; /* IF stays 0: the syscall exit restores the user's */
  }
  case 4: return (int64_t)hrt_wfi_arms;
  default: return -EINVAL;
  }
}
#endif

/* C1-k6: send the reschedule IPI to up to n idle CPUs other than this one.
 * Returns how many were poked. */
int sched_kick_idle_cpus(int n) {
#ifdef __x86_64__
  int kicked = 0;
  uint32_t self = get_cpuid();
  uint32_t ncpu = smp_init_count();
  if (ncpu == 0 || ncpu > MAX_CPUS) ncpu = MAX_CPUS;
  for (uint32_t k = 1; k < ncpu && kicked < n; k++) {
    uint32_t c = (self + k) % ncpu;
    if (current_pid_of_cpu(c) < 0) {
      /* Dekker partner to start_scheduler() haltpoll: proc_mark_ready()
       * already published sched_ready_hint with SEQ_CST, so a CPU with
       * polling == 1 will observe it without needing an IPI. */
      if (__atomic_load_n(&sched_idle_poll[c].polling, __ATOMIC_SEQ_CST)) {
        kicked++;
        continue;
      }
      if (__atomic_exchange_n(&sched_tpc[c].kick_pending, 1, __ATOMIC_SEQ_CST))
        continue; /* that idle CPU is already on its way into schedule() */
      resched_cpu(c);
      kicked++;
    }
  }
  return kicked;
#else
  (void)n;
  return 0;
#endif
}

void sched_hrt_stats(uint64_t *fires, uint64_t *empty, uint64_t *arms) {
  if (fires) *fires = hrt_fires;
  if (empty) *empty = hrt_fires_empty;
  if (arms) *arms = hrt_arms;
}

volatile int scheduler_started = 0;
static int scheduler_started_peek(void) { return scheduler_started; }

/**
 * The core scheduler. Implements round-robin scheduling across all CPUs.
 * Saves the current process context, finds the next READY process, and restores
 * its context. If no processes are ready, waits for an interrupt (WFI).
 */
/* GB-057: defined below the idle loop; declared here because the switch paths
   above call them.  See resume_target_unmapped() for what they report. */
/* C1-k5 (docs/cp-k5.md §4): CPU accounting at the switch points.  The slice
 * that a CPU's current thread has run since it was switched in is charged
 * when schedule() is entered for it; the switch-in stamps the next slice.
 * timer_get_us is one rdtsc and a divide, under proc_lock, which schedule()
 * holds here anyway.  nvcsw/nivcsw count only real switches away (Linux:
 * prev != next), so a sched_yield with nothing else runnable changes
 * neither -- the property Wine's NtYieldExecution tests. */
static uint64_t ru_slice_t0[MAX_CPUS];
static void ru_charge_locked(struct process *cur, uint32_t cpu) {
  uint64_t now = timer_get_us();
  uint64_t t0 = ru_slice_t0[cpu];
  ru_slice_t0[cpu] = now;
  if (!t0 || now <= t0) return;
  uint64_t d = now - t0;
  cur->ru_run_us += d;
  /* C1-k6: the slice's kernel time -- trap round trips already closed
     (ru_ksl_us) plus the one still open (a thread parking or preempted in
     the kernel), which restarts at now if the thread keeps the CPU. */
  uint64_t sys = cur->ru_ksl_us;
  if (cur->ru_kin_us) {
    if (now > cur->ru_kin_us) sys += now - cur->ru_kin_us;
    cur->ru_kin_us = now;
  }
  cur->ru_ksl_us = 0;
  if (sys > d) sys = d;
  cur->ru_sys_us += sys;
  struct process *g = process_group(cur);
  if (g && g != cur) {
    __atomic_add_fetch(&g->ru_grp_us, d, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->ru_grp_sys_us, sys, __ATOMIC_RELAXED);
  } else {
    __atomic_add_fetch(&cur->ru_grp_us, d, __ATOMIC_RELAXED);
    __atomic_add_fetch(&cur->ru_grp_sys_us, sys, __ATOMIC_RELAXED);
  }
}
static uint64_t ru_slice_t0_peek(uint32_t cpu) { return ru_slice_t0[cpu]; }

/* C1-k7 (docs/cp-k7.md §4): a thread resumed into user mode by
 * enter_user_space (after a park in a syscall, or a preemption) leaves the
 * kernel there, not through general_interrupt_handler's ru_trap_exit.  Its
 * ru_kin_us used to stay set until its next trap, so every microsecond of
 * user code it ran after a park counted as system time -- and [THRW]
 * showed the thread as "in the kernel" (the wineserver, which parks in
 * epoll_wait for every request, read as ~95 % kernel).  Close the stretch
 * here: kernel time since the later of its entry and this slice's start. */
void ru_resume_user(void) {
  struct process *c = current_process();
  if (!c)
    return;
  c->in_sys = 0;
#ifdef __x86_64__
  {
    extern void trap_cpu_clear_last_vec(uint32_t cpu);
    trap_cpu_clear_last_vec(get_cpuid());
  }
#endif
  if (!c->ru_kin_us)
    return;
  uint32_t cpu = get_cpuid();
  uint64_t now = timer_get_us();
  uint64_t from = c->ru_kin_us;
  if (cpu < MAX_CPUS && ru_slice_t0[cpu] > from)
    from = ru_slice_t0[cpu];
  if (now > from)
    c->ru_ksl_us += now - from;
  c->ru_kin_us = 0;
}
static void ru_count_switch_locked(int pid, int vol) {
  if (pid < 0 || pid >= MAX_PROCESSES || vol < 0) return;
  struct process *p = &proc_table[pid];
  struct process *g = process_group(p);
  if (vol) {
    p->ru_nvcsw++;
    if (g) __atomic_add_fetch(&g->ru_grp_nvcsw, 1, __ATOMIC_RELAXED);
  } else {
    p->ru_nivcsw++;
    if (g) __atomic_add_fetch(&g->ru_grp_nivcsw, 1, __ATOMIC_RELAXED);
  }
}

/* ---------------------------------------------------------------------------
 * Per-CPU Runqueues, Priority, Affinity & Work-Stealing
 *
 * Lock ordering (lock.h / lock_order.c):
 *   LOCK_RANK_PROC (10) < LOCK_RANK_RQ (15) < LOCK_RANK_FS (20)
 * NEVER hold two rq[c].lock locks simultaneously (always drop own rq[cpu].lock
 * before locking victim rq[v].lock), and NEVER acquire proc_lock while holding
 * any rq[c].lock.
 * ------------------------------------------------------------------------- */

uint64_t sched_online_mask(void) {
  uint64_t m = __atomic_load_n(&sched_online_mask_val, __ATOMIC_ACQUIRE);
#ifdef __x86_64__
  uint32_t n = smp_init_count();
  if (n > MAX_CPUS) n = MAX_CPUS;
  if (n > 0) {
    uint64_t xm = (n >= 64) ? ~0ULL : ((1ULL << n) - 1ULL);
    m |= xm;
  }
#endif
  if (m == 0) m = 1ULL;
  return m;
}

static void sched_kick_cpu(uint32_t c) {
#ifdef __x86_64__
  if (!scheduler_started || c >= MAX_CPUS) return;
  if (c == get_cpuid()) return;
  if (__atomic_load_n(&sched_idle_poll[c].polling, __ATOMIC_SEQ_CST))
    return; /* actively polling rq[c].nr_running / sched_total_ready */
  if (__atomic_exchange_n(&sched_tpc[c].kick_pending, 1, __ATOMIC_SEQ_CST))
    return; /* that idle CPU is already on its way into schedule() */
  resched_cpu(c);
#else
  (void)c;
#endif
}

static void sched_wake_idle_cpu_for(int pid) {
#ifdef __x86_64__
  if (!scheduler_started || pid < 0 || pid >= MAX_PROCESSES)
    return;
  uint64_t allowed = __atomic_load_n(&proc_table[pid].cpu_affinity, __ATOMIC_RELAXED) &
                     sched_online_mask();
  if (!allowed) allowed = sched_online_mask();
  uint32_t self = get_cpuid();
  for (uint32_t k = 1; k < MAX_CPUS; k++) {
    uint32_t c = (self + k) % MAX_CPUS;
    if (!(allowed & (1ULL << c))) continue;
    if (current_pid_of_cpu(c) < 0) {
      sched_kick_cpu(c);
      return;
    }
  }
#else
  (void)pid;
#endif
}

/* Caller MUST hold rq[c].lock. */
static void rq_push_tail_locked(int c, struct process *p) {
  int pid = p->pid;
  uint8_t pr = p->sched_prio;
  if (pr >= SCHED_PRIO_LEVELS) pr = SCHED_PRIO_LEVELS - 1;
  int16_t t = rq[c].tail[pr];
  p->rq_prev = t;
  p->rq_next = -1;
  if (t >= 0) {
    proc_table[t].rq_next = (int16_t)pid;
  } else {
    rq[c].head[pr] = (int16_t)pid;
    rq[c].non_empty_mask |= (uint8_t)(1u << pr);
  }
  rq[c].tail[pr] = (int16_t)pid;
  p->enqueued_epoch = rq[c].pick_epoch;
  __atomic_store_n(&p->rq_cpu, (int8_t)c, __ATOMIC_RELEASE);
  __atomic_add_fetch(&rq[c].nr_running, 1u, __ATOMIC_RELEASE);
  __atomic_add_fetch(&rq[c].enq_seq, 1u, __ATOMIC_RELEASE);
  __atomic_add_fetch(&sched_total_ready, 1u, __ATOMIC_RELEASE);
  proc_hint_ready(pid);
}

/* Caller MUST hold rq[c].lock. */
static void rq_remove_locked(int c, struct process *p) {
  uint8_t pr = p->sched_prio;
  if (pr >= SCHED_PRIO_LEVELS) pr = SCHED_PRIO_LEVELS - 1;
  int16_t prev = p->rq_prev;
  int16_t next = p->rq_next;
  if (prev >= 0) {
    proc_table[prev].rq_next = next;
  } else {
    rq[c].head[pr] = next;
  }
  if (next >= 0) {
    proc_table[next].rq_prev = prev;
  } else {
    rq[c].tail[pr] = prev;
  }
  if (rq[c].head[pr] < 0) {
    rq[c].non_empty_mask &= (uint8_t)~(1u << pr);
  }
  p->rq_prev = -1;
  p->rq_next = -1;
  __atomic_store_n(&p->rq_cpu, (int8_t)-1, __ATOMIC_RELEASE);
  if (rq[c].nr_running > 0)
    __atomic_sub_fetch(&rq[c].nr_running, 1u, __ATOMIC_RELEASE);
  uint32_t old = __atomic_load_n(&sched_total_ready, __ATOMIC_RELAXED);
  while (old > 0 && !__atomic_compare_exchange_n(&sched_total_ready, &old, old - 1u,
                                                 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
    ;
  hint_clear_locked(p->pid);
}

void sched_dequeue(struct process *p) {
  if (!p || p->pid < 0 || p->pid >= MAX_PROCESSES)
    return;
  for (;;) {
    int8_t c = __atomic_load_n(&p->rq_cpu, __ATOMIC_ACQUIRE);
    if (c == -1)
      return;
    if (c == -2) {
      cpu_relax();
      continue;
    }
    if (c < 0 || c >= MAX_CPUS) {
      __atomic_store_n(&p->rq_cpu, (int8_t)-1, __ATOMIC_RELEASE);
      return;
    }
    uint64_t rqf = spinlock_acquire_irqsave(&rq[c].lock);
    if (p->rq_cpu == c) {
      rq_remove_locked(c, p);
      spinlock_release_irqrestore(&rq[c].lock, rqf);
      return;
    }
    spinlock_release_irqrestore(&rq[c].lock, rqf);
  }
}

static inline int sched_state_is_terminal(int st) {
  return st == PROC_STATE_FREE || st == PROC_STATE_EXITED ||
         st == PROC_STATE_THREAD_DONE;
}

/* True if `p` is a secondary thread whose group anchor is dead or exiting
 * (excluding `p` itself while it is the group's exit_owner finishing
 * group_teardown()).  Preserves live workers whose leader called
 * pthread_exit() (anchor THREAD_DONE with live_threads > 0 and neither
 * exit_owner nor teardown_done set). */
static int sched_thread_group_dead(const struct process *p) {
  if (!p || !p->is_thread)
    return 0;
  int tg = p->tgid;
  if (tg <= 0 || tg >= MAX_PROCESSES)
    return 1;
  const struct process *g = &proc_table[tg];
  int gst = __atomic_load_n(&g->state, __ATOMIC_ACQUIRE);
  if (gst == PROC_STATE_FREE || gst == PROC_STATE_EXITED)
    return 1;
  if (g->is_thread || g->tgid != tg)
    return 1;
  int gowner = __atomic_load_n(&g->exit_owner, __ATOMIC_ACQUIRE);
  if (gowner != 0)
    return gowner != p->pid;
  if (__atomic_load_n(&g->teardown_done, __ATOMIC_ACQUIRE) != 0)
    return 1;
  if (gst == PROC_STATE_THREAD_DONE &&
      __atomic_load_n(&g->live_threads, __ATOMIC_ACQUIRE) <= 0)
    return 1;
  return 0;
}

static int sched_is_dead_ghost(const struct process *p) {
  if (!p)
    return 0;
  if (sched_thread_group_dead(p))
    return 1;
  if (!p->is_kernel_process && !p->as && p->user_phys_base == 0)
    return 1;
  return 0;
}

static int sched_enqueue_should_refuse(const struct process *p) {
  int st = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
  if (sched_state_is_terminal(st))
    return 1;
  if (sched_thread_group_dead(p))
    return 1;
  return 0;
}

static void sched_mark_refused_dead_thread(struct process *p) {
  if (!p->is_thread)
    return;
  int st = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
  while (!sched_state_is_terminal(st)) {
    if (__atomic_compare_exchange_n(&p->state, &st, PROC_STATE_THREAD_DONE,
                                    1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      break;
  }
}

/* Guarded transition into PROC_STATE_READY: refuses terminal slots and
 * secondary threads of dead/exiting groups, marking dead-group threads
 * PROC_STATE_THREAD_DONE so they can never be resurrected onto a runqueue. */
static int sched_transition_to_ready(struct process *p) {
  int st = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
  for (;;) {
    if (sched_state_is_terminal(st) || sched_thread_group_dead(p)) {
      sched_mark_refused_dead_thread(p);
      return 0;
    }
    if (st == PROC_STATE_READY) {
      if (sched_thread_group_dead(p)) {
        sched_mark_refused_dead_thread(p);
        return 0;
      }
      return 1;
    }
    if (__atomic_compare_exchange_n(&p->state, &st, PROC_STATE_READY,
                                    1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      if (sched_thread_group_dead(p)) {
        int exp = PROC_STATE_READY;
        __atomic_compare_exchange_n(&p->state, &exp, PROC_STATE_THREAD_DONE,
                                    0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        return 0;
      }
      return 1;
    }
  }
}

/* Try to reuse an existing runqueue slot when p is already queued (cur_rc >= 0).
 * Returns 1 if handled (stayed queued on an allowed CPU, or refused & removed
 * because p/its group is dead), 0 if caller should loop/enqueue. */
static int sched_try_reuse_queued(struct process *p, int8_t cur_rc) {
  uint64_t rqf = spinlock_acquire_irqsave(&rq[cur_rc].lock);
  if (p->rq_cpu != cur_rc) {
    spinlock_release_irqrestore(&rq[cur_rc].lock, rqf);
    return 0;
  }
  if (!sched_transition_to_ready(p)) {
    rq_remove_locked(cur_rc, p);
    spinlock_release_irqrestore(&rq[cur_rc].lock, rqf);
    return 1;
  }
  __atomic_add_fetch(&rq[cur_rc].enq_seq, 1u, __ATOMIC_RELEASE);
  proc_hint_ready(p->pid);
  uint64_t om = sched_online_mask();
  uint64_t allowed = __atomic_load_n(&p->cpu_affinity, __ATOMIC_RELAXED) & om;
  if (!allowed) allowed = om;
  if (allowed & (1ULL << (uint32_t)cur_rc)) {
    spinlock_release_irqrestore(&rq[cur_rc].lock, rqf);
    return 1;
  }
  rq_remove_locked(cur_rc, p);
  spinlock_release_irqrestore(&rq[cur_rc].lock, rqf);
  return 0;
}

static void sched_enqueue_on_cpu(struct process *p, int target) {
  if (!p || p->pid < 0 || p->pid >= MAX_PROCESSES)
    return;
  if (sched_enqueue_should_refuse(p)) {
    sched_mark_refused_dead_thread(p);
    sched_dequeue(p);
    return;
  }
  proc_clear_wait_stamp(p->pid);
  if (target < 0 || target >= MAX_CPUS)
    target = 0;
  for (;;) {
    int8_t cur_rc = __atomic_load_n(&p->rq_cpu, __ATOMIC_ACQUIRE);
    if (cur_rc == -2) {
      cpu_relax();
      continue;
    }
    if (cur_rc >= 0 && cur_rc < MAX_CPUS) {
      if (sched_try_reuse_queued(p, cur_rc))
        return;
      continue;
    }
    int8_t exp = -1;
    if (__atomic_compare_exchange_n(&p->rq_cpu, &exp, (int8_t)-2, 1,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      break;
    }
  }
  if (!sched_transition_to_ready(p)) {
    __atomic_store_n(&p->rq_cpu, (int8_t)-1, __ATOMIC_RELEASE);
    return;
  }
  uint64_t rqf = spinlock_acquire_irqsave(&rq[target].lock);
  rq_push_tail_locked(target, p);
  spinlock_release_irqrestore(&rq[target].lock, rqf);

  if (scheduler_started && (uint32_t)target != get_cpuid()) {
    if (__atomic_load_n(&cpu_current_pids[target], __ATOMIC_SEQ_CST) < 0)
      sched_kick_cpu((uint32_t)target);
  }
}

void sched_enqueue_ready(struct process *p) {
  if (!p || p->pid < 0 || p->pid >= MAX_PROCESSES)
    return;
  if (sched_enqueue_should_refuse(p)) {
    sched_mark_refused_dead_thread(p);
    sched_dequeue(p);
    return;
  }
  proc_clear_wait_stamp(p->pid);
  for (;;) {
    int8_t cur_rc = __atomic_load_n(&p->rq_cpu, __ATOMIC_ACQUIRE);
    if (cur_rc == -2) {
      cpu_relax();
      continue;
    }
    if (cur_rc >= 0 && cur_rc < MAX_CPUS) {
      if (sched_try_reuse_queued(p, cur_rc))
        return;
      continue;
    }
    int8_t exp = -1;
    if (__atomic_compare_exchange_n(&p->rq_cpu, &exp, (int8_t)-2, 1,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      break;
    }
  }

  if (!sched_transition_to_ready(p)) {
    __atomic_store_n(&p->rq_cpu, (int8_t)-1, __ATOMIC_RELEASE);
    return;
  }

  uint64_t om = sched_online_mask();
  uint64_t allowed = __atomic_load_n(&p->cpu_affinity, __ATOMIC_RELAXED) & om;
  if (!allowed) allowed = om;

  int target = -1;
  int lc = p->last_cpu;
  int lc_valid = (lc >= 0 && lc < MAX_CPUS && (allowed & (1ULL << (uint32_t)lc)));
  uint32_t lc_nr = 0;

  uint32_t self = get_cpuid();
  /* 1. Warm wakeup locality: keep cache-hot last_cpu when it is IDLE with an
   *    empty runqueue (warm cache + 0 latency) or when last_cpu == self with
   *    <= 1 queued (sync-wake handoff on the waker's CPU, zero IPI bounce). */
  if (lc_valid) {
    int lc_idle = (__atomic_load_n(&cpu_current_pids[lc], __ATOMIC_RELAXED) < 0);
    lc_nr = __atomic_load_n(&rq[lc].nr_running, __ATOMIC_RELAXED);
    if ((lc_idle && lc_nr == 0) || (lc == (int)self && lc_nr <= 1))
      target = lc;
  }

  /* 2. Prefer any IDLE online allowed CPU when last_cpu is a different busy
   *    CPU (or fresh task / queued overflow) so woken peers start immediately. */
  if (target < 0) {
    uint8_t allow_list[MAX_CPUS];
    uint32_t n_allow = 0;
    for (uint32_t c = 0; c < MAX_CPUS; c++) {
      if (allowed & (1ULL << c))
        allow_list[n_allow++] = (uint8_t)c;
    }
    if (n_allow > 0) {
      uint32_t rot = (self + 1u + (uint32_t)p->pid) % n_allow;
      for (uint32_t k = 0; k < n_allow; k++) {
        uint32_t c = allow_list[(rot + k) % n_allow];
        if (__atomic_load_n(&cpu_current_pids[c], __ATOMIC_RELAXED) < 0 &&
            __atomic_load_n(&rq[c].nr_running, __ATOMIC_RELAXED) == 0) {
          target = (int)c;
          break;
        }
      }
      /* 3. All CPUs busy: keep warm locality on lightly-loaded last_cpu. */
      if (target < 0 && lc_valid && lc_nr <= 1) {
        target = lc;
      }
      /* 4. Otherwise pick the least-loaded online allowed CPU. */
      if (target < 0) {
        uint32_t best_nr = ~0u;
        for (uint32_t k = 0; k < n_allow; k++) {
          uint32_t c = allow_list[(rot + k) % n_allow];
          uint32_t nr = __atomic_load_n(&rq[c].nr_running, __ATOMIC_RELAXED);
          if (nr < best_nr) {
            best_nr = nr;
            target = (int)c;
            if (nr == 0) break;
          }
        }
      }
    }
  }

  if (target < 0 || target >= MAX_CPUS)
    target = 0;

  uint64_t rqf = spinlock_acquire_irqsave(&rq[target].lock);
  rq_push_tail_locked(target, p);
  spinlock_release_irqrestore(&rq[target].lock, rqf);

  if (scheduler_started && (uint32_t)target != get_cpuid()) {
    if (__atomic_load_n(&cpu_current_pids[target], __ATOMIC_SEQ_CST) < 0)
      sched_kick_cpu((uint32_t)target);
  }
}

void sched_set_nice(struct process *t, int8_t nice) {
  if (!t || t->pid < 0 || t->pid >= MAX_PROCESSES)
    return;
  if (nice < -20) nice = -20;
  if (nice > 19) nice = 19;
  uint8_t new_prio = sched_nice_to_prio(nice);
  for (;;) {
    int8_t c = __atomic_load_n(&t->rq_cpu, __ATOMIC_ACQUIRE);
    if (c == -2) {
      cpu_relax();
      continue;
    }
    if (c >= 0 && c < MAX_CPUS) {
      uint64_t rqf = spinlock_acquire_irqsave(&rq[c].lock);
      if (t->rq_cpu != c) {
        spinlock_release_irqrestore(&rq[c].lock, rqf);
        continue;
      }
      if (t->sched_prio != new_prio) {
        rq_remove_locked(c, t);
        t->nice = nice;
        t->sched_prio = new_prio;
        rq_push_tail_locked(c, t);
      } else {
        t->nice = nice;
      }
      spinlock_release_irqrestore(&rq[c].lock, rqf);
      return;
    }
    t->nice = nice;
    __atomic_store_n(&t->sched_prio, new_prio, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&t->rq_cpu, __ATOMIC_SEQ_CST) == -1)
      return;
  }
}

int sched_set_affinity(struct process *t, uint64_t new_mask) {
  if (!t || t->pid < 0 || t->pid >= MAX_PROCESSES)
    return -EINVAL;
  uint64_t om = sched_online_mask();
  if ((new_mask & om) == 0)
    return -EINVAL;
  __atomic_store_n(&t->cpu_affinity, new_mask, __ATOMIC_SEQ_CST);

  /* If queued on a now-disallowed CPU, migrate immediately. */
  for (;;) {
    int8_t c = __atomic_load_n(&t->rq_cpu, __ATOMIC_ACQUIRE);
    if (c == -2) {
      cpu_relax();
      continue;
    }
    if (c >= 0 && c < MAX_CPUS && !((new_mask & om) & (1ULL << (uint32_t)c))) {
      uint64_t rqf = spinlock_acquire_irqsave(&rq[c].lock);
      if (t->rq_cpu != c) {
        spinlock_release_irqrestore(&rq[c].lock, rqf);
        continue;
      }
      int st = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
      rq_remove_locked(c, t);
      spinlock_release_irqrestore(&rq[c].lock, rqf);
      if (st == PROC_STATE_READY)
        sched_enqueue_ready(t);
      return 0;
    }
    break;
  }

  /* If currently running on another disallowed CPU, IPI it to migrate. */
  if (scheduler_started) {
    uint32_t self = get_cpuid();
    for (uint32_t c = 0; c < MAX_CPUS; c++) {
      if (c != self &&
          __atomic_load_n(&cpu_current_pids[c], __ATOMIC_ACQUIRE) == t->pid &&
          !((new_mask & om) & (1ULL << c))) {
        sched_kick_pid_cpu(t->pid);
        break;
      }
    }
  }
  return 0;
}

static int sched_can_pick_on_cpu(int idx, uint32_t cpu) {
  if (idx < 0 || idx >= MAX_PROCESSES)
    return 0;
  struct process *p = &proc_table[idx];
  if (__atomic_load_n(&p->state, __ATOMIC_ACQUIRE) != PROC_STATE_READY)
    return 0;
  if (!(__atomic_load_n(&p->cpu_affinity, __ATOMIC_RELAXED) & (1ULL << cpu)))
    return 0;
  /* Claim guard: never pick a READY slot another CPU still claims. */
  for (uint32_t c2 = 0; c2 < MAX_CPUS; c2++) {
    if (c2 != cpu && __atomic_load_n(&cpu_current_pids[c2], __ATOMIC_ACQUIRE) == idx)
      return 0;
  }
#ifdef __x86_64__
  if (p->is_kernel_process && kstack_pin_holder(idx, cpu) >= 0) {
    __atomic_add_fetch(&kstack_pin_skips, 1, __ATOMIC_RELAXED);
    return 0;
  }
#endif
  /* GB-057 / GB-145: never pick a broken user slot or dead-group ghost. */
  if (sched_is_dead_ghost(p))
    return 0;
  return 1;
}

/* Caller MUST hold rq[qcpu].lock.  Remove queued slots that are no longer
 * READY or are dead ghosts (marking dead-group READY threads THREAD_DONE
 * via CAS) so they never remain stranded on rq[qcpu]. */
static int sched_prune_queued_locked(int qcpu, struct process *p) {
  int st = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
  if (st != PROC_STATE_READY) {
    rq_remove_locked(qcpu, p);
    return 1;
  }
  if (sched_is_dead_ghost(p)) {
    if (p->is_thread) {
      int exp = PROC_STATE_READY;
      __atomic_compare_exchange_n(&p->state, &exp, PROC_STATE_THREAD_DONE,
                                  0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
    rq_remove_locked(qcpu, p);
    return 1;
  }
  return 0;
}

/* Caller MUST hold rq[qcpu].lock. Claim CPU ownership BEFORE clearing rq_cpu
 * so no concurrent sched_finish_outgoing() sees READY + rq_cpu == -1 unclaimed. */
static int sched_claim_picked_locked(uint32_t cpu, int qcpu, int idx) {
  struct process *p = &proc_table[idx];
  set_current_process_pid(cpu, idx);
  rq_remove_locked(qcpu, p);
  __atomic_store_n(&p->state, PROC_STATE_RUNNING, __ATOMIC_RELEASE);
  p->last_cpu = (int8_t)cpu;
  return idx;
}

int sched_pick_next(uint32_t cpu, int hrt_boost) {
  if (cpu >= MAX_CPUS)
    return -1;

  /* 1. Try boosted wakeup target if allowed on this CPU and at least as high
   *    priority as any queued local task (never starve higher-prio kernel tasks). */
  if (hrt_boost >= 0 && hrt_boost < MAX_PROCESSES &&
      (__atomic_load_n(&proc_table[hrt_boost].cpu_affinity, __ATOMIC_RELAXED) & (1ULL << cpu))) {
    struct process *bp = &proc_table[hrt_boost];
    uint8_t local_mask = __atomic_load_n(&rq[cpu].non_empty_mask, __ATOMIC_ACQUIRE);
    int top_local = local_mask ? __builtin_ctz((unsigned int)local_mask) : SCHED_PRIO_LEVELS;
    if ((int)__atomic_load_n(&bp->sched_prio, __ATOMIC_RELAXED) <= top_local) {
      int8_t bcpu;
      for (;;) {
        bcpu = __atomic_load_n(&bp->rq_cpu, __ATOMIC_ACQUIRE);
        if (bcpu != -2) break;
        cpu_relax();
      }
      if (bcpu >= 0 && bcpu < MAX_CPUS) {
        uint64_t bf = spinlock_acquire_irqsave(&rq[bcpu].lock);
        if (bp->rq_cpu == bcpu) {
          if (!sched_prune_queued_locked(bcpu, bp) &&
              sched_can_pick_on_cpu(hrt_boost, cpu)) {
            sched_claim_picked_locked(cpu, bcpu, hrt_boost);
            spinlock_release_irqrestore(&rq[bcpu].lock, bf);
            return hrt_boost;
          }
        }
        spinlock_release_irqrestore(&rq[bcpu].lock, bf);
      }
    }
  }

  /* 2. Local runqueue rq[cpu]. */
  {
    uint64_t rqf = spinlock_acquire_irqsave(&rq[cpu].lock);
    uint32_t epoch = ++rq[cpu].pick_epoch;

    /* Anti-starvation aging: promote any lower-prio bucket whose head waited >= threshold. */
    for (int b = SCHED_PRIO_LEVELS - 1; b >= 1; b--) {
      if (!(rq[cpu].non_empty_mask & (1u << b)))
        continue;
      int h = rq[cpu].head[b];
      while (h >= 0) {
        int nxt = proc_table[h].rq_next;
        if (!sched_prune_queued_locked((int)cpu, &proc_table[h]))
          break;
        h = nxt;
      }
      if (h >= 0 && (uint32_t)(epoch - proc_table[h].enqueued_epoch) >= SCHED_AGING_THRESHOLD) {
        if (sched_can_pick_on_cpu(h, cpu)) {
          sched_claim_picked_locked(cpu, (int)cpu, h);
          spinlock_release_irqrestore(&rq[cpu].lock, rqf);
          return h;
        }
      }
    }

    /* Normal priority order: bucket 0 (highest) .. 7 (lowest). */
    for (int b = 0; b < SCHED_PRIO_LEVELS; b++) {
      if (!(rq[cpu].non_empty_mask & (1u << b)))
        continue;
      int idx = rq[cpu].head[b];
      while (idx >= 0) {
        int nxt = proc_table[idx].rq_next;
        if (sched_prune_queued_locked((int)cpu, &proc_table[idx])) {
          idx = nxt;
          continue;
        }
        if (sched_can_pick_on_cpu(idx, cpu)) {
          sched_claim_picked_locked(cpu, (int)cpu, idx);
          spinlock_release_irqrestore(&rq[cpu].lock, rqf);
          return idx;
        }
        idx = nxt;
      }
    }
    spinlock_release_irqrestore(&rq[cpu].lock, rqf);
  }

  /* 3. Local empty or nothing pickable: drop rq[cpu].lock and work-steal. */
  if (__atomic_load_n(&sched_total_ready, __ATOMIC_ACQUIRE) == 0)
    return -1;

  uint32_t tried = (1u << cpu);
  for (int attempt = 0; attempt < MAX_CPUS - 1; attempt++) {
    int best_v = -1;
    uint32_t best_nr = 0;
    for (int v = 0; v < MAX_CPUS; v++) {
      if (tried & (1u << (uint32_t)v))
        continue;
      uint32_t nr = __atomic_load_n(&rq[v].nr_running, __ATOMIC_RELAXED);
      if (nr > best_nr) {
        best_nr = nr;
        best_v = v;
      }
    }
    if (best_v < 0)
      break;
    tried |= (1u << (uint32_t)best_v);

    uint64_t vf = spinlock_acquire_irqsave(&rq[best_v].lock);
    for (int b = 0; b < SCHED_PRIO_LEVELS; b++) {
      if (!(rq[best_v].non_empty_mask & (1u << b)))
        continue;
      int idx = rq[best_v].tail[b];
      while (idx >= 0) {
        int prv = proc_table[idx].rq_prev;
        if (sched_prune_queued_locked(best_v, &proc_table[idx])) {
          idx = prv;
          continue;
        }
        if (sched_can_pick_on_cpu(idx, cpu)) {
          sched_claim_picked_locked(cpu, best_v, idx);
          spinlock_release_irqrestore(&rq[best_v].lock, vf);
          return idx;
        }
        idx = prv;
      }
    }
    spinlock_release_irqrestore(&rq[best_v].lock, vf);
  }
  return -1;
}

/* Shared resume path for a task claimed by `cpu` (`next >= 0`).
 * Returns ONLY on x86_64 if enter_user_space pre-flight fails (enter_rv == 0),
 * in which case `next` is marked EXITED and `cpu`'s claim is cleared. */
static void sched_resume_task(uint32_t cpu, int next, int ru_prev, int ru_vol,
                              uint64_t acct_out_t) {
  /* Keep IRQs disabled while cpu_current_pids[cpu] is set on the scheduler/boot
   * stack until enter_user_space() switches stacks and iretq/eret restores IF. */
  interrupts_disable();
#ifdef __x86_64__
  if (cpu_locals[cpu].kstack_pin == (uint64_t)(next + 1))
    kstack_pin_clear(cpu);
#endif
  if (ru_prev >= 0 && next != ru_prev)
    ru_count_switch_locked(ru_prev, ru_vol);
  uint64_t resume_us = timer_get_us();
  ru_slice_t0[cpu] = resume_us;
  acct_switch_in_at(cpu, next, proc_table[next].tgid,
                    (ru_prev >= 0 && next == ru_prev && ru_vol == 0),
                    acct_out_t, resume_us);
  cpu_heartbeat_ms[cpu] = timer_get_ms();
  __atomic_store_n(&sched_last_pick_ms, cpu_heartbeat_ms[cpu], __ATOMIC_RELAXED);
  sched_tpc[cpu].trap_depth = 0;
  sched_tpc[cpu].trap_sys = 0;

  /* GB-057: implausible user frame elr check (diagnostic only). */
  {
    extern volatile uint64_t sched_badelr_seen;
    uint64_t elr = proc_table[next].context[31];
    int implausible = (elr < 0x1000u) ||
                      (elr >= 0x70000000u && elr < USER_VA_BASE);
    if (implausible && elr >= 0x1000u && proc_table[next].as &&
        vm_region_find(proc_table[next].as, elr))
      implausible = 0;
    if (!proc_table[next].is_kernel_process && implausible) {
      if (sched_badelr_seen < 20) {
        sched_badelr_seen++;
        uart_puts("[BADELR] picking a user slot with an implausible frame.elr=");
        uart_print_hex(elr);
        uart_puts(" slot=");
        print_int(next);
        uart_puts(" pid=");
        print_int(proc_table[next].pid);
        uart_puts(" sp=");
        uart_print_hex(proc_table[next].context[33]);
        uart_puts(" ");
        uart_puts(proc_table[next].name);
        uart_puts("\n");
      }
    }
  }

  struct trap_frame local_tf;
  restore_context(&proc_table[next], &local_tf);

  extern char __stack_top;
  /* Keep the default in step with RSP0 (trap.c).  That reserve only exists on
     x86_64; ARM keeps its own top-of-slice offset so nothing moves there. */
#ifdef __x86_64__
  uint64_t target_sp = (uint64_t)&__stack_top - cpu * 0x10000 - KERNEL_TRAP_RESERVE_BYTES;
#else
  uint64_t target_sp = (uint64_t)&__stack_top - cpu * 0x10000 - 4096;
#endif
#ifdef __x86_64__
  {
    uint64_t own_sp = proc_table[next].context[33];
    if (own_sp) target_sp = own_sp;
  }
  if (proc_table[next].is_kernel_process) {
    uint64_t park = proc_table[next].context[33];
    arch_set_user_sp(park);
    dbgpark(park);
  }
#endif
  if (proc_table[next].as)
    vm_arch_switch(proc_table[next].as);
  else
    mmu_switch_user_mapping(proc_table[next].user_phys_base);

  interrupts_disable();
#ifdef __x86_64__
  if (proc_table[next].as && !proc_table[next].is_kernel_process &&
      vm_range_is_user(proc_table[next].as, target_sp - 0x1000, 0x1000)) {
    uint64_t lo = (target_sp - 0x1000) & ~0xFFFULL;
    (void)vm_range_ok(&proc_table[next], lo, target_sp - lo, /*write=*/1);
  }
#endif

  process_signal_resume_deliver(&proc_table[next], &local_tf);

#if defined(__x86_64__)
  if ((local_tf.cs & 3) == 3) {
    extern int linux_compat_resume_check(int, uint64_t, uint64_t)
        __attribute__((weak));
    if (linux_compat_resume_check)
      (void)linux_compat_resume_check(proc_table[next].pid, local_tf.lr,
                                      arch_get_user_sp());
  }
#endif

#ifdef __x86_64__
  extern uint64_t enter_user_space(struct trap_frame *tf, uint64_t target_sp);
#else
  extern void enter_user_space(struct trap_frame *tf, uint64_t target_sp);
#endif
  extern void resume_mark(int pid, uint64_t target_sp);
  resume_mark(proc_table[next].pid, target_sp);
#if defined(__x86_64__)
  if ((local_tf.cs & 3) == 3) {
    extern void resume_ring_note(int pid, uint64_t target_sp,
                                 uint64_t frame_lr);
    resume_ring_note(proc_table[next].pid, target_sp, local_tf.lr);
    {
      static int rc_rows, rc_hits;
      uint64_t win_hi = target_sp - PROCESS_RESUME_RZ_SKIP;
      int bad = (win_hi > target_sp - 128) ? 1 : 0;
      rc_hits += bad;
      rc_rows++;
      if (rc_rows <= 8 || (rc_rows & 0xFFFF) == 0) {
        extern void uart_puts(const char *s);
        char cb[128];
        int ci = 0;
        const char *p1 = "[RESUME-RZ] pid=";
        while (*p1) cb[ci++] = *p1++;
        char td[12];
        int ti = 0, v = proc_table[next].pid;
        if (v == 0) td[ti++] = '0';
        while (v > 0 && ti < 11) { td[ti++] = (char)('0' + (v % 10)); v /= 10; }
        while (ti > 0) cb[ci++] = td[--ti];
        const char *p2 = " tsp=";
        while (*p2) cb[ci++] = *p2++;
        static const char hx3[] = "0123456789ABCDEF";
        uint64_t u = target_sp;
        for (int sh = 60; sh >= 0; sh -= 4)
          cb[ci++] = hx3[(u >> sh) & 0xF];
        const char *p3 = " win_lo=";
        while (*p3) cb[ci++] = *p3++;
        u = target_sp - PROCESS_RESUME_RZ_SKIP - 320;
        for (int sh = 60; sh >= 0; sh -= 4)
          cb[ci++] = hx3[(u >> sh) & 0xF];
        const char *p4 = " win_hi=";
        while (*p4) cb[ci++] = *p4++;
        u = win_hi;
        for (int sh = 60; sh >= 0; sh -= 4)
          cb[ci++] = hx3[(u >> sh) & 0xF];
        const char *p5 = " redzone_hit=";
        while (*p5) cb[ci++] = *p5++;
        cb[ci++] = bad ? '1' : '0';
        const char *p6 = " bad_total=";
        while (*p6) cb[ci++] = *p6++;
        ti = 0; v = rc_hits;
        if (v == 0) td[ti++] = '0';
        while (v > 0 && ti < 11) { td[ti++] = (char)('0' + (v % 10)); v /= 10; }
        while (ti > 0) cb[ci++] = td[--ti];
        const char *p7 = " resumes=";
        while (*p7) cb[ci++] = *p7++;
        ti = 0; v = rc_rows;
        if (v == 0) td[ti++] = '0';
        while (v > 0 && ti < 11) { td[ti++] = (char)('0' + (v % 10)); v /= 10; }
        while (ti > 0) cb[ci++] = td[--ti];
        cb[ci++] = '\n';
        cb[ci] = 0;
        uart_puts(cb);
      }
    }
  }
#endif
  {
    extern void uart_puts(const char *s);
    static int spsr_n;
    if (spsr_n < 5) {
      spsr_n++;
      char sb[96];
      int si = 0;
      const char *p1 = "[RESUME-SPSR] pid=";
      while (*p1 && si < 22) sb[si++] = *p1++;
      char td[12];
      int ti = 0, v = proc_table[next].pid;
      if (v == 0) td[ti++] = '0';
      while (v > 0 && ti < 11) { td[ti++] = (char)('0' + (v % 10)); v /= 10; }
      while (ti > 0) sb[si++] = td[--ti];
      const char *p2 = " spsr=0x";
      while (*p2 && si < 34) sb[si++] = *p2++;
      static const char hx3[] = "0123456789ABCDEF";
      for (int sh = 28; sh >= 0 && si < 50; sh -= 4)
        sb[si++] = hx3[((uint64_t)local_tf.spsr >> sh) & 0xF];
      const char *p3 = " IF=";
      while (*p3 && si < 56) sb[si++] = *p3++;
      sb[si++] = (local_tf.spsr & 0x200) ? '1' : '0';
      sb[si++] = '\n';
      sb[si] = 0;
      uart_puts(sb);
    }
#ifdef __x86_64__
    local_tf.spsr = (local_tf.spsr | 0x200) & ~0x10000ULL;
#endif
  }
  {
    extern struct vm_region *vm_region_find(struct addr_space *as, uint64_t va);
    static int rdiag_n;
    struct addr_space *tas = proc_table[next].as;
    if (tas && rdiag_n < 5) {
      uint64_t dv = target_sp - 320;
      struct vm_region *rr = vm_region_find(tas, dv);
      rdiag_n++;
      {
        extern void uart_puts(const char *s);
        char rb[120];
        int ri = 0;
        const char *p1 = "[RESUME-DIAG] pid=";
        while (*p1 && ri < 28) rb[ri++] = *p1++;
        char td[12];
        int ti = 0, v = proc_table[next].pid;
        if (v < 0) { rb[ri++] = '-'; v = -v; }
        if (v == 0) td[ti++] = '0';
        while (v > 0 && ti < 11) { td[ti++] = (char)('0' + (v % 10)); v /= 10; }
        while (ti > 0) rb[ri++] = td[--ti];
        const char *p2 = rr ? " region=yes prot=" : " region=NONE (HOLE)";
        while (*p2 && ri < 60) rb[ri++] = *p2++;
        if (rr) {
          v = (int)rr->prot;
          char pd[8];
          int pi = 0;
          if (v == 0) pd[pi++] = '0';
          while (v > 0 && pi < 7) { pd[pi++] = (char)('0' + (v % 10)); v /= 10; }
          while (pi > 0) rb[ri++] = pd[--pi];
        }
        const char *p3 = " dest=0x";
        while (*p3 && ri < 76) rb[ri++] = *p3++;
        {
          static const char hx[] = "0123456789ABCDEF";
          uint64_t x = dv;
          for (int sh = 60; sh >= 0 && ri < 94; sh -= 4)
            rb[ri++] = hx[(x >> sh) & 0xF];
        }
        if (rr) {
          const char *p4 = " covers=";
          while (*p4 && ri < 104) rb[ri++] = *p4++;
          int cov = (dv >= rr->base && dv + 8 <= rr->base + rr->len);
          rb[ri++] = cov ? '1' : '0';
        }
        rb[ri++] = '\n';
        rb[ri] = 0;
        uart_puts(rb);
      }
    }
  }
  lock_audit_irq_exit();
#ifdef KERNEL_MODE_UNIT_TEST
  lockdbg_irq_exit();
#endif
  kernel_preempt_reset();
  extern void proclock_iretq_note(void);
  proclock_iretq_note();
#ifdef __x86_64__
  uint64_t enter_rv = enter_user_space(&local_tf, target_sp);
  if (enter_rv == 0) {
    (void)acct_switch_out_at(cpu, timer_get_us());
    __atomic_store_n(&proc_table[next].state, PROC_STATE_EXITED, __ATOMIC_RELEASE);
    set_current_process_pid(cpu, -1);
    return;
  }
#else
  enter_user_space(&local_tf, target_sp);
#endif
  resume_returned_halt(proc_table[next].pid, &local_tf);
}

static inline int8_t sched_wait_rq_settled(struct process *p) {
  int8_t rc = __atomic_load_n(&p->rq_cpu, __ATOMIC_SEQ_CST);
  while (rc == -2) {
    cpu_relax();
    rc = __atomic_load_n(&p->rq_cpu, __ATOMIC_SEQ_CST);
  }
  return rc;
}

/* Finalize an outgoing task on `cpu` after save_context():
 * transition RUNNING -> READY (when `was_running`), enqueue while
 * cpu_current_pids[cpu] still pins the slot so no concurrent waker/picker
 * can double-run it, then drop `cpu`'s claim, repair/enqueue if a late
 * direct state=READY transition occurred, kick any idle remote CPU holding
 * the READY task, and return any sleep deadline for parked slots. */
uint64_t sched_finish_outgoing(struct process *cur, uint32_t cpu, int was_running) {
  int cur_st;
  if (was_running) {
    int exp = PROC_STATE_RUNNING;
    if (__atomic_compare_exchange_n(&cur->state, &exp, PROC_STATE_READY,
                                    0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
      cur_st = PROC_STATE_READY;
    } else {
      cur_st = exp;
    }
  } else {
    cur_st = __atomic_load_n(&cur->state, __ATOMIC_SEQ_CST);
  }

  uint64_t park_d = 0;
  for (;;) {
    if (cur_st == PROC_STATE_READY) {
      int8_t rc = sched_wait_rq_settled(cur);
      if (rc < 0) {
        uint64_t om = sched_online_mask();
        uint64_t allowed = __atomic_load_n(&cur->cpu_affinity, __ATOMIC_RELAXED) & om;
        if (!allowed) allowed = om;
        if (allowed & (1ULL << cpu))
          sched_enqueue_on_cpu(cur, (int)cpu);
        else
          sched_enqueue_ready(cur);
      }
      break;
    }
    if (cur_st == PROC_STATE_BLOCKED || cur_st == PROC_STATE_FUTEX) {
      park_d = proc_deadline_us(cur);
    }
    int st2 = __atomic_load_n(&cur->state, __ATOMIC_SEQ_CST);
    if (st2 == cur_st)
      break;
    cur_st = st2;
  }

  set_current_process_pid(cpu, -1);

  if (__atomic_load_n(&cur->state, __ATOMIC_SEQ_CST) == PROC_STATE_READY) {
    int8_t rc2 = sched_wait_rq_settled(cur);
    if (rc2 == -1) {
      uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
      if (__atomic_load_n(&cur->state, __ATOMIC_SEQ_CST) == PROC_STATE_READY &&
          __atomic_load_n(&cur->rq_cpu, __ATOMIC_SEQ_CST) == -1 &&
          !process_still_running(cur->pid)) {
        sched_enqueue_ready(cur);
      }
      spinlock_release_irqrestore(&proc_lock, pf);
      rc2 = sched_wait_rq_settled(cur);
    }
    if (rc2 >= 0 && rc2 != (int8_t)cpu && rc2 < MAX_CPUS &&
        __atomic_load_n(&cpu_current_pids[rc2], __ATOMIC_SEQ_CST) < 0) {
      sched_kick_cpu((uint32_t)rc2);
    }
  }
  return park_d;
}

void schedule(struct trap_frame *tf, int is_yield) {
  (void)is_yield;
  if (!scheduler_started) return;

  /* Lock-scope audit: this is the point where the thread stops running. */
  lock_audit_block_point("schedule");

  uint32_t cpu = get_cpuid();
  if (cpu >= MAX_CPUS)
    return;
  /* C1-k6: a reschedule IPI sent to this CPU is being served now. */
  __atomic_store_n(&sched_tpc[cpu].kick_pending, 0, __ATOMIC_SEQ_CST);
  /* Clear idle-poll flag before leaving idle, balancing sched_idle_poll_cnt
   * if an IPI switched this CPU away mid-haltpoll. */
  sched_idle_poll_clear(cpu);

  /* Run the switch with interrupts disabled (see comment on iretq frame safety). */
  interrupts_disable();

  int current_pid = __atomic_load_n(&cpu_current_pids[cpu], __ATOMIC_ACQUIRE);
  int ru_prev = -1, ru_vol = -1;
  uint64_t acct_out_t = 0;
  int taken_elsewhere = 0;
  uint64_t park_d = 0;

  if (current_pid >= 0 && current_pid < MAX_PROCESSES) {
    struct process *cur = &proc_table[current_pid];
    for (uint32_t c2 = 0; c2 < MAX_CPUS; c2++) {
      if (c2 != cpu && __atomic_load_n(&cpu_current_pids[c2], __ATOMIC_ACQUIRE) == current_pid) {
        taken_elsewhere = 1;
        break;
      }
    }
#ifdef __x86_64__
    if (cur->is_kernel_process) {
      if (taken_elsewhere) {
        int other = -1;
        for (uint32_t c2 = 0; c2 < MAX_CPUS; c2++)
          if (c2 != cpu && __atomic_load_n(&cpu_current_pids[c2], __ATOMIC_ACQUIRE) == current_pid)
            other = (int)c2;
        kstack_share_report("owner", current_pid, other, cpu);
      }
      kstack_pin_set(cpu, current_pid);
    }
#endif
    if (!taken_elsewhere) {
      ru_charge_locked(cur, cpu);
      acct_out_t = acct_switch_out_at(cpu, timer_get_us());
      ru_prev = current_pid;
      int cur_st = __atomic_load_n(&cur->state, __ATOMIC_ACQUIRE);
      if (cur_st == PROC_STATE_RUNNING)
        ru_vol = 0;
      else if (cur_st == PROC_STATE_READY || cur_st == PROC_STATE_BLOCKED ||
               cur_st == PROC_STATE_WAIT_SPAWN || cur_st == PROC_STATE_WAIT_CHILD ||
               cur_st == PROC_STATE_FUTEX)
        ru_vol = 1;

      if (cur_st == PROC_STATE_RUNNING || cur_st == PROC_STATE_READY ||
          cur_st == PROC_STATE_BLOCKED || cur_st == PROC_STATE_WAIT_SPAWN ||
          cur_st == PROC_STATE_WAIT_CHILD || cur_st == PROC_STATE_FUTEX) {
        save_context(cur, tf);
        cur->last_cpu = (int8_t)cpu;
      }

      park_d = sched_finish_outgoing(cur, cpu, cur_st == PROC_STATE_RUNNING);
    } else {
      (void)acct_switch_out_at(cpu, timer_get_us());
      set_current_process_pid(cpu, -1);
    }
  }

  /* Cover park deadline / expire due sleepers only when actually needed. */
  {
    uint64_t now_us = timer_get_us();
    uint64_t snx = __atomic_load_n(&sleep_next_us, __ATOMIC_RELAXED);
    uint64_t sfu = __atomic_load_n(&sleep_full_us, __ATOMIC_RELAXED);
    if (park_d || (snx && now_us >= snx) ||
        now_us - sfu >= 10000 || now_us < sfu) {
      uint64_t pflags = spinlock_acquire_irqsave(&proc_lock);
      if (park_d) {
        if (ru_prev >= 0 && ru_prev < MAX_PROCESSES) {
          uint64_t sbit = 1ull << (ru_prev & 63);
          int sw = ru_prev >> 6;
          if (!(__atomic_load_n(&sched_sleep_hint[sw], __ATOMIC_RELAXED) & sbit))
            __atomic_fetch_or(&sched_sleep_hint[sw], sbit, __ATOMIC_RELEASE);
        }
        hrt_cover_locked(cpu, park_d, now_us);
        if (!sleep_next_us || park_d < sleep_next_us) sleep_next_us = park_d;
      }
      if ((sleep_next_us && now_us >= sleep_next_us) ||
          now_us - sleep_full_us >= 10000 || now_us < sleep_full_us)
        (void)process_check_sleeping_us(now_us, 0, 0);
      spinlock_release_irqrestore(&proc_lock, pflags);
    }
  }

  /* C1-k6 round 2: deferred sync wake (respecting cpu_affinity). */
  {
    int ds = __atomic_exchange_n(&sched_tpc[cpu].defer_slot, 0, __ATOMIC_RELAXED) - 1;
    if (ds >= 0 && ds < MAX_PROCESSES) {
      int cur_st2 = (current_pid >= 0 && current_pid < MAX_PROCESSES)
                        ? __atomic_load_n(&proc_table[current_pid].state, __ATOMIC_RELAXED)
                        : PROC_STATE_FREE;
      int parking = current_pid >= 0 &&
                    cur_st2 != PROC_STATE_RUNNING &&
                    cur_st2 != PROC_STATE_READY;
      if (parking &&
          __atomic_load_n(&proc_table[ds].state, __ATOMIC_ACQUIRE) == PROC_STATE_READY &&
          (__atomic_load_n(&proc_table[ds].cpu_affinity, __ATOMIC_RELAXED) & (1ULL << cpu)) &&
          !hrt_boost_idx[cpu]) {
        hrt_boost_idx[cpu] = ds + 1;
        sched_sync_local++;
      } else {
        sched_sync_ipi++;
        if (__atomic_load_n(&proc_table[ds].state, __ATOMIC_ACQUIRE) == PROC_STATE_READY)
          sched_wake_idle_cpu_for(ds);
      }
    }
  }

  /* C1-k6: the slot the one-shot / sync-wake just woke on this CPU. */
  int hrt_boost = hrt_boost_idx[cpu] - 1;
  hrt_boost_idx[cpu] = 0;

  while (1) {
    uint32_t enq_seq = __atomic_load_n(&rq[cpu].enq_seq, __ATOMIC_ACQUIRE);
    int next = sched_pick_next(cpu, hrt_boost);
    hrt_boost = -1;

    if (next >= 0) {
      sched_resume_task(cpu, next, ru_prev, ru_vol, acct_out_t);
      ru_prev = -1;
      acct_out_t = 0;
      continue; /* only reached if GB-245 pre-flight refused */
    }

    /* Going idle: count the switch away from ru_prev once. */
    if (ru_prev >= 0) {
      ru_count_switch_locked(ru_prev, ru_vol);
      ru_prev = -1;
    }
    acct_out_t = 0;
    ru_slice_t0[cpu] = 0;

    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    /* Fallback: catch any READY slot whose caller bypassed proc_mark_ready(). */
    int repaired = 0;
    for (int i = 0; i < MAX_PROCESSES; i++) {
      if (proc_table[i].state == PROC_STATE_READY &&
          __atomic_load_n(&proc_table[i].rq_cpu, __ATOMIC_ACQUIRE) == -1 &&
          !process_still_running(i)) {
        if (sched_is_dead_ghost(&proc_table[i])) {
          if (proc_table[i].is_thread)
            proc_table[i].state = PROC_STATE_THREAD_DONE;
          sched_dequeue(&proc_table[i]);
          continue;
        }
        sched_enqueue_ready(&proc_table[i]);
        if (__atomic_load_n(&proc_table[i].rq_cpu, __ATOMIC_ACQUIRE) >= 0)
          repaired = 1;
      }
    }
    if (repaired) {
      spinlock_release_irqrestore(&proc_lock, flags);
      continue;
    }

    proc_reap_parked_locked();
    int any_alive = 0;
    {
#ifdef KERNEL_MODE_TEST
      uint64_t now_l = timer_get_ms();
      if (now_l == 0)
        now_l = 1;
#endif
      static int deadclaim_reported;
      for (int i = 0; i < MAX_PROCESSES; i++) {
        int st = proc_table[i].state;
        if (st != PROC_STATE_BLOCKED) {
          wait_since_ms[i] = 0;
          orphan_reported[i] = 0;
        }
#ifdef KERNEL_MODE_TEST
        else {
          if (wait_since_ms[i] == 0)
            wait_since_ms[i] = now_l;
          else if (now_l - wait_since_ms[i] >= WAVE_BLOCK_BUDGET_MS) {
            if (!orphan_reported[i]) {
              orphan_reported[i] = 1;
              uart_puts("[ORPHAN-WAIT] slot=");
              print_int(i);
              uart_puts(" pid=");
              print_int(proc_table[i].pid);
              uart_puts(" name=");
              uart_puts(proc_table[i].name);
              uart_puts(" parent=");
              print_int(proc_table[i].parent_pid);
              uart_puts(" wake_ms=");
              print_int((int)proc_table[i].wake_ms);
              uart_puts(" waited_ms=");
              print_int((int)(now_l - wait_since_ms[i]));
              uart_puts(
                  " -- blocked past the wave budget with no possible waker: "
                  "excluded from the wave-end predicate (the slot is NOT reaped)\n");
            }
            continue;
          }
        }
#endif
        if (proc_table[i].state != PROC_STATE_FREE &&
            proc_table[i].state != PROC_STATE_EXITED &&
            proc_table[i].state != PROC_STATE_ALLOCATED &&
            proc_table[i].state != PROC_STATE_THREAD_DONE) {
          if (proc_table[i].state == PROC_STATE_RUNNING &&
              slot_claimed_only_by_halted_cpus(i)) {
            if (deadclaim_reported < 8) {
              deadclaim_reported++;
              struct db_buf dd;
              dd.n = 0;
              db_s(&dd, "[DEADCLAIM] slot=");
              db_i(&dd, i);
              db_s(&dd, " pid=");
              db_i(&dd, proc_table[i].pid);
              db_s(&dd, " name=");
              db_s(&dd, proc_table[i].name);
              db_s(&dd, " claimed only by halted cpus -- excluded from the "
                        "wave-end predicate (no CPU can run it; the resume path "
                        "halted that CPU)\n");
              db_emit(&dd);
            }
            continue;
          }
          any_alive = 1;
          break;
        }
      }
    }

    if (any_alive && !alive_reported &&
        timer_get_ms() - __atomic_load_n(&sched_last_pick_ms, __ATOMIC_RELAXED) < 2000)
      goto alive_dump_done;
    if (any_alive && !alive_reported) {
      alive_reported = 1;
      {
        uint64_t nowms = timer_get_ms();
        if (alive_last_ms != 0 && nowms - alive_last_ms < 2000)
          goto alive_dump_done;
        alive_last_ms = nowms;
      }
      struct db_buf d;
      d.n = 0;
      uart_puts(
          "[ALIVE-SET] no READY work, yet the scheduler counts live work (the "
          "predicate: anything not FREE/EXITED/ALLOCATED/THREAD_DONE), so no "
          "halt. Live slots:\n");
      for (int i = 0; i < MAX_PROCESSES; i++) {
        int st = proc_table[i].state;
        if (st == PROC_STATE_FREE || st == PROC_STATE_EXITED ||
            st == PROC_STATE_ALLOCATED || st == PROC_STATE_THREAD_DONE)
          continue;
        int claimer = -1;
        for (int c = 0; c < MAX_CPUS; c++)
          if (cpu_current_pids[c] == i)
            claimer = c;
        db_s(&d, "  [ALIVE-SET] slot=");
        db_i(&d, i);
        db_s(&d, " pid=");
        db_i(&d, proc_table[i].pid);
        db_s(&d, " st=");
        db_i(&d, st);
        db_s(&d, " parent=");
        db_i(&d, proc_table[i].parent_pid);
        db_s(&d, " claimed_by=");
        db_i(&d, claimer);
        {
          uint64_t pc48 = proc_table[i].context[31];
          db_s(&d, " pc=");
          db_x(&d, (unsigned long)pc48);
          if (proc_table[i].as && pc48) {
            struct vm_region *rg48 = vm_region_find(proc_table[i].as, pc48);
            if (rg48) {
              int idx48 = (int)(rg48 - proc_table[i].as->regions);
              int lo48 = idx48;
              while (lo48 > 0) {
                struct vm_region *pv48 = &proc_table[i].as->regions[lo48 - 1];
                if (pv48->kind != rg48->kind || (pv48->prot & VM_PROT_WRITE) ||
                    pv48->base + pv48->len != proc_table[i].as->regions[lo48].base)
                  break;
                lo48--;
              }
              db_s(&d, " mod=");
              db_x(&d, (unsigned long)proc_table[i].as->regions[lo48].base);
              db_s(&d, "+");
              db_x(&d, (unsigned long)(pc48 - proc_table[i].as->regions[lo48].base));
            }
          }
        }
        db_s(&d, " ");
        db_s(&d, proc_table[i].name);
        if (st == PROC_STATE_RUNNING && claimer < 0)
          db_s(&d, "  <-- RUNNING with NO cpu on it (stale claim)");
#ifdef __x86_64__
        else if (st == PROC_STATE_RUNNING && claimer >= 0 && claimer < MAX_CPUS) {
          uint32_t cl = (uint32_t)claimer;
          int live_pid = (cpu_locals[cl].current_proc)
                             ? cpu_locals[cl].current_proc->pid
                             : -1;
          if (live_pid != proc_table[i].pid) {
            db_s(&d, "  <-- RUNNING claimed by a cpu that is running pid=");
            db_i(&d, live_pid);
            db_s(&d, " (stale claim)");
          }
        }
#endif
        else if ((st == PROC_STATE_WAIT_SPAWN || st == PROC_STATE_WAIT_CHILD) &&
                 proc_table[i].parent_pid <= 0)
          db_s(&d, "  <-- parked WAIT with no parent to deliver the wake");
        db_s(&d, "\n");
        db_emit(&d);
      }
#ifdef RW_FUTXW
      { extern void futxw_summary(void); futxw_summary(); }
#endif
    }
  alive_dump_done:;

    if (!any_alive) {
      {
        int n_free = 0, n_alloc = 0, n_exit = 0, n_run = 0, n_blk = 0, n_other = 0;
        struct db_buf d2;
        d2.n = 0;
        for (int q = 0; q < MAX_PROCESSES; q++) {
          switch (proc_table[q].state) {
            case PROC_STATE_FREE: n_free++; break;
            case PROC_STATE_ALLOCATED: n_alloc++; break;
            case PROC_STATE_EXITED: n_exit++; break;
            case PROC_STATE_RUNNING: n_run++; break;
            case PROC_STATE_BLOCKED: n_blk++; break;
            default: n_other++; break;
          }
        }
        db_s(&d2, "[HALT-CD] cpu=");
        db_i(&d2, (long)cpu);
        db_s(&d2, " free=");   db_i(&d2, n_free);
        db_s(&d2, " alloc=");  db_i(&d2, n_alloc);
        db_s(&d2, " exited="); db_i(&d2, n_exit);
        db_s(&d2, " running=");db_i(&d2, n_run);
        db_s(&d2, " blocked=");db_i(&d2, n_blk);
        db_s(&d2, " other=");  db_i(&d2, n_other);
        db_s(&d2, " as_col="); db_i(&d2, vm_as_collision_count());
        db_s(&d2, " as_recl="); db_i(&d2, vm_as_reclaim_count());
        db_s(&d2, " as_noas="); db_i(&d2, gb217_noas);
        db_s(&d2, "\n");
        db_emit(&d2);
      }
      set_current_process_pid(cpu, -1);
      vm_arch_restore_kernel();
      spinlock_release_irqrestore(&proc_lock, flags);
      if (cpu == 0) {
        extern void scheduler_finished(void);
        extern void lock_print_counters(void);
        lock_print_counters();
        vm_arch_root_report();
        lock_print_report();
        scheduler_finished();
      } else {
        extern void ext2v_shutdown_all(void);
        ext2v_shutdown_all();
        uart_puts("System halt from CPU ");
        print_int(cpu);
        uart_puts(".\n");
        extern void halt(void);
        halt();
        idle_claim_check();
        while (1) {
          safe_wfi();
        }
      }
      return;
    }

    set_current_process_pid(cpu, -1);
    vm_arch_restore_kernel();
    spinlock_release_irqrestore(&proc_lock, flags);

    if (__atomic_load_n(&rq[cpu].enq_seq, __ATOMIC_SEQ_CST) != enq_seq)
      continue;

    extern void kernel_thread_exit_jump(void);
    kernel_thread_exit_jump();
  }
}

/**
 * Handles process termination. Closes open files and marks the process as
 * EXITED. Triggers a context switch to the next process.
 */
void process_exit(struct trap_frame *tf) {
  struct process *cur = current_process();
  if (!cur)
    return;

  /* GB-173: never leave the evdev owner pointing at a dead process. */
  extern void hb_evdev_owner_clear(struct process *);
  hb_evdev_owner_clear(cur);

  char buf[128];
  int len = 0;
  const char *prefix = "[KERNEL] Process ";
  for (int i = 0; prefix[i]; i++) buf[len++] = prefix[i];

  int val = cur->pid;
  if (val == 0) buf[len++] = '0';
  else {
    char num[10]; int n = 0;
    while (val > 0) { num[n++] = '0' + (val % 10); val /= 10; }
    while (n > 0) buf[len++] = num[--n];
  }

  buf[len++] = ':'; buf[len++] = ' ';
  for (int i = 0; cur->name[i] && i < 32; i++) buf[len++] = cur->name[i];

  const char *suffix = " exited unexpectedly or gracefully.\n";
  for (int i = 0; suffix[i]; i++) buf[len++] = suffix[i];
  buf[len] = '\0';

  uart_puts(buf);

  /* GB-014: name the last user PC we saw trapped, so a program that stops
     silently reports where it got to instead of just its entry point.
     GB-142: also log the exit code (regs[0], raw from SYS_EXIT / exit_group) so a
     normal return 0 and an explicit exit(N) are distinguishable in the serial —
     native and compat alike, both paths land here.  The EXITPC line count is
     unchanged (the code is appended, not a new line). */
  int exit_code = (int)tf->regs[0];
  if (!cur->is_kernel_process) {
    struct kline ku;
    kl_init(&ku);
    kl_s(&ku, "[EXITPC] pid=");
    kl_i(&ku, (long)cur->pid);
    kl_s(&ku, " last_user_pc=");
    kl_hex(&ku, (unsigned long)cur->last_user_pc);
    kl_s(&ku, " code=");
    kl_hex(&ku, (unsigned long)(unsigned int)exit_code);
    kl_s(&ku, "\n");
    kl_emit(&ku);
  }

  int code = exit_code;

  if (cur->is_kernel_process) {
    /* Kernel tasks keep the legacy path: FREE + block release, no groups. */
    uint64_t kflags = spinlock_acquire_irqsave(&proc_lock);
    proc_set_free_locked(cur);
    proc_release_mem_locked(cur);
    spinlock_release_irqrestore(&proc_lock, kflags);
    schedule(tf, 0);
    return;
  }

  struct process *grp = process_group(cur);
  /* Record the exit status in waitpid() layout BEFORE the group becomes
     unreachable: SYS_EXIT passes the raw code in regs[0], so a normal
     exit(42) is delivered to the parent as (42 << 8).  The status lives on
     the anchor PCB, which stays in PROC_STATE_EXITED until the parent
     reaps. */
  {
    extern void linux_ns_on_exit(struct process *grp) __attribute__((weak));
    if (grp && (grp->abi_flags & PROC_FLAG_LINUX_ABI) && linux_ns_on_exit)
      linux_ns_on_exit(grp);
  }
  cur->thread_ret = (uint64_t)code;
  cur->exit_status = (code & 0xff) << 8;

  /* P1 (design section 1): SYS_EXIT keeps exit_group meaning from ANY
     thread.  Mark every other live member THREAD_DONE (clear their
     futex/select records), then wait -- tick-granular and bounded -- for
     their CPU claims to drain: each RUNNING member is preempted once by its
     own tick, parked members hold no claim and die at once.  [Wedged
     siblings: OQ3 -- bounded wait; the existing watchdogs/LOSTWAKE
     machinery stays the safety net.] */
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  /* C1-k4: ONE thread owns a group's exit.  Two threads calling exit_group
     at once each marked the other THREAD_DONE and then waited for the
     other's CPU claim -- both until the drain timeout (P4: services.exe,
     "[THREADS] exit_group claim drain timeout" twice for one group).  The
     loser just leaves its CPU; the owner's drain then completes. */
  if (grp->teardown_done || (grp->exit_owner && grp->exit_owner != cur->pid)) {
    if (cur->state != PROC_STATE_THREAD_DONE && cur->state != PROC_STATE_FREE &&
        cur->state != PROC_STATE_EXITED) {
      cur->state = (cur != grp) ? PROC_STATE_THREAD_DONE : PROC_STATE_EXITED;
      sched_dequeue(cur);
    }
    cur->futex_uaddr = 0;
    cur->wake_ms = 0;
    spinlock_release_irqrestore(&proc_lock, flags);
    schedule(tf, 0);
    return;
  }
  grp->exit_owner = cur->pid;
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *m = &proc_table[i];
    if (m == cur || m->state == PROC_STATE_FREE ||
        m->state == PROC_STATE_EXITED || m->state == PROC_STATE_THREAD_DONE)
      continue;
    if (m->tgid != grp->pid)
      continue;
    m->state = PROC_STATE_THREAD_DONE;
    sched_dequeue(m);
    m->futex_uaddr = 0;
    m->wake_ms = 0;
    proc_clear_wait_stamp(m->pid);
    file_select_forget(m->pid);
    proc_epoll_forget(m->pid);
  }
  grp->live_threads = 0; /* this caller included: the whole group is dead */
  spinlock_release_irqrestore(&proc_lock, flags);

  /* C1-k4: kick the members' CPUs, and bound the drain by time (2 s), not
     by 32 wakeups of this CPU -- a few ms under IPI traffic, while a member
     running in user mode only left at its own tick.  Re-kick every ~50 ms. */
  {
    uint64_t t0 = timer_get_ms(), last = t0;
    group_kick_members(grp, cur);
    while (group_claims_pending(grp, cur)) {
      uint64_t now = timer_get_ms();
      if (now - t0 > 2000) {
        uart_puts("[THREADS] exit_group claim drain timeout, group ");
        print_int(grp->pid);
        uart_puts("\n");
        break;
      }
      if (now - last > 50) {
        last = now;
        group_kick_members(grp, cur);
      }
      safe_wfi();
    }
  }

  group_teardown(grp, (uint64_t)code);

  /* The caller is dead but must NOT free its own slot while still running
     (a concurrent process_create could re-init a PCB whose context
     save_context may still write -- the hazard process_exit avoids with
     EXITED).  Ensure BOTH secondary threads (THREAD_DONE) and the leader
     (EXITED) are unconditionally non-runnable before schedule(tf, 0), even
     if group_teardown() returned early after a racing kill/exit claimed
     teardown_done (prevents resuming user space into glibc _exit's `hlt`). */
  {
    uint64_t dflags = spinlock_acquire_irqsave(&proc_lock);
    cur->futex_uaddr = 0;
    cur->wake_ms = 0;
    if (cur->state != PROC_STATE_THREAD_DONE && cur->state != PROC_STATE_FREE &&
        cur->state != PROC_STATE_EXITED) {
      cur->state = (cur != grp) ? PROC_STATE_THREAD_DONE : PROC_STATE_EXITED;
      sched_dequeue(cur);
    }
    spinlock_release_irqrestore(&proc_lock, dflags);
  }

  schedule(tf, 0);
}

/* cp/ext2w (docs/cp-p8.md stops 8/9): a kernel task runs on a stack inside
 * its own memory block.  kernel_exit used to set the slot FREE, release the
 * block, drop this CPU's claim and re-enable interrupts -- and only then
 * leave the stack.  In that window another CPU could hand the slot and the
 * block to a new process and clear it (process_create zeroes the block) under
 * our live frames, or a tick could push an interrupt frame onto the released
 * stack: measured as CPU0 resuming at rip 0x7009 right after an ext2flush
 * exit, and as two live kernel tasks sharing one stack (the same resume_sp).
 * Now the slot stays EXITED and claimed by this CPU with interrupts off until
 * the CPU is on its scheduler stack; kernel_exit_finish() (start_scheduler,
 * jmp_val 2) drops the claim and releases the block from there. */
static volatile int kexit_pending[MAX_CPUS]; /* slot + 1 of the dying task */

void kernel_exit(void) {
  struct process *cur = current_process();
  interrupts_disable(); /* stays off until kernel_exit_finish */
  if (cur) {
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    cur->state = PROC_STATE_EXITED; /* claimed: no reaper frees it */
    kexit_pending[get_cpuid()] = (int)(cur - proc_table) + 1;
    spinlock_release_irqrestore(&proc_lock, flags); /* IF stays 0 */
  }

  extern void kernel_thread_exit_jump(void);
  kernel_thread_exit_jump();
}

/* On this CPU's scheduler stack, after a kernel task's kernel_exit. */
static void kernel_exit_finish(uint32_t cpu) {
  if (cpu >= MAX_CPUS || !kexit_pending[cpu])
    return;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int k = kexit_pending[cpu] - 1;
  kexit_pending[cpu] = 0;
  set_current_process_pid(cpu, -1);
  vm_arch_restore_kernel(); /* P2.2 (S2): kernel thread ran to exit */
  if (k >= 0 && k < MAX_PROCESSES) {
    struct process *p = &proc_table[k];
    if (p->state == PROC_STATE_EXITED && p->is_kernel_process) {
      proc_release_mem_locked(p);
      p->state = PROC_STATE_FREE;
      proc_clear_slot_hints(p->pid);
    }
  }
  spinlock_release_irqrestore(&proc_lock, flags);
}

/* cp/ext2w: does any process other than slot `self` still exist in a state
 * the wave-end predicate counts (or that may become so)?  The ext2 flusher
 * exits only when nothing else is left, so the halt that follows has a clean
 * cache and the flusher never churns through kernel_exit. */
int process_others_alive(int self) {
  /* C1-k6: a lock-free look first.  "Something is alive" from a racy read
     is always safe to act on (the flusher just keeps running), and in a
     running system it is the answer at the first live slot; only "nothing
     else" -- the flusher's exit -- is confirmed under proc_lock.  It was
     taken 20 times a second by the ext2 flusher, in the P9 profile's
     proc_lock spinners. */
  for (int i = 1; i < MAX_PROCESSES; i++) {
    if (i == self)
      continue;
    int st = __atomic_load_n(&proc_table[i].state, __ATOMIC_RELAXED);
    if (st != PROC_STATE_FREE && st != PROC_STATE_EXITED &&
        st != PROC_STATE_ALLOCATED && st != PROC_STATE_THREAD_DONE)
      return 1;
  }
  int n = 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (int i = 1; i < MAX_PROCESSES; i++) {
    if (i == self)
      continue;
    int st = proc_table[i].state;
    if (st != PROC_STATE_FREE && st != PROC_STATE_EXITED &&
        st != PROC_STATE_ALLOCATED && st != PROC_STATE_THREAD_DONE) {
      n++;
      break;
    }
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return n;
}

/**
 * Force kills a process by its PID from another process.
 */
void process_free(int pid) {
  if (pid < 0 || pid >= MAX_PROCESSES)
    return;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  struct process *p = &proc_table[pid];
  proc_set_free_locked(p);
  proc_release_mem_locked(p);
  spinlock_release_irqrestore(&proc_lock, flags);
  vdisp_on_process_exit(p);
}

/* ---------------------------------------------------------------------------
 * P5 (docs/browser/p5-exec-signals-design.md): signals, kill, env, SIGPIPE.
 * User-pointer discipline (OQ5): every user range routes through
 * process_user_ok() -> P2's vm_touch for v2 processes, the legacy 32 MiB
 * range check for v1.
 * ------------------------------------------------------------------------- */

/* OQ5 shared user-range check.  Returns 0 or -1. */
int process_user_ok(struct process *p, uint64_t va, uint64_t len, int write) {
  if (!p)
    return -1;
  p = process_group(p);
  if (p->as)
    return vm_range_ok(p, va, len, write) == 0 ? 0 : -1;
  if (len == 0)
    return 0;
  if (va < USER_VIRT_BASE || len > USER_REGION_SIZE)
    return -1;
  return (va - USER_VIRT_BASE <= USER_REGION_SIZE - len) ? 0 : -1;
}

/* D6: kill's frozen signal set — anything else is -EINVAL. */
static int sig_known(int sig) {
  switch (sig) {
  case HO_SIGHUP:
  case HO_SIGINT:
  case HO_SIGILL:
  case HO_SIGABRT:
  case HO_SIGBUS:
  case HO_SIGKILL:
  case HO_SIGFPE:
  case HO_SIGUSR1:
  case HO_SIGSEGV:
  case HO_SIGUSR2:
  case HO_SIGPIPE:
  case HO_SIGTERM:
  case HO_SIGCHLD:
    return 1;
  default:
    return 0;
  }
}

/* GB-161: force a CPU back through schedule() so a victim's
   cpu_current_pids claim is dropped.  Vector 0x81 is the reschedule IPI the
   timer broadcasts (0x000C0081); a directed fixed-delivery send uses the same
   vector with the destination in ICR_HIGH.  Self-delivery is the software
   `int $0x81` path arch_yield() uses. */
static void resched_cpu(uint32_t c) {
#ifdef __x86_64__
  if (c == get_cpuid()) {
    __asm__ volatile("int $0x81" ::: "memory");
    return;
  }
  extern void lapic_send_ipi(uint32_t dest_apic_id, uint32_t icr_lo);
  lapic_send_ipi(c, 0x00000081u);
#else
  (void)c;
#endif
}

/* L52: a waker that flips a parked thread READY must not leave it waiting
   for the next 100 Hz tick on a CPU that is idle in `sti; hlt`.  Measured
   (min10, guest, 8 vCPU): a ThreadPool work item queued from a spinning
   thread took 10-30 ms (median 30 ms) to start, and a plain
   Task.Run().Wait() averaged 146 ms -- exactly the tick period times a few.
   The same bytes on the host cost 0 ms.  The woken slot was READY but every
   other CPU was in safe_wfi(), and only the timer's broadcast 0x81 pulled
   them back through schedule().

   Send one directed reschedule IPI to an idle CPU so the woken thread is
   picked in microseconds.  At most one CPU is poked per wake (a wake only
   needs one), and only when it is idle, so a wake storm cannot turn into an
   IPI storm: a busy machine has no idle CPU to poke and behaves as before. */
/* C1-k6 (docs/cp-k6.md §10): an idle CPU that has been sent the reschedule
 * IPI and not yet entered schedule() is not sent another: a burst of wakes
 * used to IPI the same idle CPU (always the lowest-numbered one) once per
 * wake, and every IPI is a VM exit plus a schedule() pass under proc_lock.
 * The flag is cleared at schedule() entry, before the pick reads the run
 * state, so a wake that saw it set is picked by that pass.  The search
 * starts after this CPU, so wakes spread over the idle CPUs. */
static void sched_wake_idle_cpus(int max_kicks) {
  if (!scheduler_started || max_kicks <= 0)
    return;
  if (__atomic_load_n(&sched_total_ready, __ATOMIC_ACQUIRE) == 0)
    return;
#ifdef __x86_64__
  uint32_t self = get_cpuid();
  uint32_t ncpu = smp_init_count();
  if (ncpu == 0 || ncpu > MAX_CPUS) ncpu = MAX_CPUS;
  uint64_t omask = sched_online_mask();
  int kicked = 0;
  for (uint32_t k = 1; k < ncpu && kicked < max_kicks; k++) {
    uint32_t c = (self + k) % ncpu;
    if (!(omask & (1ULL << c)))
      continue;
    if (current_pid_of_cpu(c) < 0) {
      if (__atomic_load_n(&sched_idle_poll[c].polling, __ATOMIC_SEQ_CST)) {
        kicked++;
        continue; /* actively polling rq / sched_total_ready (Dekker-ordered) */
      }
      if (__atomic_exchange_n(&sched_tpc[c].kick_pending, 1, __ATOMIC_SEQ_CST))
        continue; /* that idle CPU is already on its way into schedule() */
      sched_kick_cpu(c);
#ifdef FUTEX_TRACE_CONSOLE
      {
        static int ipi_rows;
        if (ipi_rows < 8) {
          ipi_rows++;
          struct kline ki;
          kl_init(&ki);
          kl_s(&ki, "[IPI] self=");
          kl_i(&ki, (long)self);
          kl_s(&ki, " to=");
          kl_i(&ki, (long)c);
          kl_s(&ki, " t=");
          kl_i(&ki, (long)timer_get_ms());
          kl_c(&ki, '\n');
          kl_emit(&ki);
        }
      }
#endif
      kicked++;
    }
  }
#else
  (void)max_kicks;
#endif
}

void sched_wake_idle_cpu(void) {
  sched_wake_idle_cpus(1);
}

/* Compute the bitmask of AP CPUs (1..ncpu-1) that need a 100 Hz reschedule IPI
 * on this PIT tick: every AP currently running a process (needs preemption /
 * accounting), every AP with local queued work, plus up to `total_rdy` idle APs
 * when global runnable work is queued elsewhere.  Idle APs with no work stay in
 * HLT (zero vintr/EOI/proc_lock/haltpoll wakeup churn). */
uint32_t sched_tick_ipi_compute_mask(uint32_t ncpu, uint32_t total_rdy) {
  if (ncpu <= 1) return 0;
  if (ncpu > MAX_CPUS) ncpu = MAX_CPUS;
  uint32_t target_mask = 0;
  uint32_t idle_kicks = 0;
  for (uint32_t c = 1; c < ncpu; c++) {
    if (__atomic_load_n(&cpu_current_pids[c], __ATOMIC_ACQUIRE) >= 0) {
      target_mask |= (1u << c);
    } else if (__atomic_load_n(&rq[c].nr_running, __ATOMIC_ACQUIRE) > 0) {
      target_mask |= (1u << c);
    } else if (idle_kicks < total_rdy) {
      target_mask |= (1u << c);
      idle_kicks++;
    }
  }
  return target_mask;
}

#ifdef __x86_64__
/* Tickless-idle 0x81 reschedule dispatch called from CPU 0's 100 Hz PIT tick.
 * Sends 0x81 only to busy APs or APs needed for runnable work, with a 2 Hz
 * (every 50 ticks = 500 ms) full broadcast safety sweep for idle heartbeats
 * and deferred CR3 root reaping. */
void sched_tick_ipi_x64(void) {
  static uint32_t sweep_ticks = 0;
  extern void lapic_send_ipi_all_excl_self(uint32_t vector);
  if (!scheduler_started) {
    lapic_send_ipi_all_excl_self(0x81u);
    return;
  }
  if (++sweep_ticks >= 50u) {
    sweep_ticks = 0;
    lapic_send_ipi_all_excl_self(0x81u);
    return;
  }
  uint32_t ncpu = smp_init_count();
  if (ncpu <= 1) return;
  if (ncpu > MAX_CPUS) ncpu = MAX_CPUS;
  uint32_t total_rdy = __atomic_load_n(&sched_total_ready, __ATOMIC_ACQUIRE);
  uint32_t target_mask = sched_tick_ipi_compute_mask(ncpu, total_rdy);
  if (!target_mask)
    return;
  uint32_t all_ap_mask = (ncpu >= 32) ? ~1u : (((1u << ncpu) - 1u) & ~1u);
  if (target_mask == all_ap_mask) {
    lapic_send_ipi_all_excl_self(0x81u);
    return;
  }
  for (uint32_t c = 1; c < ncpu; c++) {
    if (target_mask & (1u << c))
      resched_cpu(c);
  }
}
#endif

/* C1-thr: Linux's kick_process().  A signal for a thread that is RUNNING on
   another CPU in user mode is only noticed at that CPU's next trap -- up to a
   full 10 ms tick for a thread that makes no syscalls (a game's worker loop,
   exactly what wineserver's SIGUSR1 suspend has to stop).  A reschedule IPI
   makes it trap now; the 0x81 handler's schedule()/trap-exit path delivers.
   No-op when the task is not on a CPU (a parked task is woken by the
   park-interrupt path instead). */
void sched_kick_pid_cpu(int pid) {
#ifdef __x86_64__
  if (!scheduler_started || pid <= 0)
    return;
  uint32_t self = get_cpuid();
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    if (c != self && current_pid_of_cpu(c) == pid) {
      resched_cpu(c);
      return;
    }
  }
#else
  (void)pid;
#endif
}

/* The immediate group-kill body (D9's default action / SIGKILL): anchor
 * EXITED with the signal byte in the waitpid status, memory released,
 * sibling threads ended, fds closed.  Never blocks on claims (P1's
 * accepted class: a RUNNING victim is preempted by its own next tick and
 * then falls out of the save set). */
/* C1-k6 (docs/cp-k6.md §3): is `p` a live process for kill(2)?  A group
 * whose LEADER thread has exited (pthread_exit in main) keeps its anchor in
 * THREAD_DONE while other members run; Linux still delivers process-directed
 * signals to that group and SIGKILL kills it (P8 stop 7: the game's main
 * thread gone, its workers parked on a dead wineserver, and the launcher's
 * kill + waitpid never returning).  Caller holds proc_lock. */
static int process_group_alive_locked(const struct process *p) {
  if (!p) return 0;
  if (p->state == PROC_STATE_FREE || p->state == PROC_STATE_EXITED)
    return 0;
  if (p->state == PROC_STATE_THREAD_DONE)
    return !p->is_thread && p->tgid == p->pid && p->live_threads > 0;
  return 1;
}

/* kill(pid, 0)'s existence answer, with the same rule. */
int process_pid_alive(int pid) {
  if (pid <= 0 || pid >= MAX_PROCESSES) return 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  struct process *p = &proc_table[pid];
  int a = process_group_alive_locked(p); /* an exited secondary thread is gone */
  spinlock_release_irqrestore(&proc_lock, flags);
  return a;
}

void process_kill_group_sig(struct process *p, int sig) {
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  if (!process_group_alive_locked(p) || p->teardown_done || p->exit_owner != 0) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return;
  }
  int kpid = p->pid;
  unsigned long kpc = (unsigned long)p->last_user_pc;
  char kname[32];
  int kn = 0;
  for (; kn < 31 && p->name[kn]; kn++)
    kname[kn] = p->name[kn];
  kname[kn] = '\0';
  p->state = PROC_STATE_EXITED;
  sched_dequeue(p);
  p->futex_uaddr = 0;
  p->wake_ms = 0;
  p->wake_us = 0;
  proc_clear_wait_stamp(p->pid);
  file_select_forget(p->pid);
  proc_epoll_forget(p->pid);
  /* Deliver the terminating-signal status (low byte) so a waiting parent
     can reap a kill with a signal-shaped status. */
  p->exit_status = sig & 0x7f;
  /* GB-159: a kill can land while the victim is still executing on another
     CPU.  Freeing its AS here is the [FREERACE] (`freeing root=... while
     cpu=... still translates through it`); the victim then re-enters
     schedule() with as==0, the NOAS guard parks its slot for ever, and no exit
     line is printed.  Mark the teardown done and release the block, but leave
     the AS to the slot-reuse/zombie paths, which free it only once
     process_still_running(i) is false. */
  p->teardown_done = 1;
  process_vfork_release_locked(p); /* C1-thr: a killed vfork child too */
  {
    int block = p->phys_block_idx;
    p->phys_block_idx = -1;
    if (block >= 0)
      frame_block_free(block);
  }
  /* P1: killing a group leader kills the whole group. */
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *m = &proc_table[i];
    if (m == p || m->tgid != p->pid)
      continue;
    if (m->state == PROC_STATE_FREE || m->state == PROC_STATE_EXITED ||
        m->state == PROC_STATE_THREAD_DONE)
      continue;
    m->state = PROC_STATE_THREAD_DONE;
    sched_dequeue(m);
    m->futex_uaddr = 0;
    m->wake_ms = 0;
    m->wake_us = 0;
    proc_clear_wait_stamp(m->pid);
    file_select_forget(m->pid);
    proc_epoll_forget(m->pid);
  }
  p->live_threads = 0;
  /* Reparent orphaned children to nearest living subreaper, or reap dead
     zombies when no subreaper exists. */
  int pd_pids[PDEATH_BATCH];
  uint8_t pd_sigs[PDEATH_BATCH];
  int pd_n = 0;
  reparent_orphans_locked(p, 1, pd_pids, pd_sigs, PDEATH_BATCH, &pd_n);
  /* P5 (D9.4/D5.3): run the unified reap delivery so a parent blocked in
     WAIT_CHILD learns of the death immediately -- the confirmed
     third-party-kill wakeup gap this design closes. */
  reap_deliver_locked(p);
  spinlock_release_irqrestore(&proc_lock, flags);
  deliver_pdeathsig_list(pd_pids, pd_sigs, pd_n);
  poll_notify(); /* wake pidfd poll/epoll and waitid waiters */

  /* GB-161: the anchor is EXITED, but a CPU that was running it still claims
     the pid in cpu_current_pids until its own next trap enters schedule().  If
     that trap never lands (kernel-mode busy-wait, or the pick raced the kill),
     the slot stays st=RUNNING with claimed_by=<cpu> after its [EXITPC] line and
     the deferred AS is never released.  Force those CPUs out now: on the IPI
     they enter schedule(), see EXITED, save nothing, and drop the claim. */
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    if (current_pid_of_cpu((int)c) == kpid)
      resched_cpu(c);
  }
  group_kick_members(p, 0); /* C1-k4: the members' CPUs too */

  /* SEC-9 (security-plan.md #9): close through file_close(), which claims
   * each fd slot atomically under proc_lock.  The old loop snapshotted
   * open_fds[i] and called fs_close_global() outside any lock, so a
   * concurrent teardown (group_teardown on normal exit) or a sibling
   * thread's close() could release the same g_fd twice — double
   * pipe_close/usock_close and ref_count driven below the true count.
   * The claim makes the loser of the race a plain no-op: exactly one
   * release per fd, whichever path wins. */
  for (int i = 0; i < MAX_OPEN_FDS; i++)
    file_close(p, i);
  vdisp_on_process_exit(p);
  {
    extern void linux_ns_on_exit(struct process *grp) __attribute__((weak));
    if (p && (p->abi_flags & PROC_FLAG_LINUX_ABI) && linux_ns_on_exit)
      linux_ns_on_exit(p);
  }
  process_wake_all();

  /* GB-159: the desktop's close path is kill()+waitpid(); it never reaches
     process_exit(), so a closed window's pid produced no exit line at all
     (0 [EXITPC] / 0 "Process N ... exited" for 12 closed windows in the
     GB-046-V3 evidence).  An exit line naming the pid is part of GB-159's
     DoD, so emit the same shape here -- after the lock is dropped and using
     the pid/PC/name copied under it, so a slot reuse cannot change them. */
  struct kline ku;
  kl_init(&ku);
  kl_s(&ku, "[KERNEL] Process ");
  kl_i(&ku, (long)kpid);
  kl_s(&ku, ": ");
  kl_s(&ku, kname);
  kl_s(&ku, " exited (signal ");
  kl_i(&ku, (long)(sig & 0x7f));
  kl_s(&ku, ").\n");
  kl_emit(&ku);
  kl_init(&ku);
  kl_s(&ku, "[EXITPC] pid=");
  kl_i(&ku, (long)kpid);
  kl_s(&ku, " last_user_pc=");
  kl_hex(&ku, kpc);
  kl_s(&ku, " code=");
  kl_hex(&ku, (unsigned long)(sig & 0x7f));
  kl_s(&ku, " killed\n");
  kl_emit(&ku);
}

/* Legacy entry point (existing callers: unit-test cleanup, sysmon/desktop
 * use the kill syscall now): default policy == SIGKILL semantics against
 * the group owning `pid`. */
int process_kill(int pid) {
  if (pid <= 0 || pid >= MAX_PROCESSES)
    return -1;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  struct process *p = &proc_table[pid];
  if (p->state == PROC_STATE_FREE || p->state == PROC_STATE_EXITED ||
      (p->state == PROC_STATE_THREAD_DONE && !process_group_alive_locked(p))) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return -1;
  }
  struct process *grp = process_group(p);
  spinlock_release_irqrestore(&proc_lock, flags);
  process_kill_group_sig(grp, HO_SIGKILL);
  return 0;
}

/* ---------------------------------------------------------------------------
 * P5 S4 (docs/browser/p5-exec-signals-design.md D3): execve marshalling,
 * success-path apply, and the from-thread sibling exit.
 * ------------------------------------------------------------------------- */

/* Byte-wise bounded read of one user NUL-terminated string; every byte
 * range-checked through process_user_ok (constraints: no wide user reads;
 * OQ5 routing).  Writes at most cap-1 bytes + NUL.  Returns the length
 * written (excluding NUL), or -1 on a bad pointer. */
static int exec_read_str(struct process *p, uint64_t va, char *dst, int cap) {
  if (!va || cap < 2)
    return -1;
  int n = 0;
  for (;;) {
    if (n >= cap - 1) {
      dst[cap - 1] = '\0';
      return n; /* truncated */
    }
    if (process_user_ok(p, va + (uint64_t)n, 1, 0) != 0)
      return -1;
    char c = (char)(*(volatile uint8_t *)(va + (uint64_t)n));
    dst[n++] = c;
    if (c == 0)
      return n - 1;
  }
}

int process_read_envp(struct process *p, const char *const *envp, char *dst,
                      int cap, int *count_out) {
  p = process_group(p);
  if (!p || !dst || !count_out || cap <= 0)
    return -1;
  *count_out = 0;
  dst[0] = '\0';
  if (!envp)
    return 0; /* D3.1: envp == NULL = empty environment */
  int pos = 0;
  for (int i = 0; i < HO_EXEC_MAX_ARGS; i++) {
    uint64_t slot = (uint64_t)envp + (uint64_t)i * 8;
    if (process_user_ok(p, slot, 8, 0) != 0)
      return -1; /* bad envp array pointer -> EFAULT */
    uint64_t sp = 0;
    for (int k = 0; k < 8; k++)
      sp |= ((uint64_t)(*(volatile uint8_t *)(slot + (uint64_t)k))) << (8 * k);
    if (sp == 0)
      return 0; /* end of envp */
    /* C1-k5 (C8-game stop 1): an environment that does not fit the blob is
       -2 (the trap layer answers -E2BIG, as Linux does past ARG_MAX).  It
       used to be truncated silently: a P8 launcher's 21-entry/626-byte env
       reached Wine as 512 bytes and Wine died in strlen(NULL). */
    int room = cap - pos;
#ifdef __x86_64__
    if (room < 2)
      return -2;
    int len = exec_read_str(p, sp, dst + pos, room);
    if (len < 0)
      return -1;
    if (len >= room - 1)
      return -2; /* the entry did not fit with its NUL */
#else
    /* ARM: the 512-byte blob truncates, as before (no compat class). */
    if (room < 2)
      return 0;
    int len = exec_read_str(p, sp, dst + pos, room);
    if (len < 0)
      return -1;
    if (len >= room - 1) {
      (*count_out)++;
      return 0;
    }
#endif
    (*count_out)++;
    pos += len + 1; /* keep the NUL separator */
    dst[pos] = '\0';
  }
#ifdef __x86_64__
  return -2; /* more than HO_EXEC_MAX_ARGS entries */
#else
  return 0;
#endif
}

void process_exec_apply(struct process *grp, const char *env, int envc) {
  if (!grp)
    return;
  /* D3.3: caught dispositions -> SIG_DFL, ignored stay ignored; pending
     and delivery state cleared (exec is a fresh program). */
  for (int s = 1; s < HO_SIG_MAX; s++) {
    if (grp->sig_handler[s] != HO_SIG_IGN)
      grp->sig_handler[s] = HO_SIG_DFL;
  }
  grp->sig_pending = 0;
  grp->sig_pending_dir = 0;
  grp->sig_in_handler = 0;
  grp->sig_frame = 0;
  grp->sig_restorer = 0;

  /* D3.1: the new environment.  `env` is a zero-padded kernel buffer of
     `envc` NUL-separated entries (see process_read_envp + the trap-layer
     zero-fill), so the scan cannot run past a real entry. */
  grp->env[0] = '\0';
  grp->envc = 0;
  if (env && envc > 0) {
    int used = 0;
    for (int k = 0; k < envc && used < HO_ENV_LEN - 1; k++) {
      while (used < HO_ENV_LEN - 1 && env[used]) {
        grp->env[used] = env[used];
        used++;
      }
      if (used < HO_ENV_LEN - 1) {
        grp->env[used] = '\0';
        used++;
      }
    }
    grp->env[used] = '\0';
    grp->envc = envc;
  }

  /* D3.2: the FD_CLOEXEC sweep -- close every fd whose mask bit is set,
     keeping the numbers of all others.  No proc_lock held (file_close
     takes the file locks itself).  L55: the mask is a word array, so scan
     words and test bits through the helper (a raw `>> fd` is undefined for
     fd >= 64 and silently lost every CLOEXEC bit past 63). */
  {
    int any = 0;
    for (int w = 0; w < FD_CLOEXEC_WORDS; w++)
      if (grp->fd_cloexec[w]) any = 1;
    if (any) {
      for (int fd = 0; fd < MAX_OPEN_FDS; fd++) {
        if (fd_cloexec_test(grp->fd_cloexec, fd)) {
          file_close(grp, fd); /* no-op -1 when the slot was already empty */
          fd_cloexec_clear(grp->fd_cloexec, fd);
        }
      }
    }
  }
}

void process_exec_terminate_siblings(struct process *grp,
                                     struct process *caller) {
  /* D3.4: the P1 exit_group pattern, minus the teardown -- mark every
     other member THREAD_DONE, then drain their CPU claims (tick-granular,
     bounded; parked members die at once).  The caller survives as the
     new image; the anchor (and the pid the parent knows) is unchanged. */
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *m = &proc_table[i];
    if (m == caller || m->tgid != grp->pid)
      continue;
    if (m->state == PROC_STATE_FREE || m->state == PROC_STATE_EXITED ||
        m->state == PROC_STATE_THREAD_DONE)
      continue;
    m->state = PROC_STATE_THREAD_DONE;
    sched_dequeue(m);
    m->futex_uaddr = 0;
    m->wake_ms = 0;
    proc_clear_wait_stamp(m->pid);
    file_select_forget(m->pid);
    proc_epoll_forget(m->pid);
  }
  grp->live_threads = 1; /* just the caller (the new single image) */
  spinlock_release_irqrestore(&proc_lock, flags);

  group_kick_members(grp, caller); /* C1-k4 */
  for (int waited = 0; group_claims_pending(grp, caller);) {
    if ((waited & 7) == 7)
      group_kick_members(grp, caller);
    if (++waited > 256) {
      uart_puts("[P5] exec sibling claim drain timeout, group ");
      print_int(grp->pid);
      uart_puts("\n");
      break;
    }
    safe_wfi();
  }
}

/* C1-k4: execve from a secondary thread -- Linux de_thread(): the exec'ing
 * thread takes over the leader's pid, so the new image runs with
 * gettid() == getpid() == the pid the parent knows.  Called right after
 * process_exec_terminate_siblings() (every other member is THREAD_DONE and
 * off-CPU, the leader slot included); the caller is running on this CPU.
 * Moves the state Linux keeps for the exec'ing thread into the leader's
 * slot, re-points this CPU's claim at it, and leaves the thread's own slot a
 * THREAD_DONE tombstone (reclaimed like any exited thread).  Returns the PCB
 * that is now current: the leader, or `cur` when it already was the leader.
 * The image itself (registers, FPU, TLS, altstack) is reset by the exec
 * after this, on the returned PCB. */
struct process *process_exec_become_leader(struct process *grp,
                                           struct process *cur) {
  if (!grp || !cur || grp == cur || !cur->is_thread || cur->tgid != grp->pid)
    return cur;
  extern uint64_t linux_compat_sigmask_get(struct process *p);
  extern void linux_compat_sigmask_set(struct process *p, uint64_t mask);
  extern void linux_compat_thr_slot_reset(struct process *)
      __attribute__((weak));
  /* Compat per-thread tables (outside proc_lock: they have their own rules
     and the leader slot is off-CPU and THREAD_DONE). */
  linux_compat_sigmask_set(grp, linux_compat_sigmask_get(cur));
  if (linux_compat_thr_slot_reset)
    linux_compat_thr_slot_reset(grp); /* the old leader's futex/robust state */
  uint32_t cpu = get_cpuid();
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  grp->sig_pending_dir = cur->sig_pending_dir; /* the thread's own pending */
  grp->sig_in_handler = 0;
  grp->sig_frame = 0;
  grp->sig_suspended = 0;
  grp->sig_saved_mask = 0;
  grp->sig_poll_mask_active = 0;
  grp->sig_poll_saved_mask = 0;
  grp->sig_park_kind = 0;
  grp->sig_park_nr = 0;
  grp->sys_entry_pc = cur->sys_entry_pc;
  grp->poll_waiting = 0;
  grp->pw_pipe = 0;
  grp->fault_si_set = 0;
  grp->futex_uaddr = 0;
  grp->wake_ms = 0;
  grp->clear_child_tid = 0;
  grp->tls_base = cur->tls_base;
  for (int i = 0; i < 36; i++)
    grp->context[i] = cur->context[i];
  for (unsigned i = 0; i < sizeof grp->fpu_state / sizeof grp->fpu_state[0]; i++)
    grp->fpu_state[i] = cur->fpu_state[i];
  grp->live_threads = 1;
  grp->state = PROC_STATE_RUNNING;
  sched_dequeue(grp);
  sched_dequeue(cur);
  grp->cpu_affinity = cur->cpu_affinity;
  grp->nice = cur->nice;
  grp->sched_prio = cur->sched_prio;
  if (cur->pdeathsig) {
    grp->pdeathsig = cur->pdeathsig;
    grp->pdeathsig_uid = cur->pdeathsig_uid;
    grp->pdeathsig_gid = cur->pdeathsig_gid;
  }
  /* Children the thread forked belong to the group (Linux: the thread
     group is the parent). */
  for (int i = 1; i < MAX_PROCESSES; i++)
    if (proc_table[i].state != PROC_STATE_FREE &&
        proc_table[i].parent_pid == cur->pid && &proc_table[i] != cur)
      proc_table[i].parent_pid = grp->pid;
  cur->state = PROC_STATE_THREAD_DONE;
  cur->futex_uaddr = 0;
  cur->wake_ms = 0;
  cur->live_threads = 0;
  proc_clear_wait_stamp(cur->pid);
  file_select_forget(cur->pid);
  proc_epoll_forget(cur->pid);
  set_current_process_pid(cpu, grp->pid);
  acct_update_run_pid(cpu, grp->pid, grp->pid);
  spinlock_release_irqrestore(&proc_lock, flags);
  return grp;
}

/* Row 16 completion (D9): process-directed targeting + disposition-based
 * action.  See process.h for the contract. */
int process_signal_directed(int pid, int sig, int directed) {
  /* M6/L32: Linux's own range check.  kill(2)/tgkill(2) answer EINVAL for a
   * number outside 1.._NSIG; within that range the number is VALID for a
   * Linux-ABI target whatever our native frozen set happens to cover.  The
   * previous code applied sig_known() (the NATIVE set, 1/2/4/6..13/15/17)
   * before it even knew the target's ABI, so the compat layer answered
   * -EINVAL for signals a real Linux process receives every day:
   * SIGQUIT(3), SIGTRAP(5), SIGALRM(14), SIGXCPU(24), SIGPWR(30), SIGSYS(31)
   * and every rt number 32..63 unless the target was already known.  Measured
   * consequence: Mono's Boehm GC suspends threads with
   * pthread_kill(thread, SIGPWR=30) (GC_stop_init sets GC_sig_suspend=0x1e,
   * GC_suspend_all aborts on any return other than 0 or ESRCH), so every
   * stop-the-world died with `pthread_kill failed at suspend: errcode= 22`.
   * The native contract is unchanged: sig_known() still gates native targets,
   * below, once the target is resolved. */
  if (sig < 1 || sig >= HO_SIG_MAX)
    return -EINVAL;
  struct process *target = 0;
  /* M2: the exact task, when the signal names one.  A Linux tgkill(tid) must
     run the handler on THAT thread; recording the pending bit only on the
     group anchor delivered it to whichever member trapped next. */
  struct process *task = 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  if (pid > 0 && pid < MAX_PROCESSES) {
    struct process *p = &proc_table[pid];
    if (p->state != PROC_STATE_FREE && p->state != PROC_STATE_EXITED &&
        p->state != PROC_STATE_THREAD_DONE) {
      target = process_group(p);
      task = p;
    } else if (!directed && process_group_alive_locked(p)) {
      /* C1-k6: the leader thread exited but the group lives: kill(2)
         names the PROCESS.  No task -- a member takes it (below). */
      target = p;
    }
  } else if (pid == 0) {
    struct process *cur = current_process();
    if (cur) {
      target = process_group(cur);
      task = cur;
    }
  } else if (pid < -1 && -pid > 0 && -pid < MAX_PROCESSES) {
    /* Group leader -pid (D9.1; kill(-1) keeps "any process" meaning only
       in the existence-check path and is -ESRCH here). */
    struct process *p = &proc_table[-pid];
    if (p->state != PROC_STATE_FREE && p->state != PROC_STATE_EXITED &&
        p->state != PROC_STATE_THREAD_DONE)
      target = process_group(p);
    else if (process_group_alive_locked(p))
      target = p; /* C1-k6: a leader-exited group */
  }
  if (!target) {
    /* M6/L32: the sender's tid does not resolve to a live PCB.  Print the RAW
       slot state so "genuinely gone" (ESRCH is right, and Boehm treats ESRCH
       as skip) is distinguishable from "the slot was recycled" (gen) and from
       "we rejected a live thread". */
    static int miss_rows;
    if (miss_rows < 24) {
      miss_rows++;
      struct process *raw = (pid > 0 && pid < MAX_PROCESSES) ? &proc_table[pid] : 0;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIGIN] miss tid=");
      kl_i(&kl, pid);
      kl_s(&kl, " sig=");
      kl_i(&kl, sig);
      kl_s(&kl, " st=");
      kl_i(&kl, raw ? raw->state : -1);
      kl_s(&kl, " gen=");
      kl_i(&kl, (long)process_slot_seq(pid));
      kl_s(&kl, " -> ESRCH\n");
      kl_emit(&kl);
    }
    spinlock_release_irqrestore(&proc_lock, flags);
    return -ESRCH;
  }
  /* Protect kernel threads and the boot desktop/session root process from
   * external user signals (killing a kernel thread frees its live EL1 stack;
   * killing the desktop root tears down the entire session). */
  if (target->is_kernel_process) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return -EPERM;
  }
  if (g_protected_init_pid > 0 && target->pid == g_protected_init_pid) {
    struct process *snd = current_process();
    if (!snd || process_group(snd) != target) {
      spinlock_release_irqrestore(&proc_lock, flags);
      return -EPERM;
    }
  }
  /* M6/L32: every process-directed signal with a resolved target, with the
     disposition the target actually has.  Boehm's GC treats pthread_kill's
     return as a tri-state (0 / ESRCH / fatal), so the *sigaction* record and
     the state at signal time are what decide whether a failed suspend is our
     errno or Mono's stale list. */
  {
    static int in_rows;
    if (in_rows < SIGTR(60)) {
      in_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIGIN] pid=");
      kl_i(&kl, pid);
      kl_s(&kl, " sig=");
      kl_i(&kl, sig);
      kl_s(&kl, " st=");
      kl_i(&kl, task ? task->state : target->state);
      kl_s(&kl, " h=0x");
      kl_hex(&kl, (unsigned long)target->sig_handler[sig]);
      kl_s(&kl, " abi=");
      kl_i(&kl, (target->abi_flags & PROC_FLAG_LINUX_ABI) ? 1 : 0);
      kl_s(&kl, " kn=");
      kl_i(&kl, sig_known(sig) ? 1 : 0);
      kl_s(&kl, " thr=");
      kl_i(&kl, (task && task->is_thread) ? 1 : 0);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  /* M6/L32: the NATIVE frozen set still decides for a native target (any
   * number sig_known() does not name is -EINVAL, rt or not).  A Linux-ABI
   * target accepts the whole 1..HO_SIG_MAX-1 range, exactly like Linux, which
   * is what lets glibc/Mono receive SIGQUIT/SIGTRAP/SIGALRM/SIGPWR/SIGXCPU
   * and the rt signals (SIGCANCEL 32, SIGSETXID 33, Mono's SIGRTMIN). */
  if (!sig_known(sig) && !(target->abi_flags & PROC_FLAG_LINUX_ABI)) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return -EINVAL;
  }
  uint64_t h = target->sig_handler[sig];
  /* C1-k6 (docs/cp-k6.md §4): Linux queues a BLOCKED signal even when its
     disposition is SIG_DFL (sig_ignored() is false for a blocked signal), so
     a program that blocks SIGCHLD/SIGTERM/SIGUSR1 and reads them from a
     signalfd -- or takes them with sigwaitinfo -- gets them, and is not
     killed.  "Blocked" is complete_signal()'s rule: the named task blocks
     it, or (process-directed) every live thread does.  Such a signal goes
     down the pending path below as if it had a handler; the delivery engine
     applies the default action if it is ever unblocked. */
  int dfl_queue = 0;
  if (h == 0 && sig != HO_SIGKILL && sig != HO_SIGSTOP &&
      (target->abi_flags & PROC_FLAG_LINUX_ABI)) {
    extern uint64_t linux_compat_sigmask_get(struct process *);
    uint64_t bit = 1ull << (sig - 1);
    if ((task && task->is_thread) || (directed && task)) {
      dfl_queue = (linux_compat_sigmask_get(task) & bit) != 0;
    } else {
      dfl_queue = 1;
      for (int i = 1; i < MAX_PROCESSES && dfl_queue; i++) {
        struct process *m = &proc_table[i];
        if (m->tgid != target->pid) continue;
        if (m->state == PROC_STATE_FREE || m->state == PROC_STATE_EXITED ||
            m->state == PROC_STATE_THREAD_DONE)
          continue;
        if (!(linux_compat_sigmask_get(m) & bit)) dfl_queue = 0;
      }
    }
  }
  /* cp P1: a Linux-ABI target's SIG_DFL for SIGCHLD/SIGCONT/SIGURG/SIGWINCH
     is "ignore" (see ho_linux_sig_dfl_ignored), not the kill below. */
  if (h == 0 && !dfl_queue && (target->abi_flags & PROC_FLAG_LINUX_ABI) &&
      ho_linux_sig_dfl_ignored(sig)) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return 0;
  }
  if (sig == HO_SIGKILL || (h == 0 /* SIG_DFL */ && !dfl_queue)) {
    spinlock_release_irqrestore(&proc_lock, flags);
    process_kill_group_sig(target, sig);
    return 0;
  }
  if (h == 1 /* SIG_IGN */) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return 0;
  }
  /* Real handler: record pending + wake a restartable-slice park (D8.3).
   *
   * M6/L46: a signal that names a tid (tgkill/tkill) is THREAD-DIRECTED, and
   * Linux queues it on that task alone -- no other thread of the group can
   * take it, and that includes the group anchor, which is also the main
   * thread.  It therefore goes in sig_pending_dir, not in sig_pending: the
   * latter is the process-directed set that every member may consume, and
   * sharing one word meant a SIGPWR aimed at the main thread was stolen by
   * whichever thread trapped first.  Measured in the tp_starve probe: Boehm
   * planted SIGPWR on pids 1, 3 and 2 (the main thread), a thread created
   * seconds earlier (pid 5, not yet registered with the GC) claimed pid 2's
   * bit, entered GC_suspend_handler_inner with GC_lookup_thread() == NULL and
   * died at VA=0x20; the collector waited for an ack that never came. */
  struct process *pender;
  int kick_pid = 0; /* C1-thr: the member a process-directed signal woke */
  /* `directed` is tgkill/tkill (the caller named a tid).  A kill(2) whose
     pid happens to name a thread is directed too -- a tid selects one task. */
  int thread_directed = (task && task->is_thread) || (directed && task);
  if (thread_directed && (target->abi_flags & PROC_FLAG_LINUX_ABI)) {
    pender = task;
    pender->sig_pending_dir |= (1ull << (sig - 1));
  } else {
    pender = (task && task->is_thread) ? task : target;
    pender->sig_pending |= (1ull << (sig - 1));
  }
  {
    /* C1-k6 round 2: the sender, for signalfd's ssi_pid (0 = the kernel) */
    struct process *snd = current_process();
    struct process *sg = snd ? process_group(snd) : 0;
    pender->sig_sender[sig] = (int16_t)((sg && !snd->is_kernel_process) ? sg->pid : 0);
    /* H4-kglitch (H2-F2): SIGINT is rare (wineserver -k sends one per
       shutdown) and every other signal row's budget is spent before it
       comes, so the 10.5 s ignored SIGINT left no trace.  Its own small
       budget: who sent it to whom, the target's state, mask and handler.
       [SIGINT-D] (linux_compat_thr.c) is the delivery half. */
    if (sig == 2) {
      static int si_rows;
      if (si_rows < 24) {
        si_rows++;
        extern uint64_t linux_compat_sigmask_get(struct process *);
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[SIGINT-S] from=");
        kl_i(&kl, sg ? sg->pid : -1);
        kl_s(&kl, " to=");
        kl_i(&kl, pender->pid);
        kl_s(&kl, " tgid=");
        kl_i(&kl, target->pid);
        kl_s(&kl, " st=");
        kl_i(&kl, pender->state);
        kl_s(&kl, " mask=0x");
        kl_hex(&kl, (unsigned long)linux_compat_sigmask_get(pender));
        kl_s(&kl, " h=0x");
        kl_hex(&kl, (unsigned long)target->sig_handler[sig]);
        kl_s(&kl, " inh=");
        kl_i(&kl, pender->sig_in_handler);
        kl_s(&kl, thread_directed ? " dir\n" : " grp\n");
        kl_emit(&kl);
      }
    }
  }
  /* M6/L45: per-target rows for the two Boehm stop-the-world signals.  The
     global [SIG] rows are capped at 400 and the interesting pids (the pool
     workers created last) never made it into them.  A SIGPWR/SIGXCPU that is
     *sent* is the first half of the handshake; [SGPS]/[SGY] are the other
     halves.  A worker that never appears here was never signalled at all --
     that is Mono's GC list, not our delivery. */
  if (sig == 24 || sig == 30) {
    extern uint64_t linux_compat_sigmask_get(struct process *);
    static uint8_t sgs_rows[MAX_PROCESSES];
    int si = (pender->pid > 0 && pender->pid < MAX_PROCESSES) ? pender->pid : 0;
    /* A stop-the-world signal that lands BLOCKED is never handled, so the
       collector waits for an ack that cannot come: the world stays stopped
       for ever.  Name the thread and its mask -- this is the one shape that
       explains a permanent GC stop with every other row looking healthy. */
    if (si && (linux_compat_sigmask_get(pender) & (1ull << (sig - 1)))) {
      static uint8_t blk_rows[MAX_PROCESSES];
      if (blk_rows[si] < 4) {
        blk_rows[si]++;
        struct kline kb;
        kl_init(&kb);
        kl_s(&kb, "[SIGBLK] pid=");
        kl_i(&kb, pender->pid);
        kl_s(&kb, " sig=");
        kl_i(&kb, sig);
        kl_s(&kb, " st=");
        kl_i(&kb, pender->state);
        kl_s(&kb, " inh=");
        kl_i(&kb, pender->sig_in_handler);
        kl_s(&kb, " mask=");
        kl_hex(&kb, (unsigned long)linux_compat_sigmask_get(pender));
        kl_s(&kb, " -> never handled\n");
        kl_emit(&kb);
      }
    }
    if (si && sgs_rows[si] < 12) {
      sgs_rows[si]++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SGS] pid=");
      kl_i(&kl, pender->pid);
      kl_s(&kl, " sig=");
      kl_i(&kl, sig);
      kl_s(&kl, " st=");
      kl_i(&kl, pender->state);
      kl_s(&kl, " susp=");
      kl_i(&kl, pender->sig_suspended);
      kl_s(&kl, " inh=");
      kl_i(&kl, pender->sig_in_handler);
      kl_s(&kl, " pend=");
      kl_hex(&kl, (unsigned long)(pender->sig_pending | pender->sig_pending_dir));
      kl_s(&kl, " dir=");
      kl_hex(&kl, (unsigned long)pender->sig_pending_dir);
      kl_s(&kl, " mask=");
      kl_hex(&kl, (unsigned long)linux_compat_sigmask_get(pender));
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  {
    /* Every signal a compat program sends or receives is a candidate for "the
       waker never ran": Mono's stop-the-world is a tgkill plus a park, and a
       suspend that is never delivered leaves the suspended thread holding
       whatever locks it had.  Capped, because a spin on signals is noise. */
    static int sig_reports;
    if (sig_reports < SIGTR(400)) {
      sig_reports++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIG] send pid=");
      kl_i(&kl, pender->pid);
      kl_s(&kl, " sig=");
      kl_i(&kl, sig);
      kl_s(&kl, " st=");
      kl_i(&kl, pender->state);
      kl_s(&kl, " futex=");
      kl_hex(&kl, (unsigned long)pender->futex_uaddr);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
  {
    /* L48: a SIGQUIT that lands on a thread whose mask blocks it is never
       delivered, and the dump then simply never starts.  One row at the
       sender names that case instead of leaving it to a theory. */
    if (sig == 3 || (sig >= 34 && sig <= 40)) {
      static int b48_rows;
      uint64_t m48 = linux_compat_sigmask_get(pender);
      if ((m48 & (1ull << (sig - 1))) && b48_rows < 40) {
        b48_rows++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[SIGB] pid=");
        kl_i(&kl, pender->pid);
        kl_s(&kl, " sig=");
        kl_i(&kl, sig);
        kl_s(&kl, " blocked mask=");
        kl_hex(&kl, (unsigned long)m48);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    }
  }
  sig_wake_leader_locked(target, sig);
  /* M2: a compat thread parked in futex must see the signal as EINTR, or a
     stop-the-world tgkill never reaches a parked worker. */
  if (pender->abi_flags & PROC_FLAG_LINUX_ABI) {
    extern void linux_compat_signal_interrupt(struct process *)
        __attribute__((weak));
    if (linux_compat_signal_interrupt) {
      linux_compat_signal_interrupt(pender);
      if (pender != target)
        linux_compat_signal_interrupt(target);
    }
    /* C1-thr: Linux complete_signal().  A PROCESS-directed signal that the
       anchor (main thread) blocks must still wake a member that does not:
       the anchor-only interrupt above left such a member parked until some
       unrelated wake, so kill(pid, sig) to a group whose main thread blocks
       sig (glibc's and Wine's normal shape: the main thread blocks, a
       worker takes it) was never taken.  Wake the first live member whose
       mask lets it through (parked: interrupt it; running: kick its CPU). */
    if (pender == target && !thread_directed) {
      extern int linux_compat_sig_member_wants(struct process *, int)
          __attribute__((weak));
      /* C1-k6: an anchor whose leader thread has exited cannot take it
         either, whatever its mask says. */
      if (linux_compat_sig_member_wants &&
          (target->state == PROC_STATE_THREAD_DONE ||
           !linux_compat_sig_member_wants(target, sig))) {
        for (int i = 1; i < MAX_PROCESSES; i++) {
          struct process *m = &proc_table[i];
          if (m == target || m->tgid != target->pid || !m->is_thread)
            continue;
          if (m->state == PROC_STATE_FREE || m->state == PROC_STATE_EXITED ||
              m->state == PROC_STATE_THREAD_DONE)
            continue;
          if (!linux_compat_sig_member_wants(m, sig))
            continue;
          kick_pid = m->pid;
          if (linux_compat_signal_interrupt)
            linux_compat_signal_interrupt(m);
          break;
        }
      }
    }
    /* L41: a signal that lands on a PARKED thread while that thread has it
       BLOCKED cannot run its handler, and the thread will not park again
       until something else wakes it — so the sender waits for ever.
       Measured shape: Boehm's GC_suspend_thread pthread_kills a parked
       worker with SIGPWR and blocks in sem_wait(&GC_suspend_ack_sem); if
       the worker's mask still blocks SIGPWR, the main thread never returns
       and the game stays stopped after its first frame.  This row names the
       thread and the mask instead of leaving it to guesswork. */
    {
      extern uint64_t linux_compat_sigmask_get(struct process *);
      static int blocked_rows;
      if (blocked_rows < 24 &&
          (pender->state == PROC_STATE_FUTEX ||
           pender->state == PROC_STATE_BLOCKED) &&
          (linux_compat_sigmask_get(pender) & (1ull << (sig - 1)))) {
        blocked_rows++;
        struct kline kb;
        kl_init(&kb);
        kl_s(&kb, "[SIG] blocked pid=");
        kl_i(&kb, pender->pid);
        kl_s(&kb, " sig=");
        kl_i(&kb, sig);
        kl_s(&kb, " st=");
        kl_i(&kb, pender->state);
        kl_s(&kb, " mask=");
        kl_hex(&kb, (unsigned long)linux_compat_sigmask_get(pender));
        kl_c(&kb, '\n');
        kl_emit(&kb);
      }
    }
  }
  __atomic_fetch_add(&pender->sig_gen, 1u, __ATOMIC_RELEASE);
  spinlock_release_irqrestore(&proc_lock, flags);
  /* cp P1: linux_compat_signal_interrupt() above may have turned a parked
     compat thread READY (futex/sleep/suspend park ended by the signal).  Do
     what the futex wake does (L52): poke one idle CPU so it is picked in
     microseconds, not at whatever reschedule happens next.  Measured without
     it (linux_probe tramp_sig T2 + a timing variant): a pthread_kill'd parked
     thread ran its handler ~150 ms after the kill, on base and cp-cpu alike,
     which turned T2's SA_RESTART check into a race against the sender's next
     wake-up.  No-op on a busy machine (no idle CPU to poke). */
  if (pender->abi_flags & PROC_FLAG_LINUX_ABI) {
    sched_wake_idle_cpu();
    sched_kick_pid_cpu(kick_pid > 0 ? kick_pid : pender->pid);
    /* C1-k6: a signalfd reader or poller of this signal (only while some
       signalfd exists). */
    extern void l_signalfd_notify(void) __attribute__((weak));
    if (l_signalfd_notify) l_signalfd_notify();
  }
  return 0;
}

/* kill(2)-shaped front door: process-directed unless the pid happens to name
   a thread of the group (a tid is a legal kill target and selects that task). */
int process_signal(int pid, int sig) {
  return process_signal_directed(pid, sig, 0);
}

/* D10: SIGPIPE for a write to a closed peer.  Returns 1 when the writer's
 * group was killed by the default action (the caller must not return to
 * user space), 0 when the writer survives (ignore/handler; the write still
 * fails -EPIPE). */
int signal_epipe(struct process *grp) {
  if (!grp)
    return 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  if (grp->state == PROC_STATE_FREE || grp->state == PROC_STATE_EXITED ||
      grp->state == PROC_STATE_THREAD_DONE) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return 1; /* already gone; nothing left to write to */
  }
  uint64_t h = grp->sig_handler[HO_SIGPIPE];
  if (h == 0) {
    spinlock_release_irqrestore(&proc_lock, flags);
    process_kill_group_sig(grp, HO_SIGPIPE);
    return 1;
  }
  if (h != 1)
    grp->sig_pending |= (1ull << (HO_SIGPIPE - 1));
  if (h != 1)
    sig_wake_leader_locked(grp, HO_SIGPIPE);
  spinlock_release_irqrestore(&proc_lock, flags);
  return 0;
}

/* Row 83 (D7): validate + store dispositions on the caller's group anchor.
 * act/oldact are kernel mirrors marshalled by the trap layer. */
int process_sigaction(int signum, const struct ho_sigaction *act,
                      struct ho_sigaction *oldact) {
  struct process *cur = current_process();
  if (!cur)
    return -EINVAL;
  struct process *grp = process_group(cur);
  if (signum <= 0 || signum >= HO_SIG_MAX)
    return -EINVAL;
  if (signum == HO_SIGKILL || signum == HO_SIGSTOP)
    return -EINVAL; /* uncatchable / unstoppable (D6) */
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  if (oldact) {
    oldact->sa_handler = grp->sig_handler[signum];
    oldact->sa_mask[0] = 0;
    oldact->sa_mask[1] = 0;
    oldact->sa_flags = 0;
    oldact->sa_restorer = grp->sig_restorer;
  }
  if (act) {
    uint64_t h = act->sa_handler;
    if (h != 0 && h != 1) {
      /* A real handler needs a valid in-region sigreturn trampoline (D7;
         libc's sigaction fills sa_restorer by default). */
      if (act->sa_restorer == 0 ||
          process_user_ok(grp, act->sa_restorer, 4, 0) != 0) {
        spinlock_release_irqrestore(&proc_lock, flags);
        return -EINVAL;
      }
      grp->sig_restorer = act->sa_restorer;
    }
    grp->sig_handler[signum] = h;
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return 0;
}

/* --- P5 S3 (D8): the main-thread signal delivery frame engine -------- */

/* D8.2 frame: built on the target's user stack, 16-byte aligned,
 * immediately below SP.  Saves the full register context + FP/SIMD state
 * and a minimal siginfo.  Only `signo`/`si_*` are ever read from user
 * space in P5 (GLib's handler takes the signal number as an argument);
 * the FP area sits at the 16-byte-aligned offset 320 (fxsave64 / ldp q
 * require it).  848 bytes = 320 header/context + 528 FP image (the ARM
 * FPSIMD format; x64 uses the first 512 of the same area). */
#define HO_SIGFRAME_MAGIC 0x484F5333ULL /* "HOS3" */
struct ho_sigframe {
  uint64_t magic;
  int64_t signo;
  int64_t si_code;   /* 0 = SI_USER; 1 = CLD_EXITED (SIGCHLD, minimal) */
  int64_t si_pid;    /* SIGCHLD: the dead child (else 0) */
  int64_t si_status; /* SIGCHLD: its waitpid status word (else 0) */
  uint64_t regs[30];
  uint64_t lr;     /* x30 at interruption (ARM) / user RSP (x64) */
  uint64_t elr;    /* interrupted PC */
  uint64_t spsr;   /* interrupted flags (ARM SPSR_EL1 / x64 RFLAGS) */
  uint64_t sp;     /* interrupted user SP */
  uint64_t restorer;
  uint64_t fpu[66] __attribute__((aligned(16)));
};
#define HO_SIGFRAME_SIZE 848
/* Layout lock: a size drift silently corrupts handler stacks. */
typedef char ho_sigframe_size_assert[sizeof(struct ho_sigframe) <= HO_SIGFRAME_SIZE ? 1 : -1];

/* D8.8 / disposition-turned-default: run the signal's default action
 * instead of a handler frame.  SIGCHLD's default is ignore (D6). */
static void sig_force_default(struct process *grp, int sig) {
  if (sig == HO_SIGCHLD)
    return;
  process_kill_group_sig(grp, sig);
}

/* D8.8: the frame must fit in the leader's MAPPED stack — a guard hit
 * forces the default action rather than faulting in delivery.  vm_touch
 * must not run under proc_lock, so this is called before the commit. */
static int sig_frame_range_ok(struct process *grp, uint64_t base, uint64_t top) {
  if (base < (uint64_t)USER_VIRT_BASE)
    return 0;
  return process_user_ok(grp, base, top - base, 1) == 0;
}

/* Drop one pending bit (used by the engines' disposition/bounds paths). */
static void sig_drop_pending(struct process *grp, int sig) {
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  grp->sig_pending &= ~(1ull << (sig - 1));
  spinlock_release_irqrestore(&proc_lock, flags);
}

/* D8.4(a): called at every trap exit of the leader to user mode.
 * Returns 1 when a handler frame was planted (the trap will enter the
 * handler instead of returning to the interrupted PC). */
int process_signal_deliver(struct process *grp, struct trap_frame *tf) {
  /* M2: a Linux-ABI group gets a real x86-64 rt_sigframe instead of the HOS3
     frame below, because the guest's restorer is glibc's __restore_rt and its
     handler reads a Linux ucontext_t.  The hook is weak so a tree without
     linux_compat_thr.c still links, and it is only consulted for compat
     processes: the native engine is untouched. */
  extern int linux_compat_signal_deliver(struct process *,
                                         struct trap_frame *)
      __attribute__((weak));
  if (grp && linux_compat_signal_deliver &&
      (grp->abi_flags & PROC_FLAG_LINUX_ABI))
    return linux_compat_signal_deliver(grp, tf);
  if (!grp || grp->is_kernel_process || grp->is_thread || !tf)
    return 0;
#ifdef __x86_64__
  /* CPL3 target only: kernel-mode trap frames (a timer inside a syscall)
     never deliver; delivery happens at the syscall's own exit.  The
     frame-carried user RSP is tf->lr (per-trap, switch-immune). */
  if ((tf->cs & 3) != 3)
    return 0;
  uint64_t user_sp = tf->lr;
#else
  /* EL0t only; SP_EL0 still holds the interrupted user SP (both trap
     exits and the resume tail restore it via arch_set_user_sp). */
  if ((tf->spsr & 0xF) != 0)
    return 0;
  uint64_t user_sp = arch_get_user_sp();
#endif
  /* Pick the lowest deliverable pending signal (no nesting, D8.5). */
  int sig = 0;
  for (int s = 1; s < HO_SIG_MAX; s++) {
    if ((grp->sig_pending & (1ull << (s - 1))) && sig_deliverable(s)) {
      sig = s;
      break;
    }
  }
  if (!sig || grp->sig_in_handler)
    return 0;
  uint64_t handler = grp->sig_handler[sig];
  if (handler == HO_SIG_IGN) {
    sig_drop_pending(grp, sig);
    return 0;
  }
  if (handler == HO_SIG_DFL) {
    sig_drop_pending(grp, sig);
    sig_force_default(grp, sig);
    return 0;
  }
  uint64_t restorer = grp->sig_restorer;
  if (restorer == 0 || process_user_ok(grp, restorer, 4, 0) != 0 ||
      user_sp < (uint64_t)HO_SIGFRAME_SIZE + 32) {
    uart_puts("[KERNEL] signal delivery: no trampoline/SP -> default action\n");
    sig_drop_pending(grp, sig);
    sig_force_default(grp, sig);
    return 0;
  }
  uint64_t base = (user_sp - (uint64_t)HO_SIGFRAME_SIZE - 16) & ~(uint64_t)15;
  if (!sig_frame_range_ok(grp, base, user_sp)) {
    uart_puts("[KERNEL] signal delivery: stack bounds -> default action\n");
    sig_drop_pending(grp, sig);
    sig_force_default(grp, sig);
    return 0;
  }
  /* Commit: only the leader delivers for its group, so no other deliverer
     races this state; pending-set racers lose harmlessly. */
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  if (!(grp->sig_pending & (1ull << (sig - 1))) || grp->sig_in_handler ||
      grp->sig_handler[sig] <= HO_SIG_IGN) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return 0;
  }
  handler = grp->sig_handler[sig];
  restorer = grp->sig_restorer;
  int si_pid = 0, si_status = 0, si_code = 0;
  if (sig == HO_SIGCHLD) {
    si_pid = grp->sig_child_pid;
    si_status = grp->sig_child_status;
    si_code = 1; /* CLD_EXITED (minimal; D11 keeps siginfo fidelity out) */
  }
  grp->sig_pending &= ~(1ull << (sig - 1));
  grp->sig_in_handler = 1;
  grp->sig_frame = base;
  spinlock_release_irqrestore(&proc_lock, flags);

  /* Plant the frame.  The target address space is live at every call
     site: trap exits run in the caller's AS; the resume hook runs after
     vm_arch_switch already installed the resumed AS. */
  struct ho_sigframe *f = (struct ho_sigframe *)base;
  f->magic = HO_SIGFRAME_MAGIC;
  f->signo = sig;
  f->si_code = si_code;
  f->si_pid = si_pid;
  f->si_status = si_status;
  for (int i = 0; i < 30; i++)
    f->regs[i] = tf->regs[i];
  f->lr = tf->lr;
  f->elr = tf->elr;
  f->spsr = tf->spsr;
  f->sp = user_sp;
  f->restorer = restorer;
  /* M6/L63: the frame is user-resident, so the FP image is staged through a
     kernel buffer.  FXSAVE must never take a user operand: a fault on that
     instruction is a kernel-mode #GP that KVM cannot emulate and QEMU answers
     by stopping the whole vCPU (§48.4).  A failure here means the frame is not
     usable -> fall back to the signal's default action. */
  if (arch_fpu_save_user(grp, f->fpu) != 0) {
    uart_puts("[KERNEL] signal delivery: FP image -> default action\n");
    /* Undo the commit above: no frame was planted, so the group must not stay
       flagged in-handler. */
    uint64_t f2 = spinlock_acquire_irqsave(&proc_lock);
    grp->sig_in_handler = 0;
    grp->sig_frame = 0;
    spinlock_release_irqrestore(&proc_lock, f2);
    sig_force_default(grp, sig);
    return 0;
  }

  /* D8.2 handler entry state per arch ABI. */
#ifdef __x86_64__
  uint64_t entry_sp = base - 8;
  *(volatile uint64_t *)entry_sp = restorer; /* handler return address */
  tf->regs[5] = (uint64_t)(int64_t)sig;      /* rdi = signum */
  tf->lr = entry_sp;                         /* iretq RSP slot source */
  tf->elr = handler;
  tf->cs = (grp->abi_flags & PROC_FLAG_LINUX_IA32) ? X64_USER32_CS : 0x1B;
  tf->ss = 0x23;
  tf->spsr |= 0x200; /* RFLAGS.IF: handlers run with IRQs on */
  arch_set_user_sp(entry_sp);
#else
  tf->regs[0] = (uint64_t)(int64_t)sig; /* x0 = signum */
  tf->lr = restorer;                    /* x30 = return into the trampoline */
  tf->elr = handler;
  arch_set_user_sp(base);
#endif
  return 1;
}

/* D8.4(b): the resume boundary (timer-preempt resume of the leader and
 * the restart of a parked slice).  A resume that re-executes a rewound
 * syscall restart delivers only for the restartable slices
 * (select/poll/sleep); blocked pipe/futex/WAIT_* completes at its own
 * trap exit instead (D8.4's documented deferral). */
static int sig_resume_defers(struct process *grp, struct trap_frame *tf) {
  uint64_t at = tf->elr;
#ifdef __x86_64__
  if (at < 2 || process_user_ok(grp, at, 2, 0) != 0)
    return 0;
  const volatile uint8_t *q = (const volatile uint8_t *)at;
  if (grp->abi_flags & PROC_FLAG_LINUX_IA32) {
    if (q[0] != 0xCD || q[1] != 0x80) /* `int $0x80` */
      return 0;
    uint64_t num32 = (uint32_t)tf->regs[0];
    return !(num32 == 82 || num32 == 142 || num32 == 168 || num32 == 309 ||
             num32 == 414 || num32 == 162 || num32 == 267 || num32 == 407);
  }
  if (q[0] != 0x0F || q[1] != 0x05) /* the `syscall` opcode */
    return 0;
  uint64_t num = tf->regs[0]; /* rax */
#else
  if (at < 4 || process_user_ok(grp, at, 4, 0) != 0)
    return 0;
  const volatile uint32_t insn = *(const volatile uint32_t *)at;
  if ((insn & 0xFFE0001Fu) != 0xD4000001u) /* svc #0 */
    return 0;
  uint64_t num = tf->regs[8]; /* x8 */
#endif
  return !(num == SYS_SELECT || num == SYS_POLL || num == SYS_SLEEP);
}

void process_signal_resume_deliver(struct process *p, struct trap_frame *tf) {
  if (!p || p->is_kernel_process || !tf)
    return;
  /* M6/L33: a Linux-ABI THREAD takes its own signals at its resume boundary.
     This used to skip every is_thread PCB, which is why a worker woken from
     futex_wait with -EINTR returned to glibc WITHOUT running Mono's SIGPWR
     handler: glibc re-enters futex_wait before any trap exit can deliver, so
     the suspend was never acked and the collector parked in
     GC_suspend_ack_sem for ever (measured, section 23).  The compat engine
     wants the group ANCHOR (handlers/restorer live there) and plants the
     frame on the resumed thread's context.  Native threads keep the old rule. */
  /* C1-k6 round 2: a relative nanosleep ended by a signal returns the time
     left in `rem` (Linux).  The thread's AS is installed here. */
  if (p->ns_rem_pending) {
    p->ns_rem_pending = 0;
    uint64_t now = timer_get_us();
    uint64_t left = p->ns_rem_deadline > now ? p->ns_rem_deadline - now : 0;
    int64_t ts[2] = {(int64_t)(left / 1000000), (int64_t)(left % 1000000) * 1000};
    if (p->as && vm_touch(p, p->ns_rem_uptr, sizeof ts, 1) == 0)
      (void)vm_kwrite(p, p->ns_rem_uptr, ts, sizeof ts);
    p->ns_rem_uptr = 0;
  }
  struct process *grp = process_group(p);
  if (p->is_thread && !(grp->abi_flags & PROC_FLAG_LINUX_ABI))
    return;
  uint64_t pend = p->sig_pending | p->sig_pending_dir;
  if (p != grp)
    pend |= grp->sig_pending;
  /* C1-thr: a Linux-ABI thread's handlers nest (its mask decides, see
     linux_compat_signal_deliver); the native engine keeps D8.5's rule. */
  if ((p->sig_in_handler && !(grp->abi_flags & PROC_FLAG_LINUX_ABI)) ||
      pend == 0)
    return;
  /* A rewound syscall (l_park: poll/select/read) must NOT get the frame here:
     the frame would consume the pending signal and the restarted syscall
     would then sleep again instead of answering -EINTR.  Its own trap exit
     delivers after the syscall returns -EINTR (Linux's order).
     sig_park_kind 3 is the SA_RESTART case: the PC was deliberately rewound
     over the `syscall`, so the frame MUST be planted here (with the syscall as
     the interrupted PC) and sigreturn re-executes it. */
  if (p->sig_park_kind != 3 && sig_resume_defers(grp, tf))
    return;
  int was_restart = (p->sig_park_kind == 3);
  /* M6/L36: label the frame's provenance for the [SFP] row. */
  {
    extern void linux_compat_sf_src(int) __attribute__((weak));
    if (linux_compat_sf_src)
      linux_compat_sf_src(was_restart ? 2 : 1);
  }
  if (process_signal_deliver(grp, tf)) {
    if (was_restart) p->sig_park_kind = 0;
    static int sd_rows;
    if (sd_rows < SIGTR(24)) {
      sd_rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SIGR] pid=");
      kl_i(&kl, p->pid);
      kl_s(&kl, " grp=");
      kl_i(&kl, grp->pid);
      kl_s(&kl, " ipc=");
      kl_hex(&kl, (unsigned long)tf->elr);
      kl_c(&kl, '\n');
      kl_emit(&kl);
    }
  }
}

/* The trap-exit hook the arch dispatchers call: a return to user mode.  No-op
 * for kernel tasks.
 *
 * M6/L32: a Linux-ABI THREAD takes its own signals.  This hook used to skip
 * every `is_thread` PCB, which is right for the native engine (its frame
 * lives on the leader's stack, and handlers are recorded on the anchor) but
 * wrong for the compat track: Linux delivers tgkill(tid) to THAT thread, and
 * Mono's Boehm GC suspends one thread at a time with pthread_kill(tid,
 * SIGPWR).  Measured: the signal was recorded pending on the thread and then
 * never delivered, so the GC's suspend handler never ran and the collector
 * proceeded without stopping the world (the same window that produces the
 * wild writes).  The compat engine gets the group ANCHOR (handlers and
 * restorer live there) and places the frame on the current thread — exactly
 * the contract process_signal_deliver() documents.  Native threads keep the
 * leader-only rule. */
/* ---- M6/L59: the 5 s thread census ---------------------------------------
 * §45.8 (a 600 s RimWorld run) climbs in live threads and then dies at ~410 s
 * with `waitpid status=11` and no kernel fault row.  Before theorising about
 * that death, three numbers have to exist per sample: how many threads the
 * game's group really has, the high-water mark, and how many VM regions the
 * group owns.  Each pthread is one PCB slot (MAX_PROCESSES 192) plus an 8 MiB
 * stack mmap split into region + guard, so `live` against `regions` and
 * `anon` is the leak test: an exited thread that never frees its stack shows
 * up as regions climbing while live stays flat.
 *
 * Emitted from the boot core's PIT tick (see trap.c) every 5 s, one line per
 * live Linux-ABI group.  `slots` is the whole PCB table (the ceiling is
 * MAX_PROCESSES-1 = 191 shared by every thread and process on the machine),
 * and `hw` is the high-water mark since boot.  This is read-only; vm_as_census
 * copies its numbers out under vm_lock so the scan cannot race a munmap.
 */
#ifdef __x86_64__
static void census_yield_point(void); /* the census task (below) */
#else
static inline void census_yield_point(void) {}
#endif
void rw_thr_sample(void) {
  static int hw[MAX_PROCESSES];
  /* H6-02: was a 4000-row cap per boot, which a 60-minute soak spent by
     minute 40.  Now a bound per sample (5 s): at most 32 groups' rows. */
  int rows = 0;
  int slots_used = 0;
  for (int wi = 0; wi < PROC_HINT_WORDS; wi++) {
    uint64_t m = __atomic_load_n(&proc_live_mask[wi], __ATOMIC_ACQUIRE);
    while (m) {
      int b = __builtin_ctzll(m);
      m &= m - 1;
      int i = (wi << 6) + b;
      if (i > 0 && i < MAX_PROCESSES && proc_table[i].state != PROC_STATE_FREE)
        slots_used++;
    }
  }
  for (int wi = 0; wi < PROC_HINT_WORDS && rows < 32; wi++) {
    uint64_t gm = __atomic_load_n(&proc_live_mask[wi], __ATOMIC_ACQUIRE);
    while (gm && rows < 32) {
      int gb = __builtin_ctzll(gm);
      gm &= gm - 1;
      int i = (wi << 6) + gb;
      if (i <= 0 || i >= MAX_PROCESSES) continue;
      struct process *g = &proc_table[i];
      if (g->is_thread || g->state == PROC_STATE_FREE ||
          g->state == PROC_STATE_THREAD_DONE)
        continue;
      if (!(g->abi_flags & PROC_FLAG_LINUX_ABI))
        continue;
      int live = g->live_threads;
      /* M6/L59: authoritative count of live slots belonging to this group. */
      int gthreads = 0;
      for (int kw = 0; kw < PROC_HINT_WORDS; kw++) {
        uint64_t km = __atomic_load_n(&proc_live_mask[kw], __ATOMIC_ACQUIRE);
        while (km) {
          int kb = __builtin_ctzll(km);
          km &= km - 1;
          int k = (kw << 6) + kb;
          if (k <= 0 || k >= MAX_PROCESSES) continue;
          struct process *q = &proc_table[k];
          if (q->state == PROC_STATE_FREE || q->state == PROC_STATE_THREAD_DONE)
            continue;
          if (q->tgid == g->pid)
            gthreads++;
        }
      }
      if (live < 2 && gthreads < 2)
        continue;
      if (live > hw[i])
        hw[i] = live;
      int nr = 0, anon = 0, stack = 0;
      uint64_t ab = 0, bg = 0, res = 0, pk = 0;
      vm_as_census(g->as, &nr, &anon, &stack, &ab, &bg, &res, &pk);
      rows++;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[THRS] pid=");
      kl_i(&kl, g->pid);
      kl_s(&kl, " live=");
      kl_i(&kl, live);
      kl_s(&kl, " gt=");
      kl_i(&kl, gthreads);
      kl_s(&kl, " hw=");
      kl_i(&kl, hw[i]);
      kl_s(&kl, " slots=");
      kl_i(&kl, slots_used);
      kl_s(&kl, "/");
    kl_i(&kl, MAX_PROCESSES - 1);
    kl_s(&kl, " regs=");
    kl_i(&kl, nr);
    kl_s(&kl, " anon=");
    kl_i(&kl, anon);
    kl_s(&kl, " anon_mib=");
    kl_i(&kl, (long)(ab >> 20));
    kl_s(&kl, " big_mib=");
    kl_i(&kl, (long)(bg >> 20));
    kl_s(&kl, " stk=");
    kl_i(&kl, stack);
    kl_s(&kl, " res_mib=");
    kl_i(&kl, (long)((res * 4) >> 10));
    kl_s(&kl, " pk_mib=");
    kl_i(&kl, (long)((pk * 4) >> 10));
    kl_s(&kl, " ");
    kl_s(&kl, g->name);
      kl_c(&kl, '\n');
      kl_emit(&kl);
      census_yield_point(); /* H7-08: the task gives the CPU to a waiting thread */
    }
  }
  /* L67: one device-state row per sample (not per process), so the block
     layer's state has the same 5 s timeline as the process census. */
  virtio_blk_diag_row();
  /* L75: one forced full re-initialisation per boot with the four-sum
     checksum around it (no-op after the first successful one). */
  virtio_blk_selfcheck();
  /* L75: the block-stress probe runs in its own kernel thread (see
     virtio_blk_stress_start), never from this census. */
}

/* ---- C6-present (docs/cp-present.md): what the threads are waiting in ----
 * Three rows per group, each under the 256-byte kline: [THRW] states,
 * [THRWK] ksys, [THRWT] top threads.
 * Row: run/ready/futex = average threads in that state; blk NR:avg = threads
 * blocked, by the syscall they are in; kern = running threads that were in
 * the kernel at the tick (trap = of those, not in a syscall: faults and
 * interrupts), ksys NR:avg by syscall; top TID:run%/ready%/kern%/trap%(NR=%..). *
 * The frame waits on something serial while the vCPUs are half idle.  Every
 * 10 ms tick (boot core) this samples every Linux-ABI thread: running, ready
 * (runnable, not on a CPU), in a futex, or blocked -- and in which syscall
 * (last_syscall).  Every 5 s one [THRW] row per busy group: the average
 * number of its threads in each state, the top blocking syscalls, and its
 * three threads that ran most (tid:run%/ready%).  Read-only and lock-free:
 * the fields are read racily, which a statistic tolerates. */
#ifdef __x86_64__ /* the hook is the x86_64 PIT tick (arch/x64/trap.c) */
#define CPW_GROUPS 12
#define CPW_NR 10
struct cpw_group {
  int tgid;
  uint32_t run, ready, futex, other;
  struct { int nr; uint32_t n; } blk[CPW_NR];
  uint32_t blk_other;
  /* running threads that were in the kernel at the tick, by last syscall */
  struct { int nr; uint32_t n; } ks[CPW_NR];
  uint32_t kern, ktrap; /* ktrap: in the kernel but not in a syscall (fault, IRQ) */
};
/* per thread: its in-kernel ticks by last syscall, top 4 */
#define CPW_TKS 6
#define CPW_KVECS 8
/* H7-fault round 3 (H7-08): the sampler's window, live (written every tick
 * by the PIT IRQ) and a snapshot taken at the 5 s boundary, which the census
 * task prints outside the interrupt (census_task below). */
struct cpw_state {
  struct cpw_group g[CPW_GROUPS];
  uint16_t run[MAX_PROCESSES], ready[MAX_PROCESSES], kern[MAX_PROCESSES], ktrap[MAX_PROCESSES];
  struct { int16_t nr; uint16_t n; } tks[MAX_PROCESSES][CPW_TKS];
  struct { uint16_t vec; uint16_t n; } ktrap_vecs[CPW_KVECS];
  uint32_t ticks;
};
static struct cpw_state cpw_live, cpw_snap;
static volatile int cpw_snap_ready;
static uint32_t cpw_snap_lost;
#define cpw_g cpw_live.g
#define cpw_run cpw_live.run
#define cpw_ready cpw_live.ready
#define cpw_kern cpw_live.kern
#define cpw_ktrap cpw_live.ktrap
#define cpw_tks cpw_live.tks
#define cpw_ticks cpw_live.ticks

static struct cpw_group *cpw_find(int tgid) {
  for (int i = 0; i < CPW_GROUPS; i++)
    if (cpw_g[i].tgid == tgid) return &cpw_g[i];
  for (int i = 0; i < CPW_GROUPS; i++)
    if (cpw_g[i].tgid == 0) {
      cpw_g[i].tgid = tgid;
      return &cpw_g[i];
    }
  return 0;
}

/* End a row: the newline always fits (a kline is 256 bytes; a row that
 * lost its newline would fuse with the next writer's, which the console
 * probe grades as torn). */
static void cpw_end(struct kline *kl) {
  if (kl->n > (int)sizeof kl->b - 2) kl->n = (int)sizeof kl->b - 2;
  kl_c(kl, '\n');
  kl_emit(kl);
}

static void cpw_pct(struct kline *kl, uint32_t n, uint32_t ticks) {
  /* average threads in a state, two decimals */
  uint32_t v = ticks ? (uint32_t)((uint64_t)n * 100u / ticks) : 0;
  kl_i(kl, (long)(v / 100));
  kl_c(kl, '.');
  if (v % 100 < 10) kl_c(kl, '0');
  kl_i(kl, (long)(v % 100));
}

volatile int cpw_tick_user; /* C1-k7: trap.c sets it: the tick came from user mode */
struct cpw_state;
static void cpw_emit(struct cpw_state *S);
static void cpw_reset(void);
static volatile int census_task_on; /* a task prints the census (census_attach) */
void cp_wait_sample(int emit) {
  cpw_ticks++;
  for (int wi = 0; wi < PROC_HINT_WORDS; wi++) {
    uint64_t m = __atomic_load_n(&proc_live_mask[wi], __ATOMIC_ACQUIRE);
    while (m) {
      int b = __builtin_ctzll(m);
      m &= m - 1;
      int i = (wi << 6) + b;
      if (i <= 0 || i >= MAX_PROCESSES) continue;
      struct process *q = &proc_table[i];
    int st = q->state;
    if (st == PROC_STATE_FREE || st == PROC_STATE_THREAD_DONE || st == PROC_STATE_EXITED ||
        st == PROC_STATE_ALLOCATED)
      continue;
    if (!(q->abi_flags & PROC_FLAG_LINUX_ABI)) continue;
    {
      /* H4-kglitch (H5-05): a periodic waiter away from its clock
         (linux_compat_away.c): what is it doing this tick? */
      extern int away_flagged(int slot);
      extern void away_sample(int slot, int kind, int nr, uint64_t word, uint64_t pc);
      extern void away_ring_note(int slot, int kind, int nr);
      {
        int kind = 'O';
        uint64_t pc = 0;
        if (st == PROC_STATE_RUNNING) {
          int oncpu = -1;
          for (uint32_t c = 0; c < MAX_CPUS; c++)
            if (current_pid_of_cpu(c) == i) {
              oncpu = (int)c;
              break;
            }
          int kin = q->ru_kin_us != 0;
          if (kin && oncpu >= 0 && (uint32_t)oncpu == get_cpuid() && cpw_tick_user) kin = 0;
          if (!kin) {
            kind = 'U';
          } else if (!q->in_sys) {
            kind = 'T';
          } else {
            extern uint64_t watchdog_cpu_rip(uint32_t cpu);
            kind = 'K';
            if (oncpu >= 0) pc = watchdog_cpu_rip((uint32_t)oncpu);
          }
        } else if (st == PROC_STATE_READY) {
          kind = 'R';
        } else if (st == PROC_STATE_FUTEX) {
          kind = 'F';
        } else if (st == PROC_STATE_BLOCKED) {
          kind = 'B';
        }
        away_ring_note(i, kind, (int)q->last_syscall);
        if (away_flagged(i))
          away_sample(i, kind, (int)q->last_syscall, q->futex_uaddr, pc);
      }
    }
    struct cpw_group *g = cpw_find(q->tgid);
    if (!g) continue;
    if (st == PROC_STATE_RUNNING) {
      g->run++;
      if (cpw_run[i] < 0xFFFF) cpw_run[i]++;
      int oncpu = -1;
      for (uint32_t c = 0; c < MAX_CPUS; c++)
        if (current_pid_of_cpu(c) == i) {
          oncpu = (int)c;
          break;
        }
      /* C1-k7: the thread this very tick interrupted in user mode is in
         user mode, although the tick's own entry has just stamped its
         ru_kin_us (every thread on the sampling CPU used to count as kernel
         time); a syscall is told from a fault or an interrupt by the
         thread's own in_sys, not by its CPU's last syscall number (a read,
         nr 0, used to count as a trap, and a table-handled syscall left the
         number behind after it returned). */
      int kin = q->ru_kin_us != 0;
      if (kin && oncpu >= 0 && (uint32_t)oncpu == get_cpuid() && cpw_tick_user)
        kin = 0;
      if (kin && oncpu >= 0 && !q->in_sys) {
        /* in the kernel, but not in a syscall: a fault or an interrupt */
        g->kern++;
        g->ktrap++;
        if (cpw_kern[i] < 0xFFFF) cpw_kern[i]++;
        if (cpw_ktrap[i] < 0xFFFF) cpw_ktrap[i]++;
        extern uint32_t trap_cpu_last_vec(uint32_t cpu);
        uint32_t kv = trap_cpu_last_vec((uint32_t)oncpu);
        int kvi;
        for (kvi = 0; kvi < CPW_KVECS; kvi++) {
          if (cpw_live.ktrap_vecs[kvi].n && cpw_live.ktrap_vecs[kvi].vec == (uint16_t)kv) break;
          if (!cpw_live.ktrap_vecs[kvi].n) {
            cpw_live.ktrap_vecs[kvi].vec = (uint16_t)kv;
            break;
          }
        }
        if (kvi < CPW_KVECS && cpw_live.ktrap_vecs[kvi].n < 0xFFFF)
          cpw_live.ktrap_vecs[kvi].n++;
      } else if (kin) {
        /* in a syscall right now: name it by the syscall */
        g->kern++;
        if (cpw_kern[i] < 0xFFFF) cpw_kern[i]++;
        int nr = (int)q->last_syscall, k;
        for (k = 0; k < CPW_TKS; k++) {
          if (cpw_tks[i][k].n && cpw_tks[i][k].nr == (int16_t)nr) break;
          if (!cpw_tks[i][k].n) {
            cpw_tks[i][k].nr = (int16_t)nr;
            break;
          }
        }
        if (k < CPW_TKS && cpw_tks[i][k].n < 0xFFFF) cpw_tks[i][k].n++;
        for (k = 0; k < CPW_NR; k++) {
          if (g->ks[k].n && g->ks[k].nr == nr) break;
          if (!g->ks[k].n) {
            g->ks[k].nr = nr;
            break;
          }
        }
        if (k < CPW_NR) g->ks[k].n++;
      }
    } else if (st == PROC_STATE_READY) {
      g->ready++;
      if (cpw_ready[i] < 0xFFFF) cpw_ready[i]++;
    } else if (st == PROC_STATE_FUTEX) {
      g->futex++;
    } else if (st == PROC_STATE_BLOCKED) {
      int nr = (int)q->last_syscall, k;
      for (k = 0; k < CPW_NR; k++) {
        if (g->blk[k].n && g->blk[k].nr == nr) break;
        if (!g->blk[k].n) {
          g->blk[k].nr = nr;
          break;
        }
      }
      if (k < CPW_NR) g->blk[k].n++;
      else g->blk_other++;
    } else {
      g->other++;
    }
    }
  }
  if (!emit) return;
  if (census_task_on) {
    /* The census task prints it (no console output in the PIT IRQ). */
    if (!cpw_snap_ready) {
      __builtin_memcpy(&cpw_snap, &cpw_live, sizeof cpw_snap);
      __atomic_store_n(&cpw_snap_ready, 1, __ATOMIC_RELEASE);
    } else {
      cpw_snap_lost++; /* the task has not printed the last one yet */
    }
  } else {
    cpw_emit(&cpw_live);
  }
  cpw_reset();
}

/* Print one window's rows (H6-02: a per-window bound, not a per-boot cap: at
 * most CPW_GROUPS groups, every 5 s, for as long as the session runs). */
static void cpw_emit(struct cpw_state *S) {
#undef cpw_g
#undef cpw_run
#undef cpw_ready
#undef cpw_kern
#undef cpw_ktrap
#undef cpw_tks
#undef cpw_ticks
#define cpw_g S->g
#define cpw_run S->run
#define cpw_ready S->ready
#define cpw_kern S->kern
#define cpw_ktrap S->ktrap
#define cpw_tks S->tks
#define cpw_ticks S->ticks
  for (int gi = 0; gi < CPW_GROUPS; gi++) {
    struct cpw_group *g = &cpw_g[gi];
    if (!g->tgid) continue;
    /* only groups that did something: >= 0.05 threads running or ready */
    if ((g->run + g->ready) * 20u >= cpw_ticks) {
      struct process *lead = (g->tgid > 0 && g->tgid < MAX_PROCESSES) ? &proc_table[g->tgid] : 0;
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[THRW] pid=");
      kl_i(&kl, g->tgid);
      kl_s(&kl, " ticks=");
      kl_i(&kl, (long)cpw_ticks);
      kl_s(&kl, " run=");
      cpw_pct(&kl, g->run, cpw_ticks);
      kl_s(&kl, " ready=");
      cpw_pct(&kl, g->ready, cpw_ticks);
      kl_s(&kl, " futex=");
      cpw_pct(&kl, g->futex, cpw_ticks);
      kl_s(&kl, " blk");
      for (int k = 0; k < CPW_NR; k++) {
        if (!g->blk[k].n) continue;
        kl_c(&kl, ' ');
        kl_i(&kl, g->blk[k].nr);
        kl_c(&kl, ':');
        cpw_pct(&kl, g->blk[k].n, cpw_ticks);
      }
      kl_s(&kl, " kern=");
      cpw_pct(&kl, g->kern, cpw_ticks);
      kl_s(&kl, " trap=");
      cpw_pct(&kl, g->ktrap, cpw_ticks);
      kl_c(&kl, ' ');
      if (lead) kl_s(&kl, lead->name);
      cpw_end(&kl);
      /* row 2: running-in-a-syscall threads by syscall */
      kl_init(&kl);
      kl_s(&kl, "[THRWK] pid=");
      kl_i(&kl, g->tgid);
      kl_s(&kl, " ksys");
      for (int k = 0; k < CPW_NR; k++) {
        if (!g->ks[k].n) continue;
        kl_c(&kl, ' ');
        kl_i(&kl, g->ks[k].nr);
        kl_c(&kl, ':');
        cpw_pct(&kl, g->ks[k].n, cpw_ticks);
      }
      cpw_end(&kl);
      /* row 3: the group's three threads that ran most this window */
      kl_init(&kl);
      kl_s(&kl, "[THRWT] pid=");
      kl_i(&kl, g->tgid);
      kl_s(&kl, " top");
      int used[3] = { 0, 0, 0 };
      for (int t = 0; t < 3; t++) {
        int best = 0;
        for (int i = 1; i < MAX_PROCESSES; i++) {
          if (proc_table[i].tgid != g->tgid || i == used[0] || i == used[1]) continue;
          if (cpw_run[i] + cpw_ready[i] > cpw_run[best] + cpw_ready[best] || !best) best = i;
        }
        if (!best || cpw_run[best] + cpw_ready[best] == 0) break;
        used[t] = best;
        kl_c(&kl, ' ');
        kl_i(&kl, best);
        kl_c(&kl, ':');
        kl_i(&kl, (long)((uint32_t)cpw_run[best] * 100u / cpw_ticks));
        kl_c(&kl, '/');
        kl_i(&kl, (long)((uint32_t)cpw_ready[best] * 100u / cpw_ticks));
        kl_c(&kl, '/');
        kl_i(&kl, (long)((uint32_t)cpw_kern[best] * 100u / cpw_ticks));
        kl_c(&kl, '/');
        kl_i(&kl, (long)((uint32_t)cpw_ktrap[best] * 100u / cpw_ticks));
        /* its syscall ticks by syscall (first four seen), in % of the window */
        for (int k = 0; k < CPW_TKS && k < 4; k++) {
          if (!cpw_tks[best][k].n) continue;
          kl_c(&kl, k ? ',' : '(');
          kl_i(&kl, cpw_tks[best][k].nr);
          kl_c(&kl, '=');
          kl_i(&kl, (long)((uint32_t)cpw_tks[best][k].n * 100u / cpw_ticks));
          if (k == 3 || k == CPW_TKS - 1 || !cpw_tks[best][k + 1].n) kl_c(&kl, ')');
        }
      }
      cpw_end(&kl);
      census_yield_point();
    }
  }
  if (census_task_on) {
    extern void trap_fast_stats_drain(uint64_t *, uint64_t *, uint64_t *, uint64_t *);
    extern uint64_t trap_fast_pid_drain(void) __attribute__((weak));
    extern void kvm_pv_eoi_stats_drain(uint64_t *, uint64_t *);
    uint64_t f228 = 0, f24 = 0, f98 = 0, f16 = 0, fpid = 0, pvf = 0, pvs = 0;
    trap_fast_stats_drain(&f228, &f24, &f98, &f16);
    if (trap_fast_pid_drain) fpid = trap_fast_pid_drain();
    kvm_pv_eoi_stats_drain(&pvf, &pvs);
    uint32_t ktot = 0;
    for (int kvi = 0; kvi < CPW_KVECS; kvi++) ktot += S->ktrap_vecs[kvi].n;
    if (f228 || f24 || f98 || f16 || fpid || pvf || pvs || ktot) {
      struct kline kl;
      kl_init(&kl);
      kl_s(&kl, "[SYSCALL-FAST] f228="); kl_i(&kl, (long)f228);
      kl_s(&kl, " f24="); kl_i(&kl, (long)f24);
      kl_s(&kl, " f98="); kl_i(&kl, (long)f98);
      kl_s(&kl, " f16ns="); kl_i(&kl, (long)f16);
      kl_s(&kl, " fpid="); kl_i(&kl, (long)fpid);
      kl_s(&kl, " pveoi="); kl_i(&kl, (long)pvf);
      kl_c(&kl, '/'); kl_i(&kl, (long)pvs);
      kl_s(&kl, " ktrap=");
      if (!ktot) {
        kl_c(&kl, '0');
      } else {
        int first_kv = 1;
        for (int kvi = 0; kvi < CPW_KVECS; kvi++) {
          if (!S->ktrap_vecs[kvi].n) continue;
          if (!first_kv) kl_c(&kl, ',');
          first_kv = 0;
          kl_hex(&kl, S->ktrap_vecs[kvi].vec);
          kl_c(&kl, ':');
          kl_i(&kl, (long)S->ktrap_vecs[kvi].n);
        }
      }
      cpw_end(&kl);
    }
  }
#undef cpw_g
#undef cpw_run
#undef cpw_ready
#undef cpw_kern
#undef cpw_ktrap
#undef cpw_tks
#undef cpw_ticks
#define cpw_g cpw_live.g
#define cpw_run cpw_live.run
#define cpw_ready cpw_live.ready
#define cpw_kern cpw_live.kern
#define cpw_ktrap cpw_live.ktrap
#define cpw_tks cpw_live.tks
#define cpw_ticks cpw_live.ticks
}

/* Start the next window (PIT IRQ): keep the groups whose leader lives. */
static void cpw_reset(void) {
  for (int gi = 0; gi < CPW_GROUPS; gi++) {
    struct cpw_group *g = &cpw_g[gi];
    int tg = g->tgid;
    /* keep the slot only while its leader lives */
    int alive = tg > 0 && tg < MAX_PROCESSES && proc_table[tg].state != PROC_STATE_FREE &&
                proc_table[tg].tgid == tg;
    for (unsigned b = 0; b < sizeof(*g); b++) ((volatile uint8_t *)g)[b] = 0;
    if (alive) g->tgid = tg;
  }
  for (int i = 0; i < MAX_PROCESSES; i++) {
    cpw_run[i] = cpw_ready[i] = cpw_kern[i] = cpw_ktrap[i] = 0;
    for (int k = 0; k < CPW_TKS; k++) cpw_tks[i][k].n = 0, cpw_tks[i][k].nr = 0;
  }
  for (int kvi = 0; kvi < CPW_KVECS; kvi++)
    cpw_live.ktrap_vecs[kvi].vec = 0, cpw_live.ktrap_vecs[kvi].n = 0;
  cpw_ticks = 0;
}

/* ---- H7-fault round 3 (H7-08): the census task ---------------------------
 * The 5 s census (rw_thr_sample's [THRS] rows, virtio_gpu_health_tick, the
 * [THRW*] rows of cp_wait_sample's window) printed from CPU 0's PIT IRQ:
 * 13-99 ms with interrupts off every 5 s, once 371 ms, nearly all of it
 * console output (a byte is a 16550 port exit, 9-55 us).  The PIT tick still
 * samples; it now only sets census_due (and snapshots the wait window), and
 * a kernel task -- vmzero, see census_attach -- prints, yielding between rows
 * to any READY thread. */
static volatile int census_due;
uint32_t census_task_runs; /* censuses printed outside the IRQ */
static volatile int census_pid = -1;
void census_kick(void) { census_due = 1; }
int census_task_running(void) { return census_task_on; }
static int census_others_ready(int self) {
  (void)self;
  return __atomic_load_n(&sched_total_ready, __ATOMIC_ACQUIRE) > 0;
}
/* Between census rows, on the census task only: a row is 1-7 ms of console
   output and the task is not preempted, so let a READY thread in first. */
static void census_yield_point(void) {
  struct process *me = current_process();
  if (!census_task_on || !me || me->pid != census_pid) return;
  if (census_others_ready(census_pid)) arch_yield();
}
/* The task that prints the census is vmzero (vm.c): it already runs exactly
   while a Linux-ABI process is alive (the only groups the census covers) and
   exits after the last one.  A second always-READY kernel task cost
   linux_probe_hrtimer's L rows 9-10 ms outliers (8 of 9 rows vs 2 of 9). */
void census_attach(int pid) {
  census_pid = pid;
  __atomic_store_n(&census_task_on, 1, __ATOMIC_SEQ_CST);
}
int census_pending(void) {
  return census_due || __atomic_load_n(&cpw_snap_ready, __ATOMIC_ACQUIRE);
}
void census_service(void) {
  if (!census_task_on) return;
  if (__atomic_exchange_n(&census_due, 0, __ATOMIC_ACQ_REL)) {
    rw_thr_sample();
    extern void virtio_gpu_health_tick(void);
    if (virtio_gpu_health_tick) virtio_gpu_health_tick();
    census_task_runs++;
  }
  if (__atomic_load_n(&cpw_snap_ready, __ATOMIC_ACQUIRE)) {
    cpw_emit(&cpw_snap);
    __atomic_store_n(&cpw_snap_ready, 0, __ATOMIC_RELEASE);
  }
}
void census_detach(void) {
  __atomic_store_n(&census_task_on, 0, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&cpw_snap_ready, __ATOMIC_ACQUIRE)) {
    cpw_emit(&cpw_snap);
    cpw_snap_ready = 0;
  }
  census_pid = -1;
}
#endif /* __x86_64__ */

void process_signal_trap_exit(struct trap_frame *tf) {
  struct process *cur = current_process();
  if (!cur || cur->is_kernel_process || !tf)
    return;
  struct process *grp = process_group(cur);
  if (cur->is_thread && !(grp->abi_flags & PROC_FLAG_LINUX_ABI))
    return;
  if (!cur->sig_pending && !cur->sig_pending_dir &&
      (cur == grp || !grp->sig_pending))
    return; /* fast path: nothing to deliver on this thread */
  process_signal_deliver(grp, tf);
}

/* Row 84 (D8.6): restore the interrupted context from the active signal
 * frame, clear sig_in_handler, and re-check pending delivery (the
 * re-check rides the caller's trap exit: the dispatcher calls this, then
 * falls through to the trap-exit hook, which delivers the NEXT pending
 * signal with no nesting).  A stale/no-frame call is the documented
 * defensive -EINVAL and the process continues. */
int process_sigreturn(struct trap_frame *tf) {
  if (!tf)
    return -EINVAL;
  struct process *cur = current_process();
  if (!cur)
    return -EINVAL;
  struct process *grp = process_group(cur);
  uint64_t base = grp->sig_frame;
  if (!grp->sig_in_handler || base == 0) {
    tf->regs[0] = (uint64_t)(int64_t)(-EINVAL);
    return -EINVAL;
  }
  if (process_user_ok(grp, base, HO_SIGFRAME_SIZE, 1) != 0) {
    tf->regs[0] = (uint64_t)(int64_t)(-EINVAL);
    return -EINVAL;
  }
  const struct ho_sigframe *f = (const struct ho_sigframe *)base;
  if (f->magic != HO_SIGFRAME_MAGIC) {
    tf->regs[0] = (uint64_t)(int64_t)(-EINVAL);
    return -EINVAL;
  }
  arch_fpu_restore_user(grp, f->fpu); /* M6/L63: staged; never FXRSTOR a user VA */
  for (int i = 0; i < 30; i++)
    tf->regs[i] = f->regs[i];
  tf->lr = f->lr;
  tf->elr = f->elr;
  tf->spsr = f->spsr;
#ifdef __x86_64__
  tf->cs = (grp->abi_flags & PROC_FLAG_LINUX_IA32) ? X64_USER32_CS : 0x1B;
  tf->ss = 0x23;
  tf->spsr |= 0x200;
#endif
  arch_set_user_sp(f->sp);
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  grp->sig_in_handler = 0;
  grp->sig_frame = 0;
  spinlock_release_irqrestore(&proc_lock, flags);
  /* The re-check of pending delivery is the trap-exit hook (the caller's
     dispatcher runs it right after this returns): a handler that
     SIGRETURNs with another signal pending gets it delivered before the
     interrupted context resumes (D8.6/D8.5). */
  return 0;
}

/* Row 85 (D2): read the environment blob (mirror of sys_readargv; the
 * trap layer validates the user buffer, this does not). */
int sys_readenv(struct process *p, int idx, char *buf, int size) {
  p = process_group(p);
  if (!p)
    return -EINVAL;
  if (idx == -1)
    return p->envc;
  if (idx < 0 || idx >= p->envc)
    return -EINVAL;
  int pos = 0;
  for (int ai = 0; ai < idx; ai++) {
    while (pos < HO_ENV_LEN && p->env[pos])
      pos++;
    if (pos < HO_ENV_LEN)
      pos++; /* skip the NUL */
  }
  int len = 0;
  while (pos + len < HO_ENV_LEN && p->env[pos + len])
    len++;
  if (size <= 0)
    return len;
  int n = len < size - 1 ? len : size - 1;
  for (int i = 0; i < n; i++)
    buf[i] = p->env[pos + i];
  if (n > 0)
    buf[n] = '\0';
  return n;
}

/**
 * Implements the waitpid system call (SYS_WAITPID, 39).
 *
 * arg0: pid — > 0: that specific child leader; 0 or -1: any child of the
 *        caller; < -1: any child (documented divergence: no pgid sets
 *        beyond a group's own pid; WebKit never uses the form).
 * arg1: int *status — filled with the child's exit status in waitpid()
 *        layout: (exit_code & 0xff) << 8 for a normal exit, or the
 *        terminating signal number in the low byte for a killed child.
 * arg2: options — WNOHANG (1) returns 0 immediately when children are
 *        still running instead of blocking; WUNTRACED (2) is accepted and
 *        ignored (no stop states exist); any other bit -> -EINVAL (D5.1).
 *
 * Returns the reaped child's pid, 0 (WNOHANG, children alive), -ECHILD
 * (no children), -EFAULT (bad status pointer), or blocks the caller in
 * PROC_STATE_WAIT_CHILD until a matching child exits.
 *
 * Blocking delivery: the parent's saved context (context[0] = pid return,
 * wait_status_va = the status pointer) is filled by the unified
 * reap_deliver_locked() helper (D5.3) when the child dies -- whether the
 * death is a normal exit or a kill -- exactly like the spawn worker fills
 * context[0].
 */
static int process_wait_common(struct trap_frame *tf, int want_pid,
                               int *status, int options, uint64_t rusage_va);
int process_waitpid(struct trap_frame *tf) {
  return process_wait_common(tf, (int)tf->regs[0], (int *)tf->regs[1],
                             (int)tf->regs[2], 0);
}

/* icewm.md fix log: explicit-argument entry for arches whose syscall args
 * do not sit in the canonical regs[0..3] (x64: rdi/rsi/rdx/r10).  The
 * caller's trap frame is NOT rewritten, so callee-saved user registers
 * (x64 rbx = regs[1]) survive both the immediate and the blocking path. */
int process_wait_args(struct trap_frame *tf, int want_pid, int *status,
                      int options, uint64_t rusage_va) {
  return process_wait_common(tf, want_pid, status, options, rusage_va);
}

/* W2-5 (selfhost): SYS_WAIT4 -- waitpid(2) plus a rusage out-param.
 * Same args/returns as process_waitpid; tf->regs[3] carries the caller's
 * struct rusage out-pointer (canonical ARM position; the x64 handler
 * remaps rdi/rsi/rdx/r10 onto regs[0..3] before calling).  The rusage
 * buffer is validated like the status pointer; on reap it is filled with
 * the child's rusage (see ho_rusage_fill: documented zeros + honest
 * ru_maxrss).  Blocking waits store the rusage pointer in
 * caller->wait4_rusage so reap_deliver_locked() fills it cross-context. */
int process_wait4(struct trap_frame *tf) {
  return process_wait_common(tf, (int)tf->regs[0], (int *)tf->regs[1],
                             (int)tf->regs[2], (uint64_t)tf->regs[3]);
}

/* Shared wait core.  rusage_va != 0 selects wait4 semantics. */
static int process_wait_common(struct trap_frame *tf, int want_pid,
                               int *status, int options, uint64_t rusage_va) {
  int want_rusage = rusage_va != 0;
  struct process *caller = current_process();

  if (!caller)
    return -EINVAL;

  /* D5.1: option validation -- WNOHANG (1) and WUNTRACED (2, accepted
    and ignored: no stop states exist); any other bit -> -EINVAL. */
  if (options & ~(1 | 2))
    return -EINVAL;

  /* P1 (D7): children are parented to the group ANCHOR, so match against
     the caller's group pid -- a thread blocked in waitpid() must see the
     group's children. */
  struct process *grp = process_group(caller);

  /* D5.7/OQ5: a non-NULL status pointer is validated once here (and
     demand-materialized through vm_touch for v2); delivery then writes
     it cross-context.  Bad pointer -> -EFAULT.  W2-5: a non-NULL wait4
     rusage buffer gets the same treatment (144 bytes). */
  if (status && process_user_ok(grp, (uint64_t)status, 4, 1) != 0)
    return -EFAULT;
  if (want_rusage &&
      process_user_ok(grp, rusage_va, (uint64_t)sizeof(struct ho_rusage), 1) != 0)
    return -EFAULT;

  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *p = &proc_table[i];
    if (p->state != PROC_STATE_EXITED || p->is_thread)
      continue;
    if (p->parent_pid != grp->pid)
      continue;
    if (want_pid > 0 && p->pid != want_pid)
      continue;

    /* Found an exited child: reap it. The PCB slot is reused as FREE
       (the physical block was already freed at exit). */
    int child_pid = p->pid;
    int st = p->exit_status;
    struct ho_rusage ru;
    ho_rusage_fill(&ru, p);
    ru_reap_charge_locked(grp, p); /* C1-k5: RUSAGE_CHILDREN */
    sched_dequeue(p);
    p->state = PROC_STATE_FREE;
    proc_clear_slot_hints(p->pid);
    p->exit_status = 0;
    /* GB-159: the child's AS is now deferred out of the exit/kill path.  The
       exiting CPU may still be inside its teardown tail, so free only when no
       CPU claims the pid; otherwise the AS rides the FREE slot until
       process_create_internal releases it before reuse. */
    if (!process_still_running(i))
      proc_release_mem_locked(p);
    spinlock_release_irqrestore(&proc_lock, flags);

    /* The status range was validated at entry (vm_touch for v2, range for
       v1) and we are on the caller's own context: direct write is the P2
       contract ("after vm_touch the kernel reads/writes directly"). */
    if (status)
      *status = st;
    if (want_rusage)
      user_rusage_store(grp, rusage_va, &ru);
    return child_pid;
  }

  /* No exited child matches. Any children still around (running or
     blocked)? */
  int has_child = 0;
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *p = &proc_table[i];
    if (p->state != PROC_STATE_FREE && !p->is_thread &&
        p->parent_pid == grp->pid) {
      has_child = 1;
      break;
    }
  }
  if (!has_child) {
    /* Diagnostic: no reapable child at all.  Name the caller and state the child
       count explicitly, then (for a positive want) show what the wanted slot
       looks like.

       The slot dump used to be gated on `want_pid > 0`, which made the exact case
       measured in probe20 -- caller=57, want=-204, looping 15,858 times -- print
       only the two numbers, so the obvious question ("what does this caller
       actually have?") had no answer in the log.  Fourth instrument on this
       ticket that could not speak at the moment it was needed; the rule is to
       print state, not to confirm a theory.

       `children=0` is the load-bearing field: an ECHILD to a caller with no
       children is POSIX-correct behaviour, so the line now points at the caller
       (a test looping on a wait that can never be satisfied) instead of leaving a
       reader to suspect the kernel.

       ONCE PER PROCESS, not once per call.  A long-lived parent polls waitpid()
       in its main loop (desktop_reap_children() runs every iteration, WNOHANG),
       so "no children left" is its steady state: printing per call produced
       811k lines in a 12-minute ARM T3 run -- 99.97% of the serial -- and the
       UART saturation starved the shell test's console into a false
       "SHELLTEST WATCHDOG: protocol stalled 25 s" FAIL.  The first line per PCB
       carries every field a reader needs; repeats carry none. */
    if (!caller->echild_logged) {
      caller->echild_logged = 1;
      /* GB-082: one record, one lock hold.  This diagnostic used to be a
         sequence of uart_puts/print_int calls; a peer CPU interleaved at a
         call boundary and produced the measured glued line
         `[WAITPID] ECHILD caller=39 PROCTEST.BIN want=[ARRIVED] NL.BIN rc>0`
         (the wanted-slot text landed inside this record).  kline emits the
         whole line in a single uart_puts, so the record cannot be split. */
      struct kline k;
      kl_init(&k);
      kl_s(&k, "[WAITPID] ECHILD caller=");
      kl_i(&k, caller->pid);
      kl_s(&k, " ");
      kl_s(&k, caller->name);
      kl_s(&k, " want=");
      kl_i(&k, want_pid);
      kl_s(&k, " children=0");
      if (want_pid > 0) {
        for (int i = 0; i < MAX_PROCESSES; i++) {
          if (proc_table[i].pid == want_pid) {
            kl_s(&k, " slotstate=");
            kl_i(&k, (int)proc_table[i].state);
            kl_s(&k, " slotparent=");
            kl_i(&k, proc_table[i].parent_pid);
            kl_s(&k, " slotexit=");
            kl_i(&k, proc_table[i].exit_status);
          }
        }
      }
      kl_s(&k, " (further ECHILD diagnostics for this process are suppressed)\n");
      kl_emit(&k);
    }
    spinlock_release_irqrestore(&proc_lock, flags);
    return -ECHILD;
  }
  if (options & 1) { /* WNOHANG */
    spinlock_release_irqrestore(&proc_lock, flags);
    return 0;
  }

  /* Block until a matching child exits. process_exit() delivers the
     result into this saved context and flips us to READY; the syscall
     then resumes in user mode with context[0] as the return value.
     W2-5: want-pid/status are stored EXPLICITLY (not just via the saved
     regs) so reap_deliver_locked() reads canonical slots on BOTH arches
     (x64's scattered register positions never reach this code), and a
     wait4 request parks its rusage pointer in the one-shot
     caller->wait4_rusage field for the delivery to fill. */
  /* The live frame's return register carries the wanted pid too: schedule()
     RE-SAVES the context of a WAIT_CHILD (and of a just-woken READY) caller
     from tf, and on x64 regs[0] is rax = the syscall NUMBER, so the wanted
     pid that reap_deliver_locked() matches on became 39/90 and a parent
     that parked before its child exited was never woken (SH hung after
     `ls`, both desktops).  ARM's x0 already held the pid, which masked it. */
  tf->regs[0] = (uint64_t)(int64_t)want_pid;
  save_context(caller, tf);
  caller->context[0] = (uint64_t)want_pid;
  /* The status pointer rides its own PCB field, never context[1]: on x64
     context[1] is the caller's rbx, which must come back unchanged. */
  caller->wait_status_va = (uint64_t)status;
  if (want_rusage)
    caller->wait4_rusage = rusage_va;
  caller->state = PROC_STATE_WAIT_CHILD;
  spinlock_release_irqrestore(&proc_lock, flags);
  schedule(tf, 0);

  /* Unreachable while blocked: the wake path re-enters user space
     directly, it never returns through this handler. */
  return 0;
}

/* Gate C1/C2: non-blocking waitid probe/reap under proc_lock.
 * which: 0=P_ALL, 1=P_PID, 2=P_PGID.
 * options: WEXITED(4), WNOWAIT(0x01000000).
 * Returns: 1 if an exited matching child was found (reaped unless WNOWAIT),
 *          0 if matching children exist but none have exited yet,
 *         -ECHILD if no matching children exist. */
int process_waitid_try(struct process *caller, int which, int upid,
                       uint32_t pid_seq, int options, int *out_pid,
                       int *out_status, struct ho_rusage *out_ru) {
  if (!caller) return -EINVAL;
  struct process *grp = process_group(caller);
  if (!grp) return -EINVAL;

  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int has_match = 0;
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *p = &proc_table[i];
    if (p->state == PROC_STATE_FREE || p->is_thread)
      continue;
    if (p->parent_pid != grp->pid)
      continue;
    if (which == 1 /* P_PID */) {
      if (p->pid != upid) continue;
      if (pid_seq != 0 && pid_alloc_seq[p->pid] != pid_seq) continue;
    } else if (which == 2 /* P_PGID */) {
      if (p->pid != upid && grp->pid != upid) continue;
    }
    has_match = 1;
    if (p->state == PROC_STATE_EXITED && (options & 4 /* WEXITED */)) {
      if (out_pid) *out_pid = p->pid;
      if (out_status) *out_status = p->exit_status;
      if (out_ru) ho_rusage_fill(out_ru, p);
      if (!(options & 0x01000000 /* WNOWAIT */)) {
        ru_reap_charge_locked(grp, p);
        proc_set_free_locked(p);
        p->exit_status = 0;
        if (!process_still_running(i))
          proc_release_mem_locked(p);
      }
      spinlock_release_irqrestore(&proc_lock, flags);
      return 1;
    }
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return has_match ? 0 : -ECHILD;
}

/**
 * Implements the fork system call. Creates a child process as a copy of the
 * parent. Copies memory, open file descriptors, and CPU context.
 *
 * Returns:
 *   Child PID in the parent, 0 in the child, or -1 on failure.
 */
/* C1-thr: mode 0 = fork(2) (copy the AS); 1 = CLONE_VM|CLONE_VFORK (the
 * child borrows the caller's AS until exec/exit, see process.h); 2 =
 * CLONE_VFORK without CLONE_VM (a copy, but the caller still waits). */
static int process_fork_common(struct trap_frame *tf, int mode);

int process_fork(struct trap_frame *tf) { return process_fork_common(tf, 0); }

int process_fork_vm(struct trap_frame *tf) {
  return process_fork_common(tf, 1);
}

int process_fork_vfork_copy(struct trap_frame *tf);
int process_fork_vfork_copy(struct trap_frame *tf) {
  return process_fork_common(tf, 2);
}

void process_vfork_release_locked(struct process *c) {
  if (!c)
    return;
  if (c->vfork_own_as) {
    /* The child stops translating through the parent's memory: from here
       on `as` is its own (still empty) AS, which exec replaces or the
       slot-reuse path frees. */
    c->as = c->vfork_own_as;
    c->vfork_own_as = 0;
  }
  int pp = c->vfork_parent;
  c->vfork_parent = 0;
  if (pp <= 0 || pp >= MAX_PROCESSES)
    return;
  struct process *par = &proc_table[pp];
  if (par->vfork_child != c->pid)
    return; /* the parent died, or already released */
  par->vfork_child = 0;
  if (par->state == PROC_STATE_BLOCKED) {
    par->wake_ms = 0;
    proc_mark_ready(par);
    sched_wake_idle_cpu();
  }
}

void process_vfork_release(struct process *c) {
  if (!c || (!c->vfork_own_as && !c->vfork_parent))
    return;
  uint64_t f = spinlock_acquire_irqsave(&proc_lock);
  process_vfork_release_locked(c);
  spinlock_release_irqrestore(&proc_lock, f);
}

static int process_fork_common(struct trap_frame *tf, int mode) {
  struct process *parent = current_process();
  if (!parent)
    return -1;
  if (mode == 1 && !process_group(parent)->as)
    return -1; /* a v1 (32 MiB block) process has no AS to lend */

  /* P1 (OQ5, binding): the child is a single-threaded copy of the CALLER.
     A fork from a secondary thread copies the shared group block (identical
     for every member) and keeps the caller's TLS register value, but heap
     past the copied window and other threads' TLS blocks are NOT carried:
     children exec or use leader TLS.  atfork is deferred (P2+). */
  struct process *group = process_group(parent);

  /* P2.4 (S4): a v2 fork takes an address space, a v1 fork a 32 MiB
     block -- pick the matching creation variant. */
  int child_pid = group->as ? process_create_v2() : process_create();
  if (child_pid < 0)
    return -1;
  struct process *child = &proc_table[child_pid];

  /* GB-057 (proc_lock wedge): do the ADDRESS-SPACE CLONE / 32 MiB block
     copy OUTSIDE proc_lock.  The heavy work is the vm_as_clone_into (a
     frame-by-frame copy of every resident private page) / the two kmemcpy
     block copies.  Holding proc_lock with IRQs off across that starves every
     other core that needs proc_lock -- process_create_* / process_fork /
     process_thread_create / schedule all take it first (lock order
     proc_lock -> vm_lock -> frame_lock, §5.5) -- which is exactly the
     7-of-8-CPU proc_lock wedge the intel wave hit.  This is safe:
     - the child is not runnable yet (state != READY) until the end of this
       function, so no other core can observe a half-populated child; the
       create_v2 slot is already reserved,
     - the parent's AS / 32 MiB block is pinned by this synchronous fork (the
       running thread cannot be reaped), and vm_as_clone_into itself works in
       short critical sections under vm_lock and tolerates a shrinking region
       list (it never holds vm_lock across the frame copies). */
  if (mode == 1) {
    /* C1-thr: CLONE_VM|CLONE_VFORK -- no copy.  The child runs in the
       caller's memory (the caller is suspended until the child execs or
       exits); its own fresh AS is parked for that moment. */
    child->vfork_own_as = child->as;
    child->as = group->as;
  } else if (group->as) {
    /* P2.4 (S4, design 5.3/D10): v2 fork clones the group's address
       space into the child's fresh AS (process_create_v2's provisioning):
       resident private pages are copied frame-by-frame, memfd/MAP_SHARED
       pages re-map the same object frames, holes stay holes.  The child
       holds no v1 block (user_phys_base stays 0). */
    /* C1-fork: one bounded row per slow clone (and the first few), so a
       game boot's log shows what each fork cost in the kernel. */
    extern uint64_t timer_get_us(void);
    uint64_t fk_t0 = timer_get_us();
    int fk_rc = vm_as_clone_into(group->as, child->as);
    {
      static int fk_rows;
      uint64_t fk_us = timer_get_us() - fk_t0;
      if (fk_rows < 32 && (fk_us > 20000 || fk_rows < 2)) {
        extern uint64_t vm_clone_stat_batches, vm_clone_stat_max_us;
        fk_rows++;
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[FORKT] pid=");
        kl_i(&kl, (long)group->pid);
        kl_s(&kl, " clone_us=");
        kl_i(&kl, (long)fk_us);
        kl_s(&kl, " regions=");
        kl_i(&kl, (long)group->as->nr);
        kl_s(&kl, " resident=");
        kl_i(&kl, (long)group->as->resident_frames);
        kl_s(&kl, " batches=");
        kl_i(&kl, (long)vm_clone_stat_batches);
        kl_s(&kl, " max_hold_us=");
        kl_i(&kl, (long)vm_clone_stat_max_us);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    }
    if (fk_rc != 0) {
      vm_as_teardown(child->as);
      child->as = 0;
      child->state = PROC_STATE_FREE;
      proc_clear_slot_hints(child->pid);
      uart_puts("[KERNEL] fork: AS clone failed\n");
      return -1;
    }
  } else {
    kmemcpy(phys_to_virt(child->user_phys_base), phys_to_virt(group->user_phys_base),
            USER_INITIAL_CLEAR_SIZE);
    kmemcpy(phys_to_virt(child->user_phys_base + USER_REGION_SIZE - USER_STACK_CLEAR_SIZE),
            phys_to_virt(group->user_phys_base + USER_REGION_SIZE - USER_STACK_CLEAR_SIZE),
            USER_STACK_CLEAR_SIZE);
  }

  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  child->parent_pid = group->pid;
  /* P1 / GB-308 (both sides fixed this): a fork of a Linux-ABI process is a
     Linux-ABI process.  It used to inherit the slot's stale abi_flags (or 0),
     so its syscalls were dispatched as NATIVE ones (measured on cyberpunk: an
     exit_group/exit "Unknown System Call" loop; on main: close(3) became
     SYS_FORK, dup2(33) SYS_FTRUNCATE, execve unknown, grandchildren at pids
     3,4,5).  The FD_CLOEXEC mask is copied below with the fd table
     (fd_cloexec_copy, cp/exec); main's duplicate word loop was dropped. */
  child->abi_flags = group->abi_flags;
  child->oom_score_adj = group->oom_score_adj;
  child->oom_killed = 0;
  child->is_subreaper = 0; /* PR_SET_CHILD_SUBREAPER is not inherited by fork */
  child->pdeathsig = 0;    /* PR_SET_PDEATHSIG is cleared on fork */
  child->pdeathsig_uid = 0;
  child->pdeathsig_gid = 0;

  for (int i = 0; i < 32; i++) {
    child->name[i] = parent->name[i];
  }
  for (int i = 0; i < (int)sizeof child->exe_path; i++)
    child->exe_path[i] = parent->exe_path[i];
  for (int i = 0; i < (int)sizeof child->cwd; i++) {
    child->cwd[i] = group->cwd[i];
  }
  vdisp_inherit(child, group); /* fork keeps the virtual display */

  save_context(child, tf);
  child->context[0] = 0; // x0 = 0 for child
#ifdef __x86_64__
  /* GB-071 (family-B bootstrap, #2): fork gives the child the parent's rdi.  If
     the fork's trap frame was taken in KERNEL mode (cs&3==0) the child starts a
     USER child holding a kernel-origin rdi — one candidate bootstrap.  Report
     only the high-band case, one kline write. */
  if ((tf->cs & 3) == 0 || child->context[5] >= 0x70000000ULL) {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[GB071-FORK] childpid=");
    kl_i(&kl, child->pid);
    kl_s(&kl, " cs=");
    kl_i(&kl, (long)(tf->cs & 3));
    kl_s(&kl, " ctx5=");
    kl_hex(&kl, child->context[5]);
    kl_s(&kl, "\n");
    kl_emit(&kl);
  }
  /* Frame-carried RSP (see save_context): the child inherits the parent's
     user RSP from THIS trap frame, not from the per-CPU slot. */
  child->context[33] = tf->lr;
#else
  child->context[33] = arch_get_user_sp();
#endif

  /* Inherit the fd table.  SNAPSHOT under proc_lock, but take the per-file
   * lock OUTSIDE it: fs_reopen() acquires f->lock, which is now a blocking
   * lock (it guards device I/O in close/truncate), so calling it here would
   * park a proc_lock holder -- the documented proc_lock -> file inversion,
   * and the exact cycle this kernel forbids.  The child is not READY yet, so
   * no other core can observe it, and a concurrent close in the group is
   * still serialised by the snapshot taken under the lock. */
  /* C1-k5: the snapshot IS the child's own table (nothing else can see it
   * yet), so the reopen pass below walks that instead of a 16 KiB copy on the
   * 64 KiB kernel stack. */
  child->num_open_fds = group->num_open_fds;
  for (int i = 0; i < MAX_OPEN_FDS; i++)
    child->open_fds[i] = group->open_fds[i];
  /* C1-k5: fork copies RLIMIT_NOFILE (Linux copy_signal/rlim). */
  child->rlim_nofile_cur = group->rlim_nofile_cur;
  child->rlim_nofile_max = group->rlim_nofile_max;
  /* cp/exec (CROSS-LANE, minimal: fork fd inheritance, not the clone/thread
     path C1-thr owns): fork(2) copies the FD_CLOEXEC flags, so a child that
     then execve()s closes exactly the fds the parent marked -- Wine's forking
     wineserver depends on it.  Without this the mask was reset to empty here
     and every post-fork exec kept its CLOEXEC fds open. */
  fd_cloexec_copy(child->fd_cloexec, group->fd_cloexec);

  /* P1: the child RESUMES in user mode with the caller's TLS register.  The
     design (see the OQ5 note above: "keeps the caller's TLS register value")
     needs this assignment: process_create_v2() zeroes tls_base, and every
     resume path installs p->tls_base into TPIDR_EL0/IA32_FS_BASE
     (restore_context).  Without it the child resumes with a NULL TLS base and
     the FIRST __thread access faults at a tiny VA -- measured: SQLTEST's
     forked child died in libc pthread_self() reading tp_self at VA=0x18, so
     the cross-process record-lock check saw SIGSEGV instead of SQLITE_BUSY.
     exec re-zeroes it (program_loader), which is right: crt0 re-installs. */
#ifndef __x86_64__
  /* On AArch64, glibc/ld.so writes TPIDR_EL0 directly at EL0 without a
     syscall, so parent->tls_base may still be stale if parent hasn't been
     preempted yet before fork().  Capture the live hardware register now. */
  if (!parent->is_kernel_process && parent == current_process())
    parent->tls_base = tls_read_live();
#endif
  child->tls_base = parent->tls_base;
  /* cp P1: Linux fork copies the caller's GS base too (copy_thread). */
  child->gs_base = parent->gs_base;
  child->cpu_affinity = parent->cpu_affinity;
  child->nice = parent->nice;
  child->sched_prio = parent->sched_prio;
  child->rq_cpu = -1;
  child->last_cpu = -1;
  child->rq_prev = -1;
  child->rq_next = -1;
  child->enqueued_epoch = 0;

  /* Child inherits the parent's heap top and anonymous mappings (like the
     data segment: fork shares the address-space layout, exec re-sets it). */
  child->heap_brk = group->heap_brk;
  child->anon_map_count = group->anon_map_count;
  if (child->anon_map_count > USER_ANON_MAX_REGS)
    child->anon_map_count = USER_ANON_MAX_REGS;
  for (int i = 0; i < child->anon_map_count; i++) {
    child->anon_maps[i].addr = group->anon_maps[i].addr;
    child->anon_maps[i].len = group->anon_maps[i].len;
  }

  spinlock_release_irqrestore(&proc_lock, flags);

  /* Now the per-file references, with no proc_lock held (see above). */
  for (int i = 0; i < MAX_OPEN_FDS; i++)
    if (child->open_fds[i] != -1)
      fs_reopen(child->open_fds[i]);

  /* cp/sys: a Linux-ABI child stays a Linux-ABI process (its syscalls must
     keep reaching the compat table), and the compat layer copies what Linux
     fork() inherits -- dispositions, mask, altstack -- and applies the
     clone(CLONE_CHILD_SETTID/CLEARTID) words glibc's fork() passes.  Done
     before READY so the child never runs without it.  Weak: absent compat
     layer, nothing happens. */
  {
    extern void linux_compat_fork_child(struct process *parent,
                                        struct process *child)
        __attribute__((weak));
    child->abi_flags = group->abi_flags;
    child->ia32_tls_desc[0] = parent->ia32_tls_desc[0];
    child->ia32_tls_desc[1] = parent->ia32_tls_desc[1];
    child->ia32_tls_desc[2] = parent->ia32_tls_desc[2];
    child->ia32_tls_base[0] = parent->ia32_tls_base[0];
    child->ia32_tls_base[1] = parent->ia32_tls_base[1];
    child->ia32_tls_base[2] = parent->ia32_tls_base[2];
    child->ia32_gs = parent->ia32_gs;
    child->ia32_fs = parent->ia32_fs;
    child->ia32_gs_base = parent->ia32_gs_base;
    child->ia32_brk_base = group->ia32_brk_base;
  child->oom_score_adj = group->oom_score_adj;
  child->oom_killed = 0;
  child->is_subreaper = 0;
  child->pdeathsig = 0;
  child->pdeathsig_uid = 0;
  child->pdeathsig_gid = 0;
    if ((group->abi_flags & PROC_FLAG_LINUX_ABI) && linux_compat_fork_child)
      linux_compat_fork_child(parent, child);
  }

  /* Last transition under proc_lock so the scheduler cannot pick the child up
   * before its fd references exist. */
  flags = spinlock_acquire_irqsave(&proc_lock);
  if (mode != 0) {
    /* C1-thr: link before the child can run, so an exit or exec that comes
       before the caller parks still finds (and releases) it. */
    child->vfork_parent = parent->pid;
    parent->vfork_child = child->pid;
    parent->vfork_ret = child->pid;
  }
  proc_mark_ready(child);
  spinlock_release_irqrestore(&proc_lock, flags);
  /* L52: pthread_create's waiter blocks on a semaphore for this child's
     first schedule; without a poke that is a full tick (measured 9 ms). */
  sched_wake_idle_cpu();
  return child_pid;
}

/**
 * Puts the current process into a BLOCKED state and yields the CPU.
 */
void process_sleep(void) {
  lock_audit_block_point("process_sleep");
  uint32_t cpu = get_cpuid();
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int pid = cpu_current_pids[cpu];
  if (pid >= 0) {
    proc_table[pid].state = PROC_STATE_BLOCKED;
    spinlock_release_irqrestore(&proc_lock, flags);
    arch_yield();
  } else {
    // If there is no current process (e.g. during early boot), just WFI
    spinlock_release_irqrestore(&proc_lock, flags);
    idle_claim_check();
    safe_wfi();
  }
}

/* H7-fault round 3: a kernel task (vmzero) leaves the run queue for `ms`:
 * BLOCKED with a deadline, which schedule() covers with a one-shot and
 * process_check_sleeping ends.  An always-READY kernel task cost every idle
 * CPU a switch through it (thrstorm T2 rounds). */
void process_nap_ms(uint32_t ms) {
  uint32_t cpu = get_cpuid();
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int pid = cpu_current_pids[cpu];
  if (pid >= 0) {
    proc_set_deadline_us(&proc_table[pid],
                         timer_get_us() + (uint64_t)ms * 1000ULL);
    proc_table[pid].state = PROC_STATE_BLOCKED;
    spinlock_release_irqrestore(&proc_lock, flags);
    arch_yield();
  } else {
    spinlock_release_irqrestore(&proc_lock, flags);
    safe_wfi();
  }
}

/**
 * Wakes up a blocked process, marking it as READY.
 */
void process_wakeup(int pid) {
  if (pid < 0 || pid >= MAX_PROCESSES)
    return;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int woke = 0;
  if (proc_table[pid].state == PROC_STATE_BLOCKED) {
    proc_mark_ready(&proc_table[pid]);
    woke = 1;
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  if (woke)
    sched_wake_sync(pid); /* C1-k6 round 2 */
}

/* Batched wakeup for multi-waiter primitives (e.g., ntsync): flips every
 * BLOCKED pid in `m` to READY under one proc_lock hold and immediately wakes
 * idle CPUs (no 30 us sync-wake one-shot delay for cross-core worker bursts). */
void process_wakeup_mask(const struct pid_mask *m) {
  if (!m)
    return;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int woke = 0;
  for (int wi = 0; wi < PID_MASK_WORDS; wi++) {
    uint64_t x = m->w[wi];
    while (x) {
      int pid = (wi << 6) + __builtin_ctzll(x);
      x &= x - 1;
      if (pid > 0 && pid < MAX_PROCESSES &&
          proc_table[pid].state == PROC_STATE_BLOCKED) {
        proc_mark_ready(&proc_table[pid]);
        woke++;
      }
    }
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  if (woke > 0)
    (void)sched_kick_idle_cpus(woke);
}

/* C1-k4: poll/select/epoll_wait wakeups (see process.h).  Pollers used to
 * re-scan in 10 ms slices with nothing waking them, so every request a
 * single-threaded event loop (wineserver) served from an idle wait paid up
 * to 10 ms; now the scan is re-run as soon as any pipe / AF_UNIX / eventfd
 * changes state.  The mask is guarded by proc_lock; the sequence word is the
 * lock-free half of the Dekker pair. */
static volatile uint64_t poll_event_seq;
static struct pid_mask poll_waiters;

uint64_t poll_seq_snapshot(void) {
  return __atomic_load_n(&poll_event_seq, __ATOMIC_SEQ_CST);
}

int poll_park_locked(struct process *p, uint64_t seen) {
  return poll_park_bloom_locked(p, seen, ~0ull);
}

/* C1-k6 round 2: park as a poller woken only by notifications whose key
   meets `bloom` (and by every keyless one). */
int poll_park_bloom_locked(struct process *p, uint64_t seen, uint64_t bloom) {
  if (!p || p->pid <= 0 || p->pid >= MAX_PROCESSES)
    return 0;
  p->poll_bloom = bloom;
  /* C1-k7: the filter before the bit, for poll_notify_bits' lock-free look
     (a no-op on x86's TSO; ordered on ARM) */
  __atomic_thread_fence(__ATOMIC_RELEASE);
  pid_mask_set(&poll_waiters, p->pid);
  p->poll_waiting = 1;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (__atomic_load_n(&poll_event_seq, __ATOMIC_SEQ_CST) != seen) {
    p->poll_waiting = 0; /* the bit may stay: poll_waiting gates every wake */
    return 1;
  }
  return 0;
}

/* C1-k4: a backend committed a park (BLOCKED + its wait-mask bit) but the
 * caller decided to return instead (a vectored read/write that already moved
 * bytes).  Undo the state so the thread does not run on marked BLOCKED; a
 * stale mask bit can only cause one spurious, re-checked wake later. */
void process_cancel_park(struct process *p) {
  if (!p)
    return;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  if (p->state == PROC_STATE_BLOCKED) {
    p->state = PROC_STATE_RUNNING;
    p->wake_ms = 0;
    p->wake_us = 0;
    p->poll_waiting = 0;
    proc_clear_wait_stamp(p->pid);
  }
  file_select_forget(p->pid);
  spinlock_release_irqrestore(&proc_lock, flags);
}

void poll_unpark(struct process *p) {
  if (p)
    p->poll_waiting = 0;
}

/* C1-k6 round 2 (docs/cp-k6.md §12): wake the pollers whose key filter
 * meets `bits` (~0 = all), and tell the epoll sets (their next wait
 * rescans only the entries those keys name).  The sequence word moves for
 * every notification, keyed or not, so the park-vs-event race is the one
 * C1-k4 closed. */
static void poll_notify_bits(uint64_t bits) {
  __atomic_fetch_add(&poll_event_seq, 1, __ATOMIC_SEQ_CST);
  {
    extern void lt_epoll_pend_bits(uint64_t bits) __attribute__((weak));
    if (lt_epoll_pend_bits) lt_epoll_pend_bits(bits);
  }
  /* C1-k7 (docs/cp-k7.md §5): look for a parked poller whose filter has
     these keys before taking proc_lock.  Every pipe write (each wineserver
     reply) notified, and with any poller parked anywhere in the system (the
     X server, the wineserver itself) it took proc_lock to find that none of
     them cared.  The look is the other half of poll_park_bloom_locked's
     Dekker pair: the parker stores its filter and its bit, fences, then
     reads the sequence this function has already moved, so either it sees
     the new sequence and does not sleep, or this look sees its bit and
     filter. */
  int any = 0;
  for (int wi = 0; wi < PID_MASK_WORDS && !any; wi++) {
    uint64_t x = __atomic_load_n(&poll_waiters.w[wi], __ATOMIC_SEQ_CST);
    while (x) {
      int pid = (wi << 6) + __builtin_ctzll(x);
      x &= x - 1;
      if (pid < MAX_PROCESSES &&
          (__atomic_load_n(&proc_table[pid].poll_bloom, __ATOMIC_ACQUIRE) & bits)) {
        any = 1;
        break;
      }
    }
  }
  if (!any)
    return;
  int nwoke = 0;
  int first_pid = -1;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (int wi = 0; wi < PID_MASK_WORDS; wi++) {
    uint64_t x = poll_waiters.w[wi];
    uint64_t keep = 0;
    while (x) {
      int b = __builtin_ctzll(x);
      int pid = (wi << 6) + b;
      x &= x - 1;
      if (pid >= MAX_PROCESSES)
        continue;
      struct process *q = &proc_table[pid];
      if (!q->poll_waiting || q->state != PROC_STATE_BLOCKED)
        continue; /* stale registration: drop the bit */
      if (!(q->poll_bloom & bits)) {
        keep |= 1ull << b; /* parked on other objects: still a waiter */
        continue;
      }
      q->poll_waiting = 0;
      proc_mark_ready(q);
      if (nwoke == 0) first_pid = pid;
      nwoke++;
    }
    poll_waiters.w[wi] = keep;
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  if (nwoke == 1)
    sched_wake_sync(first_pid); /* C1-k6 round 2 */
  else if (nwoke > 1)
    sched_wake_idle_cpus(nwoke);
}

void poll_notify(void) { poll_notify_bits(~0ull); }
void poll_notify_obj(const void *obj) {
  poll_notify_bits(obj ? 1ull << poll_key_bit(obj) : ~0ull);
}

/* Scheduler-state access for the blocking lock (see process.h).  Caller holds
 * proc_lock; deliberately lock-free so a wait queue can be inspected and
 * updated without nesting another registered lock under proc_lock. */
int process_state_locked(int pid) {
  if (pid < 0 || pid >= MAX_PROCESSES)
    return -1;
  return (int)proc_table[pid].state;
}

int process_try_wake_locked(int pid) {
  if (pid < 0 || pid >= MAX_PROCESSES)
    return 0;
  if (proc_table[pid].state != PROC_STATE_BLOCKED)
    return 0;
  proc_mark_ready(&proc_table[pid]);
  return 1;
}

/**
 * Wakes up all processes that are currently in the BLOCKED state.
 * Expected to be called by interrupt handlers.
 */
void process_wake_all(void) {
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int woke = 0;
  for (int i = 0; i < MAX_PROCESSES; i++) {
    if (proc_table[i].state == PROC_STATE_BLOCKED && proc_table[i].wake_ms == 0) {
      proc_mark_ready(&proc_table[i]);
      woke = 1;
    }
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  if (woke)
    sched_wake_idle_cpu();
}

/* SEC-OBS-B: deferred lost-wakeup catch-all (see process.h).  The flag is
 * a single volatile word: concurrent setters are idempotent, and the tick
 * drain clears before waking so a wake racing in re-arms the next tick —
 * same benign race the immediate call always had against blocking. */
static volatile int wake_all_pending;

void process_wake_all_deferred(void) { wake_all_pending = 1; }

void process_wake_all_drain(void) {
  if (!wake_all_pending)
    return;
  wake_all_pending = 0;
  process_wake_all();
}

struct process *process_get_pcb(int pid) {
  if (!proc_table || pid < 0 || pid >= MAX_PROCESSES)
    return 0;
  return &proc_table[pid];
}

static jmp_buf scheduler_return_ctx[MAX_CPUS];

/* Consecutive scheduler idle rounds with no READY process.  Reset when a
 * process runs; drives the [IDLESTUCK] diagnostic in the idle loop. */
static int sched_idle_rounds;
static int last_idlestuck_div;
/* GB-057 (Coordinator, 2026-10-24): the counter above is GLOBAL, so with 8 CPUs
 * it measures "how much idle the machine has seen", not "how long THIS CPU has
 * been idle".  The wedge this card tracks showed two CPUs holding claims (c2,
 * c6) that never appeared in any [IDLESTUCK] dump while six others dumped
 * repeatedly -- and because the counter is shared, a reader cannot tell from
 * the serial whether those two CPUs were idle-but-not-dumping or never idle at
 * all.  This per-CPU shadow fixes the reading without touching any scheduling
 * decision: it is incremented in the idle loop, reset where the global resets,
 * and printed in the claims line.  A CPU claimed to a process with a small
 * per-CPU count is a CPU that never came back to idle. */
static volatile int sched_idle_rounds_cpu[MAX_CPUS];
/* GB-057 (Coordinator, 2026-10-24): how many times a *blocking* syscall asked
 * schedule() to switch and schedule() returned into the same C frame instead.
 * A context switch never returns here -- the process resumes at the rewound
 * syscall instruction via iretq/eret -- so any execution of the statement after
 * the call means "no switch happened".  sys_poll's park path rewinds elr and
 * hands control to schedule(); if that returns, the trap handler falls through
 * with elr pointing at the syscall and no return value set, which re-executes
 * poll immediately, in kernel trap context, without ever reaching the idle loop
 * (the shape the [IDLESTUCK] dump shows: a claim pinned to a process that never
 * runs, and a per-CPU idle count frozen at 0-1).  Counting it costs one
 * increment and settles the question on the next wedged run. */
int poll_park_returns;
/* GB-057: the same dump, for the quiet case -- a wave that ends with nothing
   reclaimable and no state change.  Separate divisor so the two rate limits do
   not consume each other. */
static int last_quiet_div;
/* GB-057: one-shot flag for the parked-WAIT reporter, cleared whenever work is
   found.  probe20 printed the same slot 1,185 times because the limiter was a
   window (one line per 512 idle rounds) rather than a per-stretch latch: saying
   1,185 times what once would have said is noise wearing the evidence costume. */
static int reap_reported;
/* L9: one pending lostwake-dispose candidate per idle CPU.  A stale-claim
   sighting is ARMED here and only confirmed when the very same heartbeat
   is still present on the NEXT reaper pass (~1.4 s later).  Under MTTCG a
   genuinely-running claimer's vCPU can be host-starved for longer than
   LOSTWAKE_DEAD_OWNER_MS while a peer core idles — its clock freezes, so
   a single sample reads it stale, then it refreshes the instant it runs
   again; single-sampling DISPOSEd a live WebProcess loader mid-load at
   -smp 8 (dispose raced the load, FATAL).  A truly wedged owner's
   heartbeat is frozen FOREVER, so its claim still confirms on the next
   pass — the gate filters only transient starvations, never the
   poison-resume recovery. */
static int lw_disp_arm_slot[MAX_CPUS];
static uint64_t lw_disp_arm_hb[MAX_CPUS];
/* Owner-liveness grace lives in process.h as LOSTWAKE_DEAD_OWNER_MS
   (the unit test fabricates stale claimers with the same constant). */

void scheduler_finished(void) {
  uint32_t cpu = get_cpuid();
  lock_audit_irq_exit();
#ifdef KERNEL_MODE_UNIT_TEST
  lockdbg_irq_exit();
#endif
  longjmp(scheduler_return_ctx[cpu], 1);
}

void kernel_thread_exit_jump(void) {
  uint32_t cpu = get_cpuid();
  (void)acct_switch_out_at(cpu, timer_get_us());
  lock_audit_irq_exit();
#ifdef KERNEL_MODE_UNIT_TEST
  lockdbg_irq_exit();
#endif
  longjmp(scheduler_return_ctx[cpu], 2);
}

#ifdef KERNEL_MODE_UNIT_TEST
int process_test_idle_jump_clears_irq(int which) {
  uint32_t cpu = get_cpuid();
  jmp_buf saved;
  uint8_t *dst = (uint8_t *)&saved;
  const uint8_t *src = (const uint8_t *)&scheduler_return_ctx[cpu];
  for (unsigned i = 0; i < sizeof(jmp_buf); i++)
    dst[i] = src[i];

  int rv = setjmp(scheduler_return_ctx[cpu]);
  if (rv == 0) {
    lock_audit_irq_enter();
    lockdbg_irq_enter();
    if (which == 0)
      kernel_thread_exit_jump();
    else
      scheduler_finished();
  }
  int still_in_irq = lock_audit_in_irq();
  lock_audit_irq_exit();
  lockdbg_irq_exit();

  dst = (uint8_t *)&scheduler_return_ctx[cpu];
  src = (const uint8_t *)&saved;
  for (unsigned i = 0; i < sizeof(jmp_buf); i++)
    dst[i] = src[i];
  return still_in_irq;
}
#endif

/* ---------------------------------------------------------------------------
 * Class-B idle-fix: lost-owner reclaim helpers.
 *
 * The soak freeze (P8.2): a TORTURE exec-child slot ends in PROC_STATE_RUNNING
 * claimed by a CPU that then vanishes (the wake was consumed by the switch
 * machinery but the body never ran, and the claiming CPU never returned to
 * the scheduler).  The old reaper only reclaimed RUNNING slots with NO
 * claiming CPU; a stale claim (cpu_current_pids[c] == pid with a dead/frozen
 * heartbeat) pinned the slot forever, every other process drained to
 * THREAD_DONE, and `timeout 2100 make soak` burned its whole cap with no
 * System halt.
 *
 * A stale claim cannot be reclaimed blindly: a healthy core stalled IRQ-off
 * on a contended console lock (uart_puts) can look stale for >2 s, and
 * requeueing its genuinely-running process (the historical x64 double-run:
 * pid torn into user-mode resumes at 0x4400xxxx/.bss) corrupted the table.
 * So the reclaim is gated on the WHOLE WORLD being otherwise drained: no
 * READY slot and no RUNNING slot with a live claimer.  In that state no live
 * core is executing anything, so requeueing the stale-claimed pid cannot
 * double-run a live process (the frozen soak is exactly this: the stuck
 * child is the only non-parked slot; its zombie claim is released and the
 * child re-READYs, runs, execs, exits, and the parked waitpid parent wakes
 * and the rounds resume).
 * ------------------------------------------------------------------------- */

/* True when a live (recently-heartbeated) core claims `pid` — i.e. a core is
   genuinely executing it right now.  `now_ms` is the caller's clock sample;
   injected so the unit test can fabricate deterministic ages.  Caller holds
   proc_lock. */
static int slot_has_live_claim(int pid, uint64_t now_ms) {
  for (int c = 0; c < MAX_CPUS; c++) {
    if (cpu_current_pids[c] == pid &&
        now_ms - cpu_heartbeat_ms[c] <= LOSTWAKE_DEAD_OWNER_MS)
      return 1;
  }
  return 0;
}

/* L85: is any CPU still translating through this slot's group address space?
   That is the address-space ground truth for "the slot is executing right
   now".  A halted CPU is excluded: cpu_halt_record() proves it will never run
   the slot again, and that claim (unlike a heartbeat) is dead by construction,
   so the poisoned-resume recovery must keep working across it. */
static int slot_as_on_live_cpu(int k) {
  struct process *grp = process_group(&proc_table[k]);
  if (!grp || !grp->as)
    return 0;
  int c = vm_arch_root_cpu(grp->as->root_phys);
  return (c >= 0 && !cpu_is_halted((uint32_t)c));
}

/* True when every slot except `k` is parked or dead: nothing READY, and no
   RUNNING slot with a live claimer.  A slot in this state guarantees no live
   core is mid-resume of any other process, so re-READYing `k` is safe. */
static int table_drained_except(int k, uint64_t now_ms) {
  for (int j = 1; j < MAX_PROCESSES; j++) {
    if (j == k)
      continue;
    if (proc_table[j].state == PROC_STATE_READY)
      return 0;
    if (proc_table[j].state == PROC_STATE_RUNNING &&
        slot_has_live_claim(j, now_ms))
      return 0;
  }
  return 1;
}

/* Lostwake stale-claim decision (unit-tested in process_test.c): may the
   reaper reclaim RUNNING slot `k`, whose every claimer has gone stale
   (heartbeat older than LOSTWAKE_DEAD_OWNER_MS at `now_ms`)?  Requires the
   world else-drained (see table_drained_except) so the requeue cannot
   double-run a live process.  Caller holds proc_lock.

   `as_on_live_cpu` is the ADDRESS-SPACE ground truth (vm_arch_root_cpu): a CPU
   that still translates through the group's root is executing this slot's own
   code, whatever its heartbeat says.  Passed in, not sampled here, so the unit
   test can drive both answers deterministically. */
int lostwake_stale_claim_decide_at(int k, uint64_t now_ms, int as_on_live_cpu) {
  if (k < 1 || k >= MAX_PROCESSES)
    return 0;
  if (proc_table[k].state != PROC_STATE_RUNNING)
    return 0;
  /* L85: measured on the RimWorld IceWM lane -- a core starved IRQ-off on
     uart_lock for > LOSTWAKE_DEAD_OWNER_MS looks exactly like a dead one, and
     disposing (or requeueing) its slot then handed the same thread to a second
     CPU: `ret` popped the thread-name string off the shared stack
     (PC=0x112B806700 = "Loading.AsyncRead"'s own bytes) and the killer row was
     [LOSTWAKE] disposing / reclaiming pid=30.  The AS is loaded on that CPU
     until it actually switches away, so it is the one signal that cannot lie. */
  if (as_on_live_cpu)
    return 0;
  if (proc_table[k].teardown_done)
    return 0; /* torn down: never a requeue candidate (L85) */
  int claimers = 0;
  for (int c = 0; c < MAX_CPUS; c++) {
    if (cpu_current_pids[c] != k)
      continue;
    claimers++;
    if (now_ms - cpu_heartbeat_ms[c] <= LOSTWAKE_DEAD_OWNER_MS)
      return 0; /* a live claimer: the process is genuinely running */
  }
  if (!claimers)
    return 0; /* the no-claimer path owns this case */
  return table_drained_except(k, now_ms);
}

int lostwake_stale_claim_reclaimable_at(int k, uint64_t now_ms) {
  /* Pure scheduling decision: no AS ground truth.  The reaper's call site adds
     slot_as_on_live_cpu(k) (L85) so this stays unit-testable without a live
     address space. */
  return lostwake_stale_claim_decide_at(k, now_ms, 0);
}

/* The reaper's now-sample: the LOSTWAKE pass always samples the clock once
   per candidate under proc_lock. */
int lostwake_stale_claim_reclaimable(int k) {
  return lostwake_stale_claim_reclaimable_at(k, timer_get_ms());
}

/* GB-057 (Coordinator, 2026-10-26): is `k` claimed ONLY by CPUs that recorded
   their own halt?  A CPU that ran resume_returned_halt() (or any fatal halt
   path) called cpu_halt_record() immediately before stopping and will never run
   the slot again, so such a claim is dead by construction -- unlike a stale
   heartbeat, which is an inference about time.

   Called by the scheduler's wave-end predicate: counting a slot claimed only by
   halted CPUs as live work is what made `System halt` unreachable on the intel
   tier (measured: two halted CPUs, two RUNNING slots, six cores idling in
   safe_wfi, no halt for the rest of the run).

   Returns 0 when the slot has no claimer at all: that case belongs to the
   no-claimer reaper, not to this test, and widening it here would change the
   halt predicate for a state this function cannot judge.  Caller holds
   proc_lock. */
int slot_claimed_only_by_halted_cpus(int k) {
  if (k < 0 || k >= MAX_PROCESSES)
    return 0;
  int claimers = 0;
  for (int c = 0; c < MAX_CPUS; c++) {
    if (cpu_current_pids[c] != k)
      continue;
    claimers++;
    if (!cpu_is_halted((uint32_t)c))
      return 0; /* a live claimer: the slot is genuinely running */
  }
  return claimers > 0;
}

/**
 * Entry point for the scheduler on each CPU.
 * This starts the infinite scheduling loop.
 */
void start_scheduler(void) {
  // Disable IRQs so we don't take an interrupt before setjmp is called.
  // If an interrupt fired right after scheduler_started=1 but before setjmp,
  // schedule() would longjmp to an uninitialized context and crash at 0x0.
  interrupts_disable();

  uart_puts("start_scheduler called on CPU ");
  print_int(get_cpuid());
  uart_puts("\n");

  uint32_t cpu_pre = get_cpuid();
  if (cpu_pre < MAX_CPUS) {
    __atomic_fetch_or(&sched_online_mask_val, 1ULL << cpu_pre, __ATOMIC_SEQ_CST);
    if (!__atomic_exchange_n(&cpu_seen[cpu_pre], 1, __ATOMIC_SEQ_CST))
      __atomic_fetch_add(&cpus_seen_count, 1, __ATOMIC_SEQ_CST);
  }

  while (!scheduler_started) {
    arch_wfe();
  }

  uint32_t cpu = get_cpuid();
  if (cpu < MAX_CPUS) {
    __atomic_fetch_or(&sched_online_mask_val, 1ULL << cpu, __ATOMIC_SEQ_CST);
    if (!__atomic_exchange_n(&cpu_seen[cpu], 1, __ATOMIC_SEQ_CST))
      __atomic_fetch_add(&cpus_seen_count, 1, __ATOMIC_SEQ_CST);
  }

  /* Anchor the first 1-second telemetry window at scheduler start. */
  sched_acct_tick();

  /* Seed the ownership heartbeats so the lost-owner reaper never sees a
     fresh bank (all zeroes) as 'stale' in the first idle rounds. */
  {
    static volatile int hb_seeded = 0;
    if (!hb_seeded) {
      hb_seeded = 1;
      uint64_t t0 = timer_get_ms();
      for (int i = 0; i < MAX_CPUS; i++) {
        cpu_heartbeat_ms[i] = t0;
      }
    }
  }

  int jmp_val = setjmp(scheduler_return_ctx[cpu]);
#ifdef __x86_64__
  /* C6-p7b: back on this CPU's scheduler stack (a longjmp from schedule()'s
     nothing-READY path may have left a kernel task's stack just now). */
  kstack_pin_clear(cpu);
#endif
  if (jmp_val == 1) {
    interrupts_enable();
    // Exit scheduler (tests finished)
    if (cpu == 0) return;
    else { idle_claim_check(); while(1) { safe_wfi(); } }
  } else if (jmp_val == 2) {
    // A kernel thread exited on this CPU. The stack is now reset.
    // However, because the kernel thread was running in EL1t (using SP_EL0),
    // longjmp restored the stack pointer to SP_EL0.
    // We must switch back to EL1h (using SP_EL1) and copy the stack pointer over.
    arch_kernel_thread_exit_handler();
    kernel_exit_finish(cpu); /* cp/ext2w: release a dying task's block here */
    interrupts_disable();
  }

#ifdef __x86_64__
  /* Invariant that keeps a trap stack from writing through this frame:
     cpu_locals[c].kernel_stack is RSP0 (and the stack every syscall entry
     switches to), so the frame below must start at or above it.  Everything
     kept in locals here stays live across every task this CPU switches to --
     setjmp/longjmp restore RSP, never the stack contents -- so a frame that
     reaches below RSP0 is silently overwritten by the next deep #PF or
     syscall on this CPU, and the damage surfaces much later as unrelated
     garbage.  Measured: a [PFL] row emitted inside a #PF on CPU 0 landed its
     kline buffer on this function's `cpu` local, and the next return to idle
     took a #GP in lw_disp_arm_slot[cpu] (docs/pkg-gate-gp-x64.md).  One shot
     per CPU: RSP does not move after the prologue. */
  {
    static int sched_stack_checked[MAX_CPUS];
    uint32_t sc = get_cpuid();
    if (sc < MAX_CPUS && !sched_stack_checked[sc]) {
      uint64_t sp_now = 0;
      sched_stack_checked[sc] = 1;
      __asm__ volatile("mov %%rsp, %0" : "=r"(sp_now));
      if (sp_now < cpu_locals[sc].kernel_stack) {
        uart_puts("[SCHED-STACK] OVERLAP cpu=");
        print_int((int)sc);
        uart_puts(" frame_rsp=0x");
        uart_print_hex(sp_now);
        uart_puts(" rsp0=0x");
        uart_print_hex(cpu_locals[sc].kernel_stack);
        uart_puts(" -- idle frame reaches into the trap stack; raise"
                  " KERNEL_TRAP_RESERVE_BYTES\n");
      }
    }
  }
#endif

  while (1) {
    /* C1-k6 (docs/cp-k6.md §10): an idle CPU wakes on every interrupt and
       came straight back here to take proc_lock and scan the table twice.
       Look first without the lock: no READY slot, no sleeper due and the
       10 ms full scan not due means nothing to do -- go back to sleep.  A
       slot made READY after this look comes with a reschedule IPI (the
       waker's sched_wake_idle_cpu), and the 100 Hz tick still ends every
       sleep; every 64th pass still takes the slow path for the idle
       bookkeeping below. */
    {
      static uint32_t fast_idle_pass[MAX_CPUS];
      uint32_t fc = get_cpuid();
      if (fc < MAX_CPUS) { /* C1-k6 round 2: no trap is open in the idle loop */
        sched_idle_poll_clear(fc);
        sched_tpc[fc].trap_depth = 0;
        sched_tpc[fc].trap_sys = 0;
        if (sched_tpc[fc].defer_slot) sched_sync_flush_ex(1);
      }
      uint64_t nu = timer_get_us();
      uint64_t snx = __atomic_load_n(&sleep_next_us, __ATOMIC_RELAXED);
      uint64_t sfu = __atomic_load_n(&sleep_full_us, __ATOMIC_RELAXED);
      int sleep_due = (snx && nu >= snx) || nu - sfu >= 10000 || nu < sfu;
      /* Check per-CPU runqueue + global ready counter without proc_lock */
      int rq_work = (fc < MAX_CPUS &&
                     __atomic_load_n(&rq[fc].nr_running, __ATOMIC_ACQUIRE) > 0) ||
                    (__atomic_load_n(&sched_total_ready, __ATOMIC_ACQUIRE) > 0);
      int work = sleep_due || rq_work;
      if (!work && nu - __atomic_load_n(&sched_hint_full_us, __ATOMIC_RELAXED) >= 10000)
        work = 1; /* periodic housekeeping */
      if (!work && fc < MAX_CPUS && cpu_current_pids[fc] < 0 &&
          (++fast_idle_pass[fc] & 63) != 0) {
        uint64_t now_ms = timer_get_ms();
        cpu_heartbeat_ms[fc] = now_ms;
        sched_idle_rounds++; /* the reaper's clock counts these passes too */
#ifdef __x86_64__
        /* Adaptive KVM haltpoll: briefly poll rq[fc].nr_running and
         * sched_total_ready with IF=1 for up to 15 us on at most 1 idle CPU
         * during active wakeup bursts (<= 1 ms since last pick) so IPC bursts
         * stay sub-microsecond without burning multiple cores spinning at idle. */
        uint64_t last_pk = __atomic_load_n(&sched_last_pick_ms, __ATOMIC_RELAXED);
        uint64_t poll_win = 15ULL;
        if (scheduler_started && now_ms - last_pk <= 1ULL) {
          int got_poll = 0;
          uint32_t cur_cnt = __atomic_load_n(&sched_idle_poll_cnt, __ATOMIC_RELAXED);
          while (cur_cnt < 1u) {
            if (__atomic_compare_exchange_n(&sched_idle_poll_cnt, &cur_cnt,
                                            cur_cnt + 1u, 1,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
              got_poll = 1;
              break;
            }
          }
          if (got_poll) {
            __atomic_store_n(&sched_idle_poll[fc].polling, 1u, __ATOMIC_SEQ_CST);
            interrupts_enable();
            uint64_t poll_end = nu + poll_win;
            int found_work = 0;
            while (timer_get_us() < poll_end) {
              if (__atomic_load_n(&rq[fc].nr_running, __ATOMIC_ACQUIRE) > 0 ||
                  __atomic_load_n(&sched_total_ready, __ATOMIC_ACQUIRE) > 0) {
                found_work = 1;
                break;
              }
              __asm__ volatile("pause" ::: "memory");
            }
            interrupts_disable();
            sched_idle_poll_clear(fc);
            /* Dekker re-check with IF=0 after clearing polling=0 so a waker that
             * skipped sending an IPI cannot slip into the gap before safe_wfi(). */
            if (!found_work) {
              if (__atomic_load_n(&rq[fc].nr_running, __ATOMIC_SEQ_CST) > 0 ||
                  __atomic_load_n(&sched_total_ready, __ATOMIC_SEQ_CST) > 0)
                found_work = 1;
            }
            if (found_work)
              continue;
          }
        }
#endif
        /* Clear any stale kick_pending before entering safe_wfi() so future
         * sched_kick_cpu() calls cannot be dropped while this CPU sleeps. */
        if (fc < MAX_CPUS)
          __atomic_store_n(&sched_tpc[fc].kick_pending, 0, __ATOMIC_SEQ_CST);
        safe_wfi();
        /* x64 safe_wfi() returns with IF=1; re-disable immediately so the next
         * loop iteration never enters sched_pick_next/sched_resume_task with IF=1. */
        interrupts_disable();
        continue;
      }
    }

    {
      uint64_t nu2 = timer_get_us();
      uint64_t snx2 = __atomic_load_n(&sleep_next_us, __ATOMIC_RELAXED);
      uint64_t sfu2 = __atomic_load_n(&sleep_full_us, __ATOMIC_RELAXED);
      if ((snx2 && nu2 >= snx2) || nu2 - sfu2 >= 10000 || nu2 < sfu2) {
        uint64_t sflags = spinlock_acquire_irqsave(&proc_lock);
        process_check_sleeping();
        spinlock_release_irqrestore(&proc_lock, sflags);
      }
      if (nu2 - __atomic_load_n(&sched_hint_full_us, __ATOMIC_RELAXED) >= 10000)
        __atomic_store_n(&sched_hint_full_us, nu2, __ATOMIC_RELAXED);
    }

    {
      /* Keep IF=0 across sched_pick_next -> sched_resume_task so cpu_current_pids[cpu]
       * is never populated with interrupts enabled on the boot/scheduler stack. */
      interrupts_disable();
      int next = sched_pick_next((int)cpu, -1);
      if (next >= 0) {
        sched_idle_rounds = 0;
        if (cpu < MAX_CPUS) sched_idle_rounds_cpu[cpu] = 0;
        last_quiet_div = 0;
        reap_reported = 0;
        alive_reported = 0;
        noas_reported = 0;
        sched_resume_task((int)cpu, next, -1, -1, 0);
        continue;
      }
    }

    /* This core is going idle: it no longer runs any process.  Clear the
       claim so a stale cpu_current_pids can't make a later timer tick on
       an idle core preempt (and double-run) the last process it ran.
       The preemption guard in the x64 timer handler keyed on
       cur->is_kernel_process; with the per-core LAPIC timers armed every
       idle AP hit that guard with a stale kernel-task claim and
       re-scheduled the wave loader → proc_lock wedge right after boot. */
    /* GB-057 (2026-10-21): clearing the claim is right, but it left the
       process's STATE at PROC_STATE_RUNNING. A process that is merely
       unclaimed is runnable, not running; LOSTWAKE treats "RUNNING with no
       claiming CPU" as a stale dead-owner claim and DISPOSES it. Measured on
       ARM with a [CLAIMDROP] probe in set_current_process_pid():
         [CLAIMDROP] cpu=3 pid1 -> -1 pid1_state=3 caller=start_scheduler+0xb3c
       pid 1 owns test_wave_loader() and therefore the halt decision; after it
       was reclaimed, no task ever evaluated !any_alive, [HALT-CD] never
       printed, and every CPU spun in [IDLESTUCK] past 64,000 rounds. So the
       wave could run to completion (4/4 exits) and still never finish.
       Put an unclaimed-but-alive process back to READY so another CPU can pick
       it up instead of the reaper killing it. The lock is re-taken here because
       it was released above for the resume. */
    {
      int last_pid = cpu_current_pids[get_cpuid()];
      if (last_pid >= 0 && last_pid < MAX_PROCESSES &&
          proc_table[last_pid].state == PROC_STATE_RUNNING) {
        uint64_t f2 = spinlock_acquire_irqsave(&proc_lock);
        if (proc_table[last_pid].state == PROC_STATE_RUNNING)
          proc_mark_ready(&proc_table[last_pid]);
        spinlock_release_irqrestore(&proc_lock, f2);
      }
    }
    set_current_process_pid(get_cpuid(), -1);

    /* P2.2 (S2): this core no longer runs any process; do not keep a
       (possibly torn-down) AS as its translation. */
    vm_arch_restore_kernel();
    /* H8-root: free the roots parked because a CPU was still on them. */
    vm_arch_reap_roots();
    (void)vdisp_reap_dead();
    if (shm_reap_dead)
      shm_reap_dead();

    /* Liveness heartbeat: this CPU is alive and idling. */
    cpu_heartbeat_ms[get_cpuid()] = timer_get_ms();

    /* Idle-stuck detector + lost-owner watchdog: a process left in
       RUNNING state with no CPU actually on it (cpu_current_pids[c]
       never matches its index) can never be picked again, so every CPU
       idles forever.  The state sticks when a wake is consumed by the
       switch machinery but the body never runs — the same signature as
       wedged network tests, and at 16 cores it can hit the boot-wave
       driver itself, stopping all further program loads.  After ~500
       idle rounds (≈0.5 s) reclaim it to READY and log the event; real
       ownership windows are microseconds, so the grace period is safe.
       (pid == slot index in this kernel.)
       An owner whose heartbeat has gone stale is ALSO considered
       ownerless: a CPU that triple-fault-reset or froze in an IRQ-off
       spin for LOSTWAKE_DEAD_OWNER_MS keeps cpu_current_pids[c] set
       forever, so without the heartbeat the reaper would never reclaim
       its RUNNING process and every CPU would IDLESTUCK-cycle forever. */
    sched_idle_rounds++;
    /* M6/L45: the whole machine is idle, so this is the one context that can
       afford to look for a compat thread that is asleep on a signal it would
       take (a lost suspend/restart wake).  It both reports ([LOSTW]) and
       repairs; see linux_compat_lost_wake_scan(). */
    if ((sched_idle_rounds % 500) == 0) {
      extern int linux_compat_lost_wake_scan(void) __attribute__((weak));
      if (linux_compat_lost_wake_scan)
        (void)linux_compat_lost_wake_scan();
    }
    { int _c = (int)get_cpuid(); if (_c >= 0 && _c < MAX_CPUS) sched_idle_rounds_cpu[_c]++; }
    int acted = 0;   /* w5 (v): this pass RECLAIMED or DISPOSED a slot */
    /* C1-k6 (docs/cp-k6.md §10): the lost-owner reaper below scans the whole
       table under proc_lock.  sched_idle_rounds is reset only by a pick in
       THIS loop, and a busy machine picks through schedule() instead, so
       once past 500 the scan ran on every idle pass of every CPU -- in the
       P9 game, thousands of times a second.  It now runs at most every
       50 ms (its grace periods are 0.5-2 s). */
    static uint64_t reap_last_ms;
    uint64_t reap_now_ms = timer_get_ms();
    if (sched_idle_rounds >= 500 && reap_now_ms - reap_last_ms >= 50) {
      reap_last_ms = reap_now_ms;
      uint64_t wflags = spinlock_acquire_irqsave(&proc_lock);
      /* GB-240: bracket this detector's proc_lock section.  The imbalanced
         [PROCLOCK-HOLD] row attributed here (owner_site3 0x7007BC9D) is this
         acquire; entry_ms is written after the acquire returns, so a row with
         det_exit=0 names a section that never released.  Stage 1 = the slot
         scan below. */
      proclock_det_note(1, 1);
      int dispose_slot = 0;
      int lw_candidate = 0; /* stale-claim slot this pass (0 = none) */
      for (int k = 1; k < MAX_PROCESSES; k++) {
        if (proc_table[k].state == PROC_STATE_READY &&
            proc_table[k].rq_cpu == -1 && !process_still_running(k)) {
          if (sched_is_dead_ghost(&proc_table[k])) {
            if (proc_table[k].is_thread)
              proc_table[k].state = PROC_STATE_THREAD_DONE;
            sched_dequeue(&proc_table[k]);
            continue;
          }
          sched_enqueue_ready(&proc_table[k]);
          continue;
        }
        if (proc_table[k].state == PROC_STATE_RUNNING) {
          /* Only reclaim when NO core has this pid in cpu_current_pids at
             all: the wake was consumed but the body never ran, so it
             executes NOWHERE and resuming it is safe (this is what revived
             the wedged-network-test wave).
             A pid that IS claimed by a core is left alone even if that
             core's timer heartbeat looks stale.  Reclaiming it (the old
             'no live CPU owner' path) DOUBLE-RAN a genuinely-running
             process and corrupted the table (observed: pid 1 torn into
             user-mode resumes at 0x4400xxxx/.bss).  And the heartbeat is
             unreliable for distinguishing a wedged core from a healthy one
             throttled on a contended console lock (uart_puts holds
             uart_lock IRQ-off per char; a print storm can stall a core
             IRQ-off >2s, making the freeze look real) — halting on it
             false-positived every print-heavy boot.  A truly frozen owner
             surfaces via the 20s console-silence watchdog instead. */
          int claimers = 0;
          for (int c = 0; c < MAX_CPUS; c++) {
            if (cpu_current_pids[c] == k) {
              claimers = 1;
              break;
            }
          }
          if (!claimers) {
            /* L85: "no claim" is NOT "executes nowhere".  The claim is cleared
               by this very reaper's dispose path and by nothing else, so a slot
               whose group AS is still loaded on a live CPU is a thread that is
               running (its CPU was just starved past the heartbeat window).
               Re-READYing it there double-runs it -- measured: the second CPU
               resumed the same thread from a stale context and its stack frame
               died mid-call (PC=0x112B806700, a stack address holding
               "Loading.AsyncRead").  A torn-down slot is likewise never a
               requeue candidate. */
            if (proc_table[k].teardown_done || slot_as_on_live_cpu(k)) {
              static int l85_skip_rows;
              if (l85_skip_rows < 6) {
                l85_skip_rows++;
                uart_puts("[LWK] not reclaiming pid=");
                print_int(proc_table[k].pid);
                uart_puts(" ");
                uart_puts(proc_table[k].name);
                uart_puts(proc_table[k].teardown_done ? " why=torn-down"
                                                      : " why=as-live-on-cpu");
                uart_puts("\n");
              }
              continue;
            }
            acted = 1; /* w5 (v): real reclaim this pass */
            uart_puts("[LOSTWAKE] reclaiming pid=");
            print_int(proc_table[k].pid);
            uart_puts(" ");
            uart_puts(proc_table[k].name);
            uart_puts(" from RUNNING with no claiming CPU\n");
            proc_mark_ready(&proc_table[k]);
          } else if (!slot_as_on_live_cpu(k) &&
                     lostwake_stale_claim_reclaimable(k)) {
            /* L9 arm-and-confirm: a single stale sample cannot prove the
               owner dead — under MTTCG a live claimer's vCPU is regularly
               host-starved past LOSTWAKE_DEAD_OWNER_MS (its clock freezes,
               then it refreshes the instant it runs again), so single-
               sampling DISPOSEd a genuinely-running process (the 86 MB
               WebProcess loader) mid-load at -smp 8 and cascaded into a
               kernel FATAL.  Arm the candidate on the first sighting and
               confirm only when the freshest claimer heartbeat has NOT
               advanced by the NEXT pass (~1.4 s later).  A truly wedged
               owner's heartbeat is frozen forever, so its claim still
               confirms — the poison-resume recovery below is unchanged,
               merely delayed one idle round. */
            lw_candidate = k;
            uint64_t freshest = 0;
            for (int c2 = 0; c2 < MAX_CPUS; c2++) {
              if (cpu_current_pids[c2] == k && cpu_heartbeat_ms[c2] > freshest)
                freshest = cpu_heartbeat_ms[c2];
            }
            if (lw_disp_arm_slot[cpu] == k && lw_disp_arm_hb[cpu] == freshest) {
              lw_disp_arm_slot[cpu] = 0;
              /* Class-B idle-fix: every claimer of this RUNNING slot has a
                 stale heartbeat (lost wake: the wake was consumed by the
                 switch machinery but the body never ran and the claiming
                 CPU never came back), and the rest of the table is drained.
                 Re-READYing is NOT the recovery: resuming the wedged child
                 again deterministically wedges the picking CPU — the same
                 poisoned resume consumes a fresh core on every pick (an
                 observed freeze burned all 8 cores in one cascade before
                 silence).  The resume path writes only per-CPU state before
                 eret, so the wedge kills nothing shared; the poison rides
                 the child's ADDRESS SPACE (its guest MMU state: re-picks of
                 the same AS wedge deterministically while every other ASID
                 resumes fine).  The only recoverable move is to DISPOSE the
                 slot: release the zombie claims, then let group_teardown
                 free the AS/ASID and deliver a waitpid reap, so the parked
                 parent treats the cycle as a rejected exec (exit 97) and
                 reforks a fresh child on a fresh ASID. */
              uart_puts("[LOSTWAKE] disposing pid=");
              print_int(proc_table[k].pid);
              uart_puts(" ");
              uart_puts(proc_table[k].name);
              uart_puts(" (stale dead-owner claim, poisoned resume)\n");
              acted = 1; /* w5 (v): real disposal this pass */
              /* L85: do NOT clear the claimers' claims here.  That loop used to
                 manufacture the "no claiming CPU" answer the rest of this file
                 tests for: it made process_still_running() false for a thread a
                 starved CPU was still executing, so (a) the next idle pass
                 re-READYed the slot and a second CPU resumed it, and (b)
                 proc_release_mem_locked() freed the group AS under the first
                 CPU (mmu.c prints [FREERACE] for exactly this).  A stale claim
                 is an inference; leaving it in place keeps every consumer --
                 the reclaim path, the slot-reuse gate, the AS free -- on the
                 conservative side.  group_teardown still runs, so a genuinely
                 wedged slot still gets its 97/reap handling. */
              /* A HALTED claimant is the one case where releasing the claim is
                 provably safe: cpu_halt_record() ran immediately before that
                 CPU stopped, so it will never execute the slot again. */
              for (int c = 0; c < MAX_CPUS; c++) {
                if (cpu_current_pids[c] == k && cpu_is_halted((uint32_t)c))
                  set_current_process_pid(c, -1);
              }
              dispose_slot = k;
              proclock_det_note(2, 2); /* GB-240: dispose selected */
              break;
            }
            lw_disp_arm_slot[cpu] = k;
            lw_disp_arm_hb[cpu] = freshest;
          }
        }
      }
      /* A previously armed candidate that is no longer the (same) stale
         claim this pass either recovered (its heartbeat advanced and the
         claim went live again) or the slot moved on — drop the arm so a
         fresh sighting re-arms from scratch. */
      if (lw_candidate != lw_disp_arm_slot[cpu])
        lw_disp_arm_slot[cpu] = 0;
      /* GB-057: name an ORPHANED WAIT.  A slot parked in WAIT_SPAWN/WAIT_CHILD
         is waiting for an event another process must deliver -- a spawn
         completing, a child exiting.  If its parent is gone (parent_pid <= 0,
         or the parent's slot is FREE/EXITED) and no CPU claims it, nothing here
         can ever deliver it.  Measured (probe v15, evidence
         t3intel_probe15_waitspawn_blocker.log): three such slots (SHTEST2.BIN,
         SHTEST3.BIN, SPAWN.BIN) with parent=-1 and no CPU claiming them kept
         `!any_alive` true for the rest of the run, so every CPU idled in
         safe_wfi and the wave never printed `System halt` -- the tier failed
         for a missing halt marker with an otherwise complete console. */
      /* GB-057 -- REPORT ONLY.  One line per stuck slot per 512 idle rounds, and
         deliberately NOT a state change.  probe17 showed the same slot "reaped"
         11 times in a row, and the reason is not cosmetic: trap.c sets
         `caller->state = PROC_STATE_WAIT_SPAWN` on the spawn path, so a live
         worker keeps re-parking the slot after any teardown performed here.
         Forcing EXITED underneath that is how a scheduler hack becomes the next
         use-after-free -- the exact class of fault this ticket has spent the
         night chasing.  So the scheduler names the stuck set and the fix belongs
         in the spawn worker that parks it, where the ownership actually is. */
      int reap_window = !reap_reported;
      if (reap_window)
        reap_reported = 1;
      for (int k = 1; k < MAX_PROCESSES; k++) {
        int st = proc_table[k].state;
        if (st != PROC_STATE_WAIT_SPAWN && st != PROC_STATE_WAIT_CHILD)
          continue;
        int pp = proc_table[k].parent_pid;
        int parent_gone = (pp <= 0);
        if (!parent_gone && pp < MAX_PROCESSES) {
          int pst = proc_table[pp].state;
          if (pst == PROC_STATE_FREE || pst == PROC_STATE_EXITED)
            parent_gone = 1;
        }
        if (!parent_gone)
          continue;
        int claimed = 0;
        for (int c = 0; c < MAX_CPUS; c++)
          if (cpu_current_pids[c] == k)
            claimed = 1;
        if (claimed)
          continue; /* someone is still on it: let its owner finish */
        if (!reap_window)
          continue;
        uart_puts("[KERNEL] parked WAIT slot with no parent to wake it: slot=");
        print_int(k);
        uart_puts(" pid=");
        print_int(proc_table[k].pid);
        uart_puts(" st=");
        print_int(st);
        uart_puts(" parent=");
        print_int(pp);
        uart_puts(" ");
        uart_puts(proc_table[k].name);
        uart_puts(" -- no state change attempted; see GB-057\n");
      }
      /* GB-063: release a spawn caller whose worker will never report.

         Owner-side on purpose (see struct process.spawn_deadline_ms): resuming a
         caller's own bounded wait touches no other context's state, whereas the
         scheduler forcing a slot's state is what I tried and withdrew -- the live
         spawn path re-parks the slot underneath you.

         Three guards, all necessary: the slot must be parked in WAIT_SPAWN (its
         own state), past a deadline that sits above the loader's own 20 s retry
         budget (so a slow but legitimate load is never preempted), and claimed by
         no CPU (so a worker that is genuinely still working is left alone).  It
         reports, because a release we cannot explain later is indistinguishable
         from corruption. */
      {
        extern uint64_t timer_get_ms(void);
        uint64_t now_ms = timer_get_ms();
        for (int k = 1; k < MAX_PROCESSES; k++) {
          if (proc_table[k].state != PROC_STATE_WAIT_SPAWN)
            continue;
          if (proc_table[k].spawn_deadline_ms == 0 ||
              now_ms < proc_table[k].spawn_deadline_ms)
            continue;
          int claimed = 0;
          for (int c = 0; c < MAX_CPUS; c++)
            if (cpu_current_pids[c] == k)
              claimed = 1;
          if (claimed)
            continue; /* a worker is still on it: leave it alone */
          uart_puts("[SPAWNTIME] releasing spawn caller slot=");
          print_int(k);
          uart_puts(" pid=");
          print_int(proc_table[k].pid);
          uart_puts(" ");
          uart_puts(proc_table[k].name);
          uart_puts(" -> -EAGAIN (its worker never reported)\n");
          proc_table[k].spawn_retval = -EAGAIN;
          proc_table[k].context[0] = (uint64_t)(int64_t)-EAGAIN;
          proc_mark_ready(&proc_table[k]);
          proc_table[k].spawn_deadline_ms = 0;
        }
      }

      proclock_det_note(2, 4); /* GB-240: at the release */
      spinlock_release_irqrestore(&proc_lock, wflags);
      /* GB-240: exit stamp AFTER the release returns; a row with det_exit=0
         and det_stage=4 means the release itself did not return. */
      proclock_det_note(3, 4);

      /* Dispose a lost-owner slot OUTSIDE proc_lock (group_teardown takes
         it again for the teardown + reap).  group_teardown's phys_block/as
         exactly-once token makes a racing concurrent disposal a no-op.
         Code 97 = the exec-rejection sentinel: the parked parent's
         exec_cycle sees WEXITSTATUS==97, counts the cycle as a rejected
         exec (tolerated, exec_rejected) and reforks a fresh child, so the
         soak continues with zero violations; the parent's waitpid
         completion then reaps the EXITED slot. */
      if (dispose_slot > 0) {
        proclock_det_note(2, 3); /* GB-240: in group_teardown (lock released) */
        group_teardown(process_group(&proc_table[dispose_slot]), 97);
      }
    }

    /* Diagnostic dump: name the stuck set ONLY when this pass actually
       RECLAIMED or DISPOSED a slot (acted).  A stale-claim CANDIDATE that
       is merely armed (lostwake_stale_claim_reclaimable, but the
       heartbeat just has not advanced -- normal under MTTCG host
       starvation of a busy-but-legit claimer, e.g. the driver's pipe
       wait) must NOT spam the table dump every ~1000 idle rounds (w4-clang:
       [IDLESTUCK] false-positives on the driver's legit pipe-wait).  The
       [LOSTWAKE] reclaim/dispose lines already name every real event. */
    int dump_stuck = 0;
    if (acted && sched_idle_rounds >= 500 &&
        (sched_idle_rounds / 1000) != last_idlestuck_div) {
      last_idlestuck_div = sched_idle_rounds / 1000;
      dump_stuck = 1;
    } else if (sched_idle_rounds >= 2000 &&
               (sched_idle_rounds / 20000) != last_quiet_div) {
      /* GB-057: a wave can also end with NOTHING reclaimable -- every slot
         parked in a state that looks legitimately alive -- and then no dump
         ever fires and the console simply stops.  Measured on the v14 intel
         run: all CPUs idle in safe_wfi, timers healthy (age_ms single ms),
         zero [IDLESTUCK] lines, and the tier failed it for a missing halt
         marker with no explanation of what kept the wave alive.  A slow dump
         (every 20000 idle rounds, not every 1000) names that slot without the
         spam the acted path had to avoid. */
      last_quiet_div = sched_idle_rounds / 20000;
      dump_stuck = 1;
    }
    /* L41: a park may never look like an idle stretch -- the desktop's poll
       loop resets sched_idle_rounds every few ms, so the 20000-round gate can
       go a whole 240 s run without firing (measured: the e2 run had six
       watchdog rows and zero thread tables).  The watchdog therefore REQUESTs
       a dump when the console has been silent past its threshold, and any CPU
       that reaches this point serves it.  The request is a counter, not a
       lock: the timer IRQ only writes it. */
    {
      extern volatile int wd_dump_request;
      if (__atomic_load_n(&wd_dump_request, __ATOMIC_RELAXED) != 0) {
        __atomic_store_n(&wd_dump_request, 0, __ATOMIC_RELAXED);
        dump_stuck = 1;
      }
    }
    /* C1-k6 (docs/cp-k6.md §10): the dump below prints the thread table, the
       futex queue and every process's map to the console with proc_lock held
       (thousands of rows; 1232 [IDLESTUCK] tables in one P9 fpsprobe boot,
       while every other CPU spun on the lock).  It is for a machine that has
       stopped: only when no CPU has picked any work for 2 s. */
    if (dump_stuck &&
        timer_get_ms() - __atomic_load_n(&sched_last_pick_ms, __ATOMIC_RELAXED) < 2000)
      dump_stuck = 0;
    if (dump_stuck) {
      uart_puts("[IDLESTUCK] cpu=");
      print_int((int)get_cpuid());
      uart_puts(" rounds=");
      print_int(sched_idle_rounds);
      uart_puts(" t=");
      print_int((int)timer_get_ms());
      uart_puts("\n");
      /* GB-241: this acquire is the dump's own.  Set the tag before the
         acquire so proclock_hold_note records dump_self=1 with this exact
         acquisition; the row is then excluded from owner inference and the
         other CPUs' rows still name a real strand if one exists. */
      proclock_dump_note(1);
      uint64_t dflags = spinlock_acquire_irqsave(&proc_lock);
      for (int k = 0; k < MAX_PROCESSES; k++) {
        if (proc_table[k].state != PROC_STATE_FREE) {
          /* One record, one uart_puts, one lock hold. This report was a dozen
             separate calls, so under SMP it interleaved with other CPUs' output
             and became unreadable -- the same defect that hid a real #GP in the
             user-fault line before bcba3a6. A diagnostic nobody can read is
             not a diagnostic, and this one is the only thing that names WHERE a
             stuck process is. */
          {
            char lb[176];
            int li = 0;
            const char *h1 = "[IDLESTUCK] slot=";
            while (*h1) lb[li++] = *h1++;
            long v = k;
            char tmp[24];
            int ti = 0;
            if (v == 0) tmp[ti++] = '0';
            while (v > 0 && ti < 20) { tmp[ti++] = (char)('0' + (v % 10)); v /= 10; }
            while (ti > 0) lb[li++] = tmp[--ti];
            const char *h2 = " pid=";
            while (*h2) lb[li++] = *h2++;
            v = proc_table[k].pid;
            ti = 0;
            if (v == 0) tmp[ti++] = '0';
            while (v > 0 && ti < 20) { tmp[ti++] = (char)('0' + (v % 10)); v /= 10; }
            while (ti > 0) lb[li++] = tmp[--ti];
            const char *h3 = " st=";
            while (*h3) lb[li++] = *h3++;
            v = proc_table[k].state;
            ti = 0;
            if (v == 0) tmp[ti++] = '0';
            while (v > 0 && ti < 20) { tmp[ti++] = (char)('0' + (v % 10)); v /= 10; }
            while (ti > 0) lb[li++] = tmp[--ti];
            const char *h4 = " wake=";
            while (*h4) lb[li++] = *h4++;
            v = proc_table[k].wake_ms;
            ti = 0;
            if (v == 0) tmp[ti++] = '0';
            while (v > 0 && ti < 20) { tmp[ti++] = (char)('0' + (v % 10)); v /= 10; }
            while (ti > 0) lb[li++] = tmp[--ti];
            const char *hf = " futex=0x";
            while (*hf) lb[li++] = *hf++;
            {
              /* The parked word, in the SAME row as the rip: the rip says
                 "inside libc", the key says which handshake it is waiting
                 on, and [FUTEX] rows in this dump say who was supposed to
                 wake it.  A st=8 row with futex=0x0 cannot be a futex park
                 and is itself the finding. */
              uint64_t fv = proc_table[k].futex_uaddr;
              int st3 = 0;
              for (int sh = 60; sh >= 0 && li < 140; sh -= 4) {
                unsigned d = (unsigned)((fv >> sh) & 0xF);
                if (!d && !st3 && sh) continue;
                st3 = 1;
                lb[li++] = "0123456789abcdef"[d];
              }
            }
            const char *h5 = " rip=0x";
            while (*h5) lb[li++] = *h5++;
            {
              uint64_t rv = proc_table[k].context[31];
              int st2 = 0;
              for (int sh = 60; sh >= 0 && li < 168; sh -= 4) {
                unsigned d = (unsigned)((rv >> sh) & 0xF);
                if (!d && !st2 && sh) continue;
                st2 = 1;
                lb[li++] = "0123456789abcdef"[d];
              }
            }
            lb[li++] = ' ';
            for (int ni = 0; proc_table[k].name[ni] && ni < 31 && li < 172; ni++)
              lb[li++] = proc_table[k].name[ni];
            lb[li++] = '\n';
            lb[li] = 0;
            uart_puts(lb);
          }
          /* M6/L45: a compat thread parked in a signal-aware wait, or one
             sitting inside a handler, with its whole signal state in one row.
             "st=5 for ever, no [LOSTW]" and "st=5, SIGXCPU pending but
             blocked" look identical in every other record; this row separates
             them.  pend is decimal (0x800000 = SIGXCPU 24, 0x20000000 =
             SIGPWR 30). */
          if (proc_table[k].state == PROC_STATE_BLOCKED ||
              proc_table[k].sig_in_handler || proc_table[k].sig_pending ||
              proc_table[k].sig_pending_dir) {
            uart_puts("[SIGST] slot=");
            print_int(k);
            uart_puts(" pid=");
            print_int(proc_table[k].pid);
            uart_puts(" st=");
            print_int(proc_table[k].state);
            uart_puts(" inh=");
            print_int(proc_table[k].sig_in_handler);
            uart_puts(" susp=");
            print_int(proc_table[k].sig_suspended);
            uart_puts(" fsig=");
            print_int(proc_table[k].sig_frame_sig);
            uart_puts(" pend=");
            print_int((int)proc_table[k].sig_pending);
            uart_puts(" dir=");
            print_int((int)proc_table[k].sig_pending_dir);
            uart_puts(" gpend=");
            print_int((int)(process_group(&proc_table[k])
                                ? process_group(&proc_table[k])->sig_pending
                                : 0));
            uart_puts(" since=");
            print_int((int)(proc_table[k].park_since_ms
                                ? timer_get_ms() - proc_table[k].park_since_ms
                                : 0));
            uart_puts("\n");
          }
        }
      }
      /* The futex queue + flight recorder: which threads are still queued,
         on which keys, and the last operations in order.  Called under
         proc_lock (already held here), which is why the callee does not take
         it again. */
      {
        extern void futex_trace_dump_locked(void) __attribute__((weak));
        if (futex_trace_dump_locked)
          futex_trace_dump_locked();
      }
      /* M6/L45: is Boehm's world still stopped?  A thread sitting in
         GC_suspend_handler_inner's sigsuspend is only released when
         GC_world_is_stopped clears (or GC_stop_count advances and the thread
         gets the restart signal).  Reading the two globals turns "these
         workers look suspended" into "the world was never restarted".
         Offsets are properties of the shipped libmonobdwgc-2.0.so, verified
         with nm: GC_suspend_handler 0x27c6e7, GC_stop_count 0x5b9250,
         GC_world_is_stopped 0x5b9258.  Diagnostic only (read, never write). */
      {
        struct process *g0 = process_group(&proc_table[1]);
        for (int k = 1; k < MAX_PROCESSES; k++) {
          if (proc_table[k].pid == 4 && proc_table[k].is_thread == 0) {
            g0 = &proc_table[k];
            break;
          }
        }
        if (g0 && g0->sig_handler[30] > 0x1000000) {
          uint64_t base = g0->sig_handler[30] - 0x27c6e7;
          uint32_t stopped = 0, sc = 0, ack = 0, ackw = 0;
          if (vm_user_read(g0, base + 0x5b9258, &stopped, 4) == 0 &&
              vm_user_read(g0, base + 0x5b9250, &sc, 4) == 0) {
            /* GC_suspend_ack_sem is a glibc sem_t (64-bit, new_sem): the LOW
               word is the count and the HIGH word is the waiter count.  The
               collector sem_waits once per suspended thread, so a count that
               matches the number of threads parked in GC_suspend_handler
               means every ack arrived and the collector stopped somewhere
               AFTER the handshake. */
            (void)vm_user_read(g0, base + 0x5be728, &ack, 4);
            (void)vm_user_read(g0, base + 0x5be728 + 4, &ackw, 4);
            uart_puts("[GCST] h30=0x");
            uart_print_hex(g0->sig_handler[30]);
            uart_puts(" base=0x");
            uart_print_hex(base);
            uart_puts(" world_stopped=");
            print_int((int)stopped);
            uart_puts(" stop_count=");
            print_int((int)sc);
            uart_puts(" ack_sem=");
            print_int((int)ack);
            uart_puts(" ackw=");
            print_int((int)ackw);
            uart_puts(" grplive=");
            print_int(g0->live_threads);
            uart_puts("\n");
            {
              /* M6/L46: the Boehm-vs-PCB thread diff.
                 GC_stop_world() (0x26f711) does stop_count += 2,
                 world_is_stopped = 1, n = GC_suspend_all(), then sem_waits
                 EXACTLY n times -- n being the number of
                 pthread_kill(SIGPWR) calls that returned 0.  So a thread that
                 Boehm counts but that our side cannot run a handler on keeps
                 the world stopped for ever.  GC_suspend_all's predicate
                 (0x27cc30) is: skip id == pthread_self(); skip flags & 1
                 (+0x28, FINISHED); skip *(u8*)(p+0x29); skip
                 *(u64*)(p+0x20) (single-thread suspend); skip
                 (stop_count_at_suspend & ~1) == GC_stop_count (+0x10).  We
                 walk the same 256 buckets with the same filters and match each
                 entry to our PCB by TCB: glibc's clone() passes
                 CLONE_CHILD_CLEARTID with ctid = &pd->tid, so
                 clear_child_tid - 0x2d0 is the pthread_t Boehm stores at
                 +0x08.  That is a KERNEL-side fact, so the diff never depends
                 on reading another thread's TCB. */
              int pcb_pid[40];
              uint64_t pcb_tcb[40];
              int n_pcbv = 0, n_pcb = 0, n_unreg = 0;
              uint64_t main_tcb = g0->clear_child_tid ? g0->clear_child_tid - 0x2d0 : 0;
              n_pcb = 1; /* the anchor is a task too: live counts it unless it
                            is the collector, which GC_suspend_all skips */
              for (int k = 1; k < MAX_PROCESSES && n_pcbv < 40; k++) {
                struct process *t = &proc_table[k];
                if (!t->is_thread || t->tgid != g0->pid)
                  continue;
                if (t->state == PROC_STATE_FREE || t->state == PROC_STATE_EXITED ||
                    t->state == PROC_STATE_THREAD_DONE)
                  continue;
                pcb_pid[n_pcbv] = t->pid;
                pcb_tcb[n_pcbv] = t->clear_child_tid ? t->clear_child_tid - 0x2d0 : 0;
                n_pcbv++;
                n_pcb++;
              }
              struct gct_ent {
                uint64_t p, id, scat, sus;
                int pid;
                uint8_t fl, b29;
              } ent[24];
              int n_ent = 0, n_live = 0, n_self = 0, n_fin = 0, n_b29 = 0;
              int n_susp = 0, n_epoch = 0, n_norec = 0, n_ent_total = 0;
              static int gct_tables = 2;
              int full_table = (gct_tables > 0);
              if (full_table)
                gct_tables--;
              for (int gb = 0; gb < 256; gb++) {
                uint64_t p = 0;
                if (vm_user_read(g0, base + 0x5b92f0 + (uint64_t)gb * 8, &p, 8) != 0)
                  continue;
                int guard = 0;
                while (p && guard++ < 48) {
                  uint64_t next = 0, id = 0, scat = 0, sus = 0;
                  uint8_t fl = 0, b29 = 0;
                  if (vm_user_read(g0, p, &next, 8) != 0)
                    break;
                  (void)vm_user_read(g0, p + 8, &id, 8);
                  (void)vm_user_read(g0, p + 0x10, &scat, 8);
                  (void)vm_user_read(g0, p + 0x20, &sus, 8);
                  (void)vm_user_read(g0, p + 0x28, &fl, 1);
                  (void)vm_user_read(g0, p + 0x29, &b29, 1);
                  int mpid = -1;
                  if (id && main_tcb && id == main_tcb)
                    mpid = g0->pid;
                  if (id && mpid < 0) {
                    /* The main thread was never cloned, so it has no
                       clear_child_tid; its TCB's tid word still names it. */
                    int32_t mtid = -1;
                    if (vm_user_read(g0, id + 0x2d0, &mtid, 4) == 0 &&
                        mtid == g0->pid)
                      mpid = g0->pid;
                  }
                  for (int q = 0; q < n_pcbv && mpid < 0; q++)
                    if (pcb_tcb[q] && id == pcb_tcb[q]) {
                      mpid = pcb_pid[q];
                      break;
                    }
                  n_ent_total++;
                  if (n_ent < 24) {
                    ent[n_ent].p = p;
                    ent[n_ent].id = id;
                    ent[n_ent].scat = scat;
                    ent[n_ent].sus = sus;
                    ent[n_ent].pid = mpid;
                    ent[n_ent].fl = fl;
                    ent[n_ent].b29 = b29;
                    n_ent++;
                  }
                  if (mpid < 0)
                    n_norec++;
                  else if (mpid == g0->pid)
                    n_self++;
                  else if (fl & 1)
                    n_fin++;
                  else if (b29)
                    n_b29++;
                  else if (sus)
                    n_susp++;
                  else if ((scat & ~1ull) == (uint64_t)sc)
                    n_epoch++;
                  else
                    n_live++;
                  p = next;
                }
              }
              for (int q = 0; q < n_pcbv; q++) {
                int found = 0;
                for (int e = 0; e < n_ent; e++)
                  if (ent[e].pid == pcb_pid[q]) {
                    found = 1;
                    break;
                  }
                if (found)
                  continue;
                n_unreg++;
                struct process *t = &proc_table[pcb_pid[q]];
                struct kline ku;
                kl_init(&ku);
                kl_s(&ku, "[GCT] unreg pid=");
                kl_i(&ku, pcb_pid[q]);
                kl_s(&ku, " tcb=");
                kl_hex(&ku, (unsigned long)pcb_tcb[q]);
                kl_s(&ku, " st=");
                kl_i(&ku, t->state);
                kl_s(&ku, " sys=");
                kl_i(&ku, (long)t->last_syscall);
                kl_s(&ku, " inh=");
                kl_i(&ku, t->sig_in_handler);
                kl_s(&ku, " susp=");
                kl_i(&ku, t->sig_suspended);
                kl_s(&ku, " pend=");
                kl_hex(&ku, (unsigned long)t->sig_pending);
                kl_c(&ku, '\n');
                kl_emit(&ku);
              }
              struct kline ks;
              kl_init(&ks);
              kl_s(&ks, "[GCT] sum ent=");
              kl_i(&ks, n_ent_total);
              kl_s(&ks, " live=");
              kl_i(&ks, n_live);
              kl_s(&ks, " pcb=");
              kl_i(&ks, n_pcb);
              kl_s(&ks, " unreg=");
              kl_i(&ks, n_unreg);
              kl_s(&ks, " norec=");
              kl_i(&ks, n_norec);
              kl_s(&ks, " self=");
              kl_i(&ks, n_self);
              kl_s(&ks, " fin=");
              kl_i(&ks, n_fin);
              kl_s(&ks, " b29=");
              kl_i(&ks, n_b29);
              kl_s(&ks, " susp=");
              kl_i(&ks, n_susp);
              kl_s(&ks, " epoch=");
              kl_i(&ks, n_epoch);
              kl_s(&ks, " anchor=");
              kl_i(&ks, g0->state);
              kl_c(&ks, '\n');
              kl_emit(&ks);
              {
                static int gct_row_budget = 120;
                for (int e = 0; e < n_ent && gct_row_budget > 0; e++) {
                  struct process *t =
                      (ent[e].pid > 0 && ent[e].pid < MAX_PROCESSES)
                          ? &proc_table[ent[e].pid] : 0;
                  /* Full tables for the first two dumps; afterwards only the
                     rows that can explain a wedge: an entry with no live PCB,
                     or one that passes the plant filter (an unacked plant). */
                  int interesting = full_table || ent[e].pid < 0 || !t;
                  if (!interesting && !(ent[e].fl & 1) && !ent[e].b29 &&
                      !ent[e].sus && (ent[e].scat & ~1ull) != (uint64_t)sc)
                    interesting = 1;
                  if (!interesting)
                    continue;
                  gct_row_budget--;
                  struct kline ke;
                  kl_init(&ke);
                  kl_s(&ke, "[GCT] e p=");
                  kl_hex(&ke, (unsigned long)ent[e].p);
                  kl_s(&ke, " pt=");
                  kl_hex(&ke, (unsigned long)ent[e].id);
                  kl_s(&ke, " pid=");
                  kl_i(&ke, ent[e].pid);
                  kl_s(&ke, " fl=");
                  kl_hex(&ke, ent[e].fl);
                  kl_s(&ke, " b29=");
                  kl_i(&ke, ent[e].b29);
                  kl_s(&ke, " sus=");
                  kl_i(&ke, ent[e].sus ? 1 : 0);
                  kl_s(&ke, " scat=");
                  kl_hex(&ke, (unsigned long)ent[e].scat);
                  kl_s(&ke, " stop=");
                  kl_i(&ke, (int)sc);
                  if (t) {
                    kl_s(&ke, " st=");
                    kl_i(&ke, t->state);
                    kl_s(&ke, " th=");
                    kl_i(&ke, t->is_thread);
                    kl_s(&ke, " tg=");
                    kl_i(&ke, t->tgid);
                    kl_s(&ke, " inh=");
                    kl_i(&ke, t->sig_in_handler);
                    kl_s(&ke, " susp=");
                    kl_i(&ke, t->sig_suspended);
                    kl_s(&ke, " pend=");
                    kl_hex(&ke, (unsigned long)t->sig_pending);
                    kl_s(&ke, " sys=");
                    kl_i(&ke, (long)t->last_syscall);
                    kl_s(&ke, " rt=");
                    kl_i(&ke, (long)t->last_ret);
                  } else {
                    kl_s(&ke, " norec=1");
                  }
                  kl_c(&ke, '\n');
                  kl_emit(&ke);
                }
              }
            }
          }
        }
      }
      /* A wedge must name the contention, not just the CPU states: a ylock
       * held by a parked thread and the pids queued behind it is the whole
       * story of a filesystem deadlock, and printing it costs nothing when the
       * machine is already stuck. */
      lock_audit_dump_ylocks();
      lock_audit_dump_locks();
      uart_puts("[IDLESTUCK] claims:");
      /* GB-057: `c<N>=<pid>/<idle_rounds>`.  The second field is this CPU's own
         idle-round count, so a claim held by a CPU that never returns to idle
         is visible at a glance: a small count beside a live pid means that CPU
         stopped idling, i.e. it is spinning somewhere with the claim pinned.
         GB-146-B adds `<stage>`: where the CPU last parked (0 normal, 1 in the
         scheduler switch, 2 entering user space), so a claim that never returns
         to idle also says WHERE it is parked. */
      for (int c = 0; c < MAX_CPUS; c++) {
        uart_puts(" c");
        print_int(c);
        uart_puts("=");
        print_int(cpu_current_pids[c]);
        uart_puts("/");
        print_int(sched_idle_rounds_cpu[c]);
        uart_puts("/");
        print_int(lockdiag_stage((uint32_t)c));
      }
      uart_puts(" lock_owner=");
      print_int((int)proc_lock.owner);
      uart_puts(" locked=");
      print_int((int)proc_lock.locked);
      uart_puts(" park_returns=");
      print_int(poll_park_returns);
      uart_puts(" lock_addr=");
      uart_print_hex((uint64_t)&proc_lock);
      uart_puts("\n");
      /* GB-229: per-CPU proc_lock acquire/release sequence in the same dump as
         the locked/owner words: last_op=release with locked=1 names a lost
         unlock; last_op=acquire with the owner's wd_rip outside proc_lock names
         a resume path that left it held. */
      {
        extern int proclock_hold_snapshot(uint32_t cpu, proclock_hold_t *out);
        proclock_hold_t ph;
        for (int c = 0; c < MAX_CPUS; c++) {
          if (!proclock_hold_snapshot((uint32_t)c, &ph))
            continue;
          uart_puts("[PROCLOCK-HOLD] cpu=");
          print_int(c);
          uart_puts(" acq=");
          print_int((int)ph.acq);
          uart_puts(" rel=");
          print_int((int)ph.rel);
          uart_puts(" last=");
          uart_puts(ph.last_op == 2 ? "release"
                                    : ph.last_op == 1 ? "acquire" : "none");
          uart_puts(" last_ms=");
          print_int((int)ph.last_ms);
          uart_puts(" site=");
          uart_print_hex(ph.site);
          /* GB-235: the acquire's caller-caller — the line that called the
             acquire wrapper.  `site` names the wrapper itself. */
          uart_puts(" owner_site3=");
          uart_print_hex(ph.site3);
          uart_puts(" rel_site=");
          uart_print_hex(ph.rel_site);
          uart_puts(" iretq_ms=");
          print_int((int)ph.iretq_ms);
          uart_puts(" locked_at_iretq=");
          print_int(ph.locked_at_iretq);
          /* GB-240: the detector section's entry/exit/stage for this CPU. */
          uart_puts(" det_entry=");
          print_int((int)ph.det_entry_ms);
          uart_puts(" det_exit=");
          print_int((int)ph.det_exit_ms);
          uart_puts(" det_stage=");
          print_int(ph.det_stage);
          uart_puts(" dump_self=");
          print_int(ph.dump_self);
          uart_puts("\n");
        }
      }
      /* GB-146-B: a wedge must name the lock, its holder (pid + acquisition
         site) and the blocked transit (waiter pid + scheduler stage + sites),
         not just `lock_owner=6`.  lockdiag_snapshot reads the per-CPU wait
         record and held-lock stack the arch lock code already keeps; on ARM it
         returns 0 and this prints nothing extra. */
      {
        extern uint64_t watchdog_cpu_rip(uint32_t cpu);
        extern int watchdog_cpu_pid(uint32_t cpu);
        lockdiag_t ld;
        for (int c = 0; c < MAX_CPUS; c++) {
          if (!lockdiag_snapshot((uint32_t)c, &ld))
            continue;
          uart_puts("[LOCKDIAG] wait_cpu=");
          print_int(ld.wait_cpu);
          uart_puts(" lock=");
          uart_print_hex(ld.addr);
          uart_puts(" owner_cpu=");
          print_int(ld.owner_cpu);
          uart_puts(" owner_pid=");
          print_int(ld.owner_cpu >= 0 ? cpu_current_pids[ld.owner_cpu] : -1);
          uart_puts(" owner_site=");
          uart_print_hex(ld.owner_site);
          uart_puts(" owner_site2=");
          uart_print_hex(ld.owner_site2);
          uart_puts(" wait_pid=");
          print_int(ld.wait_cpu >= 0 ? cpu_current_pids[ld.wait_cpu] : -1);
          uart_puts(" wait_stage=");
          print_int((int)ld.wait_stage);
          uart_puts(" wait_pc=");
          uart_print_hex(ld.wait_pc);
          uart_puts(" wait_pc2=");
          uart_print_hex(ld.wait_pc2);
          uart_puts(" owner_wd_rip=");
          uart_print_hex(ld.owner_cpu >= 0
                             ? watchdog_cpu_rip((uint32_t)ld.owner_cpu)
                             : 0);
          uart_puts(" owner_wd_pid=");
          print_int(ld.owner_cpu >= 0
                        ? watchdog_cpu_pid((uint32_t)ld.owner_cpu)
                        : -1);
          /* GB-240: the OWNER CPU's detector stamp on the LOCKDIAG row. */
          {
            proclock_hold_t oph;
            if (ld.owner_cpu >= 0 && ld.owner_cpu < MAX_CPUS &&
                proclock_hold_snapshot((uint32_t)ld.owner_cpu, &oph)) {
              uart_puts(" det_entry=");
              print_int((int)oph.det_entry_ms);
              uart_puts(" det_exit=");
              print_int((int)oph.det_exit_ms);
              uart_puts(" det_stage=");
              print_int(oph.det_stage);
              uart_puts(" dump_self=");
              print_int(oph.dump_self);
              /* GB-241: is the watched owner executing a USER VA?  The
                 watchdog records its last RIP; the kernel image is at
                 0x70000000 and user windows are below it (user stacks) or at
                 USER_VA_BASE+ (images/heaps).  Stated as the definition used. */
              {
                uint64_t orip = watchdog_cpu_rip((uint32_t)ld.owner_cpu);
                uart_puts(" owner_in_user=");
                print_int(orip != 0 &&
                          (orip < 0x70000000ULL || orip >= USER_VA_BASE));
              }
            }
          }
          uart_puts("\n");
        }
        if (lockdiag_last_stallbreak(&ld)) {
          uart_puts("[STALLBREAK-DIAG] lock=");
          uart_print_hex(ld.addr);
          uart_puts(" owner_cpu=");
          print_int(ld.owner_cpu);
          uart_puts(" owner_pid=");
          print_int(ld.owner_cpu >= 0 ? cpu_current_pids[ld.owner_cpu] : -1);
          uart_puts(" owner_site=");
          uart_print_hex(ld.owner_site);
          uart_puts(" owner_site2=");
          uart_print_hex(ld.owner_site2);
          uart_puts(" wait_cpu=");
          print_int(ld.wait_cpu);
          uart_puts(" wait_pid=");
          print_int(ld.wait_cpu >= 0 ? cpu_current_pids[ld.wait_cpu] : -1);
          uart_puts(" wait_stage=");
          print_int((int)ld.wait_stage);
          uart_puts(" wait_pc=");
          uart_print_hex(ld.wait_pc);
          uart_puts(" wait_pc2=");
          uart_print_hex(ld.wait_pc2);
          uart_puts("\n");
        }
      }
      spinlock_release_irqrestore(&proc_lock, dflags);
      proclock_dump_note(0); /* GB-241: dump no longer holds proc_lock */
    }

    /* GB-057: any idle entry must not still hold a claim -- see
       idle_claim_check() for why this is called at every park site. */
    idle_claim_check();
    {
      uint32_t kc = get_cpuid();
      if (kc < MAX_CPUS)
        __atomic_store_n(&sched_tpc[kc].kick_pending, 0, __ATOMIC_SEQ_CST);
    }
    // Track idle time: record entry, WFI, accumulate on wake
    uint64_t idle_start = timer_get_ms();
    safe_wfi();
    interrupts_disable();
    uint64_t idle_end = timer_get_ms();
    uint32_t cpu = get_cpuid();
    if (cpu < MAX_CPUS) {
      if (!__atomic_exchange_n(&cpu_seen[cpu], 1, __ATOMIC_SEQ_CST)) {
        // First time this CPU is seen: record it lock-free so the idle
        // path adds no lock contention to the scheduler/interrupt paths.
        __atomic_fetch_add(&cpus_seen_count, 1, __ATOMIC_SEQ_CST);
      }
      if (idle_end > idle_start) {
        cpu_idle_time[cpu] += (idle_end - idle_start);
      }
    }
  }
}

int process_get_used_blocks(void) {
  return frame_blocks_used_count();
}

int process_get_total_blocks(void) {
  return frame_block_count();
}

int process_get_info_list(struct sys_procinfo* list, int max_procs) {
  int count = 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (int i = 0; i < MAX_PROCESSES && count < max_procs; i++) {
    if (proc_table[i].state != PROC_STATE_FREE && !proc_table[i].is_thread) {
      list[count].pid = proc_table[i].pid;
      list[count].parent_pid = proc_table[i].parent_pid;
      list[count].state = proc_table[i].state;
      int k = 0;
      while (proc_table[i].name[k] && k < 31) {
        list[count].name[k] = proc_table[i].name[k];
        k++;
      }
      list[count].name[k] = '\0';
      count++;
    }
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return count;
}

int process_get_live_count(void) {
  int n = __atomic_load_n(&g_live_proc_count, __ATOMIC_ACQUIRE);
  return n > 0 ? n : 0;
}

int process_get_num_cpus(void) {
  int n = __atomic_load_n(&cpus_seen_count, __ATOMIC_RELAXED);
  // Fall back to the static ceiling until at least one CPU has been seen
  // (e.g. very early boot, before the first idle).
  return (n > 0) ? n : MAX_CPUS;
}

uint64_t process_get_total_idle_ms(void) {
  uint64_t total = 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (int i = 0; i < MAX_CPUS; i++) {
    total += cpu_idle_time[i];
  }
  spinlock_release_irqrestore(&proc_lock, flags);
  return total;
}

void sched_acct_tick(void) {
  if (!scheduler_started)
    return;
  uint64_t now = timer_get_us();
  uint64_t ws = __atomic_load_n(&acct_win_start_us, __ATOMIC_ACQUIRE);
  if (ws != 0 && (now <= ws || now - ws < ACCT_WINDOW_US))
    return;
  uint64_t f = spinlock_acquire_irqsave(&acct_lock);
  acct_rollover_locked(timer_get_us());
  spinlock_release_irqrestore(&acct_lock, f);
}

static void copy_cstr(char *dst, uint32_t cap, const char *src) {
  if (!dst || cap == 0)
    return;
  uint32_t i = 0;
  if (src) {
    for (; i + 1 < cap && src[i]; i++)
      dst[i] = src[i];
  }
  dst[i] = '\0';
}

void process_get_mem_summary(uint64_t *total_bytes_out,
                             uint64_t *used_bytes_out,
                             uint64_t *free_bytes_out,
                             uint64_t *cached_bytes_out,
                             uint64_t *blk_cache_bytes_out) {
  /* Reclaim parked zombies, deferred page-table roots, dead virtual displays,
   * and unattached RMID SHM segments before reading physical frame counters.
   * Only runs from a live scheduled context with no spinlocks held so EL1
   * unit tests and lock-ordering invariants stay intact. */
  if (current_process() != 0 && !lock_audit_in_irq() &&
      lock_audit_held_depth() == 0) {
    (void)process_reap_parked_now();
  }

  uint64_t total_f = (uint64_t)frame_total_count();
  int used_i = frame_used_count();
  uint64_t used_f = used_i > 0 ? (uint64_t)used_i : 0;
  if (used_f > total_f) used_f = total_f;

  uint64_t blk_f = 0;
  if (blk_cache_is_ready()) {
    struct blk_cache_stats bcs;
    bcs.bytes = 0;
    blk_cache_get_stats(&bcs);
    blk_f = bcs.bytes / FRAME_SIZE;
  }

  uint64_t clean_pc_f = 0;
  if (pcache_is_ready() && !lock_audit_in_irq() &&
      lock_audit_held_depth() == 0) {
    struct pcache_stats pcs;
    pcs.resident_pages = 0;
    pcs.dirty_pages = 0;
    pcache_get_stats(&pcs);
    if (pcs.resident_pages > pcs.dirty_pages)
      clean_pc_f = pcs.resident_pages - pcs.dirty_pages;
  }

  uint64_t reclaimable_f = blk_f + clean_pc_f;
  if (reclaimable_f > used_f)
    reclaimable_f = used_f;
  uint64_t active_used_f = used_f - reclaimable_f;

  /* Partition the reclaimable total so blk + clean page cache == cached even
   * when the headroom clamp above trimmed it. */
  uint64_t blk_kept_f = blk_f;
  if (blk_kept_f > reclaimable_f)
    blk_kept_f = reclaimable_f;

  if (total_bytes_out) *total_bytes_out = total_f * FRAME_SIZE;
  if (used_bytes_out) *used_bytes_out = active_used_f * FRAME_SIZE;
  if (free_bytes_out) *free_bytes_out = (total_f - active_used_f) * FRAME_SIZE;
  if (cached_bytes_out) *cached_bytes_out = reclaimable_f * FRAME_SIZE;
  if (blk_cache_bytes_out) *blk_cache_bytes_out = blk_kept_f * FRAME_SIZE;
}

int process_get_sysstat(struct sys_stat *out) {
  if (!out)
    return -EINVAL;
  kmemset(out, 0, sizeof(*out));
  sched_acct_tick();

  out->version = SYSSTAT_VERSION;
  out->uptime_ms = timer_get_ms();

  uint32_t ncpu = (uint32_t)process_get_num_cpus();
  if (ncpu == 0) ncpu = 1;
  if (ncpu > SYSSTAT_MAX_CPUS) ncpu = SYSSTAT_MAX_CPUS;
  out->num_cpus = ncpu;

  {
    uint64_t cached_bytes = 0;
    uint64_t blk_bytes = 0;
    process_get_mem_summary(&out->mem_total_bytes, &out->mem_used_bytes,
                            &out->mem_free_bytes, &cached_bytes, &blk_bytes);
    out->mem_blk_cache_bytes = blk_bytes;
    uint64_t cached_kib = cached_bytes >> 10;
    out->mem_cached_kib =
        (cached_kib > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)cached_kib;
  }

  uint32_t total_procs = 0;
  uint32_t total_threads = 0;
  uint32_t count = 0;
  uint64_t proc_mem_bytes = 0;
  uint64_t pflags = spinlock_acquire_irqsave(&proc_lock);

  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *p = &proc_table[i];
    if (p->is_thread)
      continue;
    if (p->state == PROC_STATE_ALLOCATED || !process_group_alive_locked(p))
      continue;

    uint32_t tcnt = 1;
    int32_t rep_state = p->state;
    if (!p->is_kernel_process &&
        (p->live_threads > 1 || p->state == PROC_STATE_THREAD_DONE)) {
      uint32_t found = 0;
      int32_t best_st = p->state;
      for (int j = 1; j < MAX_PROCESSES; j++) {
        struct process *m = &proc_table[j];
        if (m->tgid != p->pid)
          continue;
        if (m->state == PROC_STATE_FREE || m->state == PROC_STATE_EXITED ||
            m->state == PROC_STATE_THREAD_DONE || m->state == PROC_STATE_ALLOCATED)
          continue;
        found++;
        if (m->state == PROC_STATE_RUNNING) {
          best_st = PROC_STATE_RUNNING;
        } else if (m->state == PROC_STATE_READY && best_st != PROC_STATE_RUNNING) {
          best_st = PROC_STATE_READY;
        } else if (best_st == PROC_STATE_THREAD_DONE) {
          best_st = m->state;
        }
      }
      if (found > 0) {
        tcnt = found;
        rep_state = best_st;
      }
    }

    total_procs++;
    total_threads += tcnt;

    uint64_t pmem = 0;
    uint64_t pvs = 0;
    if (p->as) {
      (void)vm_as_mem_stats(p->as, &pmem, &pvs);
    } else if (p->phys_block_idx >= 0) {
      pmem = USER_REGION_SIZE;
      pvs = p->is_kernel_process ? 0 : USER_REGION_SIZE;
    }
    /* Sum every live user program, including groups past the procs[] entry
     * cap, so mem_proc_bytes is the true program-memory total.  Kernel
     * processes are deliberately excluded: their static regions are kernel
     * memory and belong to the "other" category, not to programs. */
    if (!p->is_kernel_process)
      proc_mem_bytes += pmem;

    if (count < SYSSTAT_MAX_PROCS) {
      struct sys_proc_stat *ent = &out->procs[count];
      ent->pid = p->pid;
      ent->parent_pid = p->parent_pid;
      ent->state = rep_state;
      ent->thread_count = tcnt;
      ent->flags = 0;
      if (p->is_kernel_process)
        ent->flags |= SYSSTAT_PF_KERNEL | SYSSTAT_PF_PROTECTED;
      if (g_protected_init_pid > 0 && p->pid == g_protected_init_pid)
        ent->flags |= SYSSTAT_PF_PROTECTED;
      if (p->abi_flags & PROC_FLAG_LINUX_ABI)
        ent->flags |= SYSSTAT_PF_COMPAT;

      if (p->name[0]) {
        const char *bn = p->name;
        for (const char *s = p->name; *s; s++) {
          if (*s == '/' && s[1] != '\0')
            bn = s + 1;
        }
        copy_cstr(ent->name, SYSSTAT_NAME_MAX, bn);
      } else if (p->is_kernel_process) {
        copy_cstr(ent->name, SYSSTAT_NAME_MAX, "[kernel]");
      } else {
        ent->name[0] = '\0';
      }

      if (p->exe_path[0]) {
        copy_cstr(ent->exe_path, SYSSTAT_PATH_MAX, p->exe_path);
      } else if (p->is_kernel_process) {
        copy_cstr(ent->exe_path, SYSSTAT_PATH_MAX, "[kernel]");
      } else if (p->name[0]) {
        uint32_t pos = 0;
        if (p->name[0] != '/')
          ent->exe_path[pos++] = '/';
        copy_cstr(ent->exe_path + pos, SYSSTAT_PATH_MAX - pos, p->name);
      } else {
        ent->exe_path[0] = '\0';
      }

      ent->mem_bytes = pmem;
      ent->mem_vsize_bytes = pvs;
      count++;
    }
  }

  /* Populate CPU telemetry consistently under leaf acct_lock. */
  {
    uint64_t af = spinlock_acquire_irqsave(&acct_lock);
    uint64_t now_us = timer_get_us();
    out->sample_seq = acct_win_seq;
    out->cpu_window_valid = (acct_win_seq > 0) ? 1u : 0u;
    uint32_t total_pct = 0;
    for (uint32_t c = 0; c < ncpu; c++) {
      uint32_t cp = (c < MAX_CPUS) ? acct_cpu_last_pct_x10[c] : 0u;
      if (cp > 1000u) cp = 1000u;
      out->cpu_pct_x10[c] = cp;
      total_pct += cp;
    }
    out->total_cpu_pct_x10 = total_pct;
    uint32_t max_proc_pct = ncpu * 1000u;
    for (uint32_t k = 0; k < count; k++) {
      int pid = out->procs[k].pid;
      uint32_t ppct = (acct_proc[pid].gen == acct_slot_gen[pid])
                          ? acct_proc[pid].last_pct_x10 : 0u;
      if (ppct > max_proc_pct) ppct = max_proc_pct;
      out->procs[k].cpu_pct_x10 = ppct;
      uint64_t ctime = acct_grp_us[pid];
      for (int c = 0; c < MAX_CPUS; c++) {
        if (acct_cpu[c].run_pid >= 0 && acct_cpu[c].run_tgid == pid &&
            acct_cpu[c].slice_t0 > 0 && now_us > acct_cpu[c].slice_t0) {
          ctime += now_us - acct_cpu[c].slice_t0;
        }
      }
      out->procs[k].cpu_time_us = ctime;
    }
    spinlock_release_irqrestore(&acct_lock, af);
  }

  out->mem_proc_bytes = proc_mem_bytes;
  out->proc_count = count;
  out->total_proc_count = total_procs;
  out->thread_total_count = total_threads;
  spinlock_release_irqrestore(&proc_lock, pflags);
  return 0;
}

int process_sysstat_to_user(struct process *caller, uint64_t user_dst,
                            uint64_t size) {
  if (!user_dst || size < sizeof(struct sys_stat))
    return -EINVAL;
  if (!caller)
    return -EINVAL;
  struct process *grp = process_group(caller);
  if (!grp)
    return -EINVAL;
  if (process_user_ok(caller, user_dst, sizeof(struct sys_stat), 1) != 0)
    return -EFAULT;

  ylock_acquire(&sysstat_buf_lock);
  if (!sysstat_stage) {
    int npages = (int)((sizeof(struct sys_stat) + FRAME_SIZE - 1) / FRAME_SIZE);
    uint64_t phys = frame_alloc_contig(npages);
    if (!phys) {
      ylock_release(&sysstat_buf_lock);
      return -ENOMEM;
    }
    sysstat_stage = (struct sys_stat *)phys_to_virt(phys);
  }
  int rc = process_get_sysstat(sysstat_stage);
  if (rc == 0) {
    if (grp->as) {
      if (vm_kwrite(grp, user_dst, sysstat_stage,
                    (int)sizeof(struct sys_stat)) != 0)
        rc = -EFAULT;
    } else {
      if (process_user_ok(caller, user_dst, sizeof(struct sys_stat), 1) != 0) {
        rc = -EFAULT;
      } else {
        uint64_t off = user_dst - USER_VIRT_BASE;
        volatile uint8_t *dst =
            (volatile uint8_t *)phys_to_virt(grp->user_phys_base + off);
        const uint8_t *src = (const uint8_t *)sysstat_stage;
        for (uint64_t i = 0; i < sizeof(struct sys_stat); i++)
          dst[i] = src[i];
      }
    }
  }
  ylock_release(&sysstat_buf_lock);
  return rc;
}

/* ------------------------------------------------------------------ */
/* Phase 4 (memory): per-process heap break and anonymous mmap.        */
/*                                                                    */
/* The whole 32MB user region is already mapped (2MB blocks), so      */
/* brk/mmap/munmap are pure region-carving bookkeeping: no page-table */
/* changes are needed. See the layout constants in process.h.         */
/* ------------------------------------------------------------------ */

/* brk(addr): set the heap break to addr if it is inside the heap
 * region, else leave it unchanged and return -1 (ENOMEM).
 * brk(0): return the current break.
 * Returns 0 on success (or, for brk(0), the current break). */
int64_t sys_brk(uint64_t addr) {
  struct process *cur = current_process();
  if (!cur)
    return -EINVAL;
  cur = process_group(cur); /* P1 (D7): the heap break is group state */

  if (addr == 0)
    return (int64_t)cur->heap_brk;

  if (cur->as) {
    /* P2.3 (S3, design section 4.1): the v2 heap range.  Extending the
       break only grows the HEAP region; pages materialize on touch.  A
       shrink does NOT unmap (Linux-like; madvise(DONTNEED) reclaims). */
#ifdef __x86_64__
    if (cur->abi_flags & PROC_FLAG_LINUX_IA32) {
      uint64_t lo = cur->ia32_brk_base ? cur->ia32_brk_base : 0x08000000ULL;
      uint64_t hi = (lo < KIMG_BASE) ? KIMG_BASE : 0xF7000000ULL;
      if (addr < lo || addr > hi)
        return -ENOMEM;
    } else
#endif
    if (addr < USER_HEAP_BASE_V2 || addr > USER_HEAP_LIMIT_V2) {
      return -ENOMEM;
    }
    uint64_t old = cur->heap_brk;
    if (addr < old) {
      /* Linux unmaps the whole pages above the new break (do_munmap of
         [PAGE_ALIGN(new), PAGE_ALIGN(old))), so a later grow faults fresh
         zero pages.  This kernel only moved heap_brk: the old pages stayed
         mapped with their previous contents.  glibc's calloc trusts
         MORECORE_CLEARS (=1 on Linux): after malloc_trim shrinks the heap via
         brk, a later calloc from regrown top space skips memset and hands out
         stale bytes.  Measured: calltest.c calloc returns 0xAA after
         malloc_trim; and in Steam-spawned gldriverquery ld.so's link_map
         l_libname became stale heap garbage (0x1001E79) while dlopening
         libelf.so.1. */
      uint64_t rel_lo = (addr + 0xFFFULL) & ~0xFFFULL;
      uint64_t rel_hi = (old + 0xFFFULL) & ~0xFFFULL;
      if (rel_hi > rel_lo)
        (void)vm_unmap_span(cur->as, rel_lo, rel_hi - rel_lo);
    }
    if (addr > old) {
      uint64_t base = (old + 0xFFF) & ~0xFFFULL;
      uint64_t end = (addr + 0xFFF) & ~0xFFFULL;
      if (end > base) {
        /* P2.5 (S5): the loader usually reserves the whole HEAP slot
           demand-zero, so a grow inside it is already backed.  But the slot is
           NOT always one region: a partial mprotect, a partial munmap or any
           other split leaves several adjacent fragments, and every later grow
           must still work (Linux's brk extends the data segment whatever its
           VMA count).

           The old single-region test (`one region must cover [base,end)`) then
           fell through to an insert of the WHOLE span, which overlapped the
           surviving fragment and answered -ENOMEM -- so one mprotect of one
           heap page made every future brk grow fail for the life of the
           process (measured: src/user/linux_probe_vmcommit.c "brk grow across
           split heap" row: host ok / guest FAIL, grow returned the OLD break).
           Walk the span instead: accept HEAP fragments, insert only the
           uncovered tail, refuse only a FOREIGN region in the way. */
        uint64_t cur_va = base;
        while (cur_va < end) {
          struct vm_region *r = vm_region_find(cur->as, cur_va);
          if (!r) {
            if (vm_region_insert(cur->as, cur_va, end - cur_va,
                                 VM_PROT_READ | VM_PROT_WRITE, VMK_HEAP,
                                 VM_MAP_PRIVATE, 0, 0) != 0)
              return -ENOMEM;
            break; /* the insert either merged or covered the rest */
          }
          if (r->kind != VMK_HEAP)
            return -ENOMEM; /* the break would swallow a foreign mapping */
          /* A HEAP fragment counts whatever its protection: it is still the
             data segment, and Linux's brk moves the break over a read-only
             data page without complaint (only a *foreign* VMA is a conflict). */
          uint64_t rend = r->base + r->len;
          if (rend > end || rend <= cur_va)
            break; /* this fragment (already) covers the rest */
          cur_va = rend;
        }
      }
    }
    cur->heap_brk = addr;
    return 0;
  }

  if (addr < USER_HEAP_BASE || addr > USER_HEAP_TOP)
    return -ENOMEM;

  cur->heap_brk = addr;
  return 0;
}

/* First-fit carve of `len` bytes from the anonymous area. Returns the
 * mapped VA (>= USER_MMAP_BASE) or a negative errno. addr: hint, only
 * honored when non-zero; len is rounded up to a page cache line. */
int64_t sys_mmap(int64_t addr, uint64_t len, int prot, int flags) {
  struct process *cur = current_process();
  if (!cur)
    return -EINVAL;
  cur = process_group(cur); /* P1 (D7): anon maps are group state */
  if (len == 0)
    return -EINVAL;
  /* Only anonymous private mappings are supported so far.  The flag
     bits are the conventional glibc numbers (MAP_SHARED 1, MAP_PRIVATE
     2, MAP_FIXED 0x10, MAP_ANONYMOUS 0x20) so sys/mman.h in the sysroot
     can expose the standard values unchanged. */
  if (!(flags & 0x20)) /* MAP_ANONYMOUS */
    return -ENOTSUP;
  if (flags & 0x10) /* MAP_FIXED: hint must be honored; not supported */
    return -ENOTSUP;

  /* Round length up to 16 bytes (conservative page-cache granularity). */
  uint64_t rlen = (len + 15) & ~(uint64_t)15;
  if (rlen < len)
    return -ENOMEM; /* overflow */

  uint64_t probe = USER_MMAP_BASE;
  if (addr >= USER_MMAP_BASE && addr < USER_MMAP_LIMIT)
    probe = addr;

  uint64_t flags_local = spinlock_acquire_irqsave(&proc_lock);

  /* First fit: walk the committed entries; find the first free span. */
  while (probe + rlen <= USER_MMAP_LIMIT) {
    int ok = 1;
    for (int i = 0; i < cur->anon_map_count; i++) {
      uint64_t s1 = cur->anon_maps[i].addr;
      uint64_t e1 = s1 + cur->anon_maps[i].len;
      uint64_t s2 = probe;
      uint64_t e2 = probe + rlen;
      if (s1 < e2 && s2 < e1) { /* overlap */
        ok = 0;
        probe = e1; /* skip past this committed region and retry */
        break;
      }
    }
    if (ok)
      break;
  }
  if (probe + rlen > USER_MMAP_LIMIT) {
    spinlock_release_irqrestore(&proc_lock, flags_local);
    return -ENOMEM;
  }
  if (cur->anon_map_count >= USER_ANON_MAX_REGS) {
    spinlock_release_irqrestore(&proc_lock, flags_local);
    return -ENOMEM;
  }

  cur->anon_maps[cur->anon_map_count].addr = probe;
  cur->anon_maps[cur->anon_map_count].len = rlen;
  cur->anon_map_count++;
  spinlock_release_irqrestore(&proc_lock, flags_local);

  return (int64_t)probe;
}

/* munmap(addr, len): remove a committed anonymous region. */
int sys_munmap(uint64_t addr, uint64_t len) {
  struct process *cur = current_process();
  if (!cur)
    return -EINVAL;
  cur = process_group(cur); /* P1 (D7): anon maps are group state */
  if (cur->as)
    return vm_munmap_range(cur, addr, len); /* P2.3 (S3): v2 path */
  if (addr < USER_MMAP_BASE || addr >= USER_MMAP_LIMIT)
    return -EINVAL;

  uint64_t flags_local = spinlock_acquire_irqsave(&proc_lock);
  for (int i = 0; i < cur->anon_map_count; i++) {
    if (cur->anon_maps[i].addr == addr) {
      /* Compact the table. */
      for (int j = i; j < cur->anon_map_count - 1; j++)
        cur->anon_maps[j] = cur->anon_maps[j + 1];
      cur->anon_map_count--;
      spinlock_release_irqrestore(&proc_lock, flags_local);
      return 0;
    }
  }
  spinlock_release_irqrestore(&proc_lock, flags_local);
  return -EINVAL;
}

/* --------------------------------------------------------------------------
 * P2.3 (S3; design sections 4.1/4.2/5.4): mmap family v2 + fault exit.
 * Trap.c dispatches here; v2 processes (p->as != NULL) take the AS region
 * machinery in vm.c, v1 processes keep the legacy anon_maps behavior.
 * ------------------------------------------------------------------------ */

/* SYS_MMAP (62), 6-arg Linux shape.  v1: fd/offset (and the prot field)
 * were not honored before, and still are not -- reject fd >= 0 with
 * -ENOTSUP rather than silently ignoring it. */
int64_t sys_mmap6(uint64_t addr, uint64_t len, int64_t prot, int64_t flags,
                  int64_t fd, uint64_t offset) {
  struct process *cur = current_process();
  if (!cur)
    return -EINVAL;
  /* Linux mmap's fd is an `int`: musl passes -1 as 0x00000000FFFFFFFF (a
     zero-extended 32-bit -1), which an int64 read sees as +4294967295 and
     rejects as EBADF.  Sign-extend the low 32 bits before any check. */
  int fd32 = (int)(int32_t)fd;
  cur = process_group(cur); /* anon maps are group state (P1 D7) */
  if (cur->as) {
    if (fd32 >= 0 && fd32 >= MAX_OPEN_FDS)
      return -EBADF;
    if (offset & 0xFFF)
      return -EINVAL;
    return vm_mmap(cur, addr, len, (uint16_t)prot, (uint32_t)flags, fd32,
                   offset);
  }
  if (fd32 >= 0)
    return -ENOTSUP; /* v1 has no fd-backed mappings */
  if (offset != 0)
    return -EINVAL;
  if (prot != 0 && (prot & ~(int64_t)(VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC)))
    return -EINVAL;
  return sys_mmap((int64_t)addr, len, (int)prot, (int)flags);
}

/* SYS_MPROTECT (81): v2 only; v1's whole region is already mapped and
 * uniformly RWX, so a same-set request is a no-op and anything else is
 * -ENOTSUP (invented here rather than silently lying). */
int64_t sys_mprotect(uint64_t addr, uint64_t len, int64_t prot) {
  struct process *cur = current_process();
  if (!cur)
    return -EINVAL;
  cur = process_group(cur);
  if (cur->as)
    return vm_mprotect(cur, addr, len, (uint16_t)prot);
  if ((addr & 0xFFF) || len == 0)
    return -EINVAL;
  if (addr < USER_VIRT_BASE || addr + len > USER_VIRT_BASE + USER_REGION_SIZE)
    return -ENOMEM;
  if ((prot & ~(int64_t)(VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC)) != 0)
    return -EINVAL;
  return 0;
}

/* SYS_MADVISE (82): advisory; v2 zaps on DONTNEED/FREE, v1 has nothing
 * to reclaim (its pages are pre-mapped) so it is a pure no-op. */
int64_t sys_madvise(uint64_t addr, uint64_t len, int64_t advice) {
  struct process *cur = current_process();
  if (!cur)
    return -EINVAL;
  cur = process_group(cur);
  if (cur->as)
    return vm_madvise(cur, addr, len, (int)advice);
  if ((addr & 0xFFF) || len == 0)
    return -EINVAL;
  if (addr < USER_VIRT_BASE || addr + len > USER_VIRT_BASE + USER_REGION_SIZE)
    return -EINVAL;
  (void)advice;
  return 0;
}

/* SYS_MEMFD_CREATE (80, design section 4.3): (name*, flags) -> fd.  The
 * name is accepted for compat and not retained (recorded: flags). */
int64_t sys_memfd_create(uint64_t name, int64_t flags) {
  struct process *cur = current_process();
  if (!cur)
    return -EINVAL;
  /* v2: the (optional) name must at least be a readable user string. */
  if (name && cur->as && vm_range_ok(cur, name, 1, 0) != 0)
    return -EFAULT;
  return file_memfd_create(cur, (const char *)name, (int)flags);
}

/* Design section 5.4: the fault paths (ARM EL0 abort / x64 #PF) call
 * this once they have decided the process must die.  Status is
 * signal-shaped (SIGSEGV = 11) via the group_teardown marker; the
 * ordinary exit machinery drains the group and reaps it. */
void process_fault_set_status(struct trap_frame *tf, int signo) {
  if (tf)
    tf->regs[0] = (uint64_t)(PROCESS_STATUS_SIGNAL | (signo & 0x7f));
}
void process_fault_exit(struct trap_frame *tf, int signo) {
  /* M2: a compat process with a handler for this fault resumes in the
     handler (Linux frame, on the faulting thread's stack) instead of dying.
     SIGSEGV/SIGBUS/SIGILL/SIGFPE were not deliverable at all before this. */
  extern int linux_compat_fault(struct process *, struct trap_frame *, int)
      __attribute__((weak));
  struct process *cur = current_process();
  if (cur && linux_compat_fault &&
      (cur->abi_flags & PROC_FLAG_LINUX_ABI) &&
      linux_compat_fault(cur, tf, signo))
    return;
  process_fault_set_status(tf, signo);
  process_exit(tf);
}

/* ---------------------------------------------------------------------------
 * P1 syscalls 72-75 (dispatch in arch/{arm,x64}/trap.c; never a table).
 * ------------------------------------------------------------------------- */

/* SYS_THREAD_CREATE (72) (design sections 1/2): allocate ONLY a PCB slot --
 * the thread shares the caller's address space (same user_phys_base and
 * user_l2_table), so there is no physical block, no image copy, no zeroing.
 * No per-thread kernel stack either: user threads trap onto the per-CPU
 * kernel stacks (design section 1). */
/* GB-021: share the slot/PCB setup between the native thread entry path
 * (entry(arg) on a fresh frame) and the Linux clone(2) bridge (a copy of the
 * caller's frame).  Splitting it here keeps ONE place that knows which PCB
 * fields are group-shared and which must be reset per thread; the previous
 * three-copy pattern is exactly the drift GB-152 fixed for struct cpu_local. */
static struct process *thread_alloc_common(struct process *caller, int *err) {
  struct process *grp = process_group(caller);

  uint64_t p_flags = spinlock_acquire_irqsave(&proc_lock);
  /* A group under teardown (anchor gone, block released) takes no new
     threads.  S4: v2 groups have no block (as != NULL instead). */
  if ((grp->phys_block_idx < 0 && !grp->as) ||
      grp->state == PROC_STATE_FREE ||
      grp->state == PROC_STATE_EXITED ||
      grp->state == PROC_STATE_THREAD_DONE) {
    spinlock_release_irqrestore(&proc_lock, p_flags);
    *err = -EINVAL;
    return 0;
  }
  int pid = thread_alloc_slot_locked();
  if (pid < 0) {
    /* Forensic, rate-limited to the first three events (the libc-side retry
       can hit many attempts inside a single pressure window): how full is
       the PCB table, and how much is reclaimable? */
    static int tdump_count = 0;
    if (tdump_count < 3) {
      tdump_count++;
      int used = 0, done = 0;
      for (int i = 1; i < MAX_PROCESSES; i++) {
        if (proc_table[i].state == PROC_STATE_THREAD_DONE)
          done++;
        else if (proc_table[i].state != PROC_STATE_FREE)
          used++;
      }
      struct kline k;
      kl_init(&k);
      kl_s(&k, "[KERNEL] thread_create: no free slot (used=");
      kl_i(&k, used);
      kl_s(&k, "/");
      kl_i(&k, MAX_PROCESSES - 1);
      kl_s(&k, " done=");
      kl_i(&k, done);
      kl_s(&k, ") for pid=");
      kl_i(&k, caller->pid);
      kl_s(&k, "\n");
      kl_emit(&k);
    }
    *err = -EAGAIN;
    /* GB-177: this path used to return with proc_lock still held.  The caller
       then went back to user mode holding the process table's global lock; the
       next 100 Hz tick preempts a user-mode frame (trap.c:3490) and calls
       schedule(), which re-takes proc_lock and self-deadlocks on that CPU --
       measured: [LOCKFOREVER] cpu=0 owner=1 on 0x74543e78 with RIP inside
       spinlock_acquire, reached from general_interrupt_inner.  One missing
       release turned a full table into a frozen machine. */
    spinlock_release_irqrestore(&proc_lock, p_flags);
    return 0;
  }
  struct process *t = &proc_table[pid];
  t->state = PROC_STATE_ALLOCATED;
  proc_clear_wait_stamp(pid);
  proc_hint_live(pid);
  t->sys_ring_at = 0;
#ifdef RW_SC_RING
  t->sc_hist_at = 0;
#endif
  t->last_syscall = -1;
  if (++pid_alloc_seq[pid] == 0) pid_alloc_seq[pid] = 1;
  t->tgid = grp->pid;
  t->is_thread = 1;
  t->live_threads = 0; /* "0 elsewhere" (design section 1) */
  t->parent_pid = -1;  /* threads are never waitpid()ed */
  grp->live_threads++;
  spinlock_release_irqrestore(&proc_lock, p_flags);

  t->is_kernel_process = 0;
  for (int i = 0; i < 32; i++)
    t->name[i] = 0;
  for (int i = 0; i < 31 && grp->name[i]; i++)
    t->name[i] = grp->name[i];
  for (int i = 0; i < (int)sizeof t->exe_path; i++)
    t->exe_path[i] = grp->exe_path[i];
  for (int i = 0; i < 256; i++)
    t->args[i] = 0;
  t->eargc = 0;
  t->eargv[0] = 0;
  /* Group-shared values, mirrored read-only for diagnostics: authoritative
     copies stay on the anchor and every writer routes through
     process_group().  open_fds[] is deliberately NOT mirrored (kept all
     -1): a missed call site then fails closed with EBADF instead of
     double-closing the group's table. */
  for (int i = 0; i < (int)sizeof t->cwd; i++)
    t->cwd[i] = grp->cwd[i];
  vdisp_pcb_init(t); /* threads use the anchor's (process_group) */
  t->heap_brk = grp->heap_brk;
  t->user_phys_base = grp->user_phys_base;
  t->user_l2_table = grp->user_l2_table;
  t->as = grp->as; /* S4: a thread shares the group's address space */
  /* GB-021: a clone(2) child of a Linux-ABI process must route its syscalls
     through the compat table too.  Without this the child's exit(60) fell
     through to "Unknown System Call" and musl's pthread_exit spun forever. */
  t->abi_flags = grp->abi_flags;
  t->phys_block_idx = -1; /* threads never own a block */
  t->num_open_fds = 0;
  for (int i = 0; i < MAX_OPEN_FDS; i++)
    t->open_fds[i] = -1;
  process_k5_reset(t); /* C1-k5: the thread's own rusage starts at zero */
  t->wake_ms = 0;
  t->futex_uaddr = 0;
  t->clear_child_tid = 0;
  t->teardown_done = 0;
  {
    /* C1-thr: no compat futex/robust state survives from the slot's last
       occupant (linux_compat_thr_slot_reset). */
    extern void linux_compat_thr_slot_reset(struct process *)
        __attribute__((weak));
    if (linux_compat_thr_slot_reset)
      linux_compat_thr_slot_reset(t);
  }
  t->vfork_own_as = 0; /* C1-thr */
  t->vfork_parent = 0;
  t->vfork_child = 0;
  t->vfork_ret = 0;
  t->sys_entry_pc = 0;
  t->poll_waiting = 0; /* C1-k4 */
  t->pw_pipe = 0;
  t->pw_key = 0;
  t->pw_total = 0;
  t->pw_done = 0;
  t->fault_si_set = 0;
  t->exit_owner = 0; /* C1-k4 */
  t->sig_park_kind = 0; /* C1-thr: a recycled slot's park state never leaks */
  t->sig_park_nr = 0;
  t->spawn_retval = -1;
  t->anon_map_count = 0;
  for (int i = 0; i < USER_ANON_MAX_REGS; i++) {
    t->anon_maps[i].addr = 0;
    t->anon_maps[i].len = 0;
  }
  t->exit_status = 0;
  t->thread_ret = 0;
  /* P5 (D7): a recycled slot must not carry stale signal state (unread on
     threads — group state lives on the anchor — but keep it clean). */
  t->sig_pending = 0;
  t->sig_pending_dir = 0;
  t->sig_restorer = 0;
  t->sig_in_handler = 0;
  t->sig_frame = 0;
  for (int i = 0; i < HO_SIG_MAX; i++)
    t->sig_handler[i] = 0;
  for (int i = 0; i < 36; i++)
    t->context[i] = 0;
  /* Fresh FP state at create (F1.5 per-thread contract): never the
     creator's -- a recycled slot must not leak a dead thread's x87/SSE or
     FPSIMD file. */
#ifdef __x86_64__
  arch_fpu_reset(t);
#else
  for (int i = 0; i < 66; i++)
    t->fpu_state[i] = 0;
#endif
  /* Placeholder TLS (design section 1): the creator's live value until the
     trampoline's SYS_SET_TLS installs the thread's own image -- never a
     fault either way. */
  t->tls_base = tls_read_live();
  /* cp P1: a new thread inherits its creator's user GS base (Linux clone
     copies thread.gsbase); the creator is the caller of this syscall. */
  t->gs_base = caller ? caller->gs_base : 0;
  t->ia32_tls_desc[0] = caller ? caller->ia32_tls_desc[0] : 0;
  t->ia32_tls_desc[1] = caller ? caller->ia32_tls_desc[1] : 0;
  t->ia32_tls_desc[2] = caller ? caller->ia32_tls_desc[2] : 0;
  t->ia32_tls_base[0] = caller ? caller->ia32_tls_base[0] : 0;
  t->ia32_tls_base[1] = caller ? caller->ia32_tls_base[1] : 0;
  t->ia32_tls_base[2] = caller ? caller->ia32_tls_base[2] : 0;
  t->ia32_gs = caller ? caller->ia32_gs : 0;
  t->ia32_fs = caller ? caller->ia32_fs : 0;
  t->ia32_gs_base = caller ? caller->ia32_gs_base : 0;
  t->ia32_brk_base = grp->ia32_brk_base;
  struct process *inh = caller ? caller : grp;
  t->cpu_affinity = inh->cpu_affinity;
  t->nice = inh->nice;
  t->sched_prio = inh->sched_prio;
  t->rq_cpu = -1;
  t->last_cpu = -1;
  t->rq_prev = -1;
  t->rq_next = -1;
  t->enqueued_epoch = 0;
  t->is_subreaper = 0;
  t->pdeathsig = 0;
  t->pdeathsig_uid = 0;
  t->pdeathsig_gid = 0;

  *err = 0;
  return t;
}

int process_thread_create(struct process *caller, uint64_t entry, uint64_t arg,
                          uint64_t stack, uint64_t flags) {
  if (!caller || caller->is_kernel_process)
    return -EINVAL;
  if (flags != 0)
    return -EINVAL;
  /* entry and [stack-16, stack) inside the caller's own window; stack
     16-aligned (both ABIs enter with a 16-aligned SP).  S4: a v2 caller
     validates against its AS -- entry mapped readable, stack top mapped
     writable (the mmap+guard stack from libpthread). */
  if (caller->as) {
    if (!vm_range_is_user(process_group(caller)->as, stack - 16, 16))
      return -EINVAL;
    if (stack & 15)
      return -EINVAL;
    if (vm_touch(caller, entry, 1, 0) != 0)
      return -EINVAL;
    if (vm_touch(caller, stack - 16, 16, 1) != 0)
      return -EINVAL;
  } else {
    if (entry < USER_VIRT_BASE || entry >= USER_VIRT_BASE + USER_REGION_SIZE)
      return -EINVAL;
    if (stack < USER_VIRT_BASE + 16 ||
        stack > USER_VIRT_BASE + USER_REGION_SIZE)
      return -EINVAL;
    if (stack & 15)
      return -EINVAL;
  }

  int err = 0;
  struct process *t = thread_alloc_common(caller, &err);
  if (!t) return err;
  int pid = t->pid;

  /* Fresh user context: entry(arg) on this thread's stack. */
  t->context[31] = entry;
#ifdef __x86_64__
  t->context[5] = arg; /* rdi */
#else
  t->context[0] = arg; /* x0 */
#endif
  t->context[33] = stack;
  t->context[32] = 0; /* SPSR=EL0t / RFLAGS as a fresh user */
  t->context[34] = 0; /* x64: classify fresh -> user selectors on resume */
  t->context[35] = 0;
  /* GB-145: publish the thread only if its group is STILL ALIVE.  Everything
     above runs outside proc_lock (PCB fields are not individually locked), so
     the group can exit and run group_teardown while this thread is being
     built.  Publishing it READY afterwards resurrects a member into a dead
     group whose `as` pointer has already been freed: the scheduler then
     installs that dangling address space and resumes into whatever memory
     the recycled CR3 now maps.  Measured on the default 63-program wave: a
     CPU took CS=0x08 with RIP=0x1FC000000 (the NVMe MMIO window) and KVM
     stopped the guest with an emulation failure -- a wave that never halts,
     with no THRD_T park line to read.  The anchor is the group's liveness
     token: once teardown clears block/as (or the anchor leaves the live
     states), no new member may become READY. */
  {
    /* The anchor is resolved again here: the caller may itself have died
       while this PCB was being filled, and process_group() must be read
       at publish time, not from a stale local captured at entry. */
    struct process *grp = process_group(caller);
    uint64_t f2 = spinlock_acquire_irqsave(&proc_lock);
    if (grp->state == PROC_STATE_FREE || grp->state == PROC_STATE_EXITED ||
        grp->state == PROC_STATE_THREAD_DONE ||
        (grp->as == 0 && grp->phys_block_idx < 0)) {
      if (grp->live_threads > 0)
        grp->live_threads--;
      t->as = 0;
      t->phys_block_idx = -1;
      t->state = PROC_STATE_THREAD_DONE; /* tombstone: never ran, reclaimable */
      spinlock_release_irqrestore(&proc_lock, f2);
      return -EINVAL;
    }
    proc_mark_ready(t);
    spinlock_release_irqrestore(&proc_lock, f2);
  }

  return pid;
}

/* SYS_CLONE (Linux x86_64 56 / AArch64 220): glibc/musl pthread_create reaches
 * THIS, not SYS_THREAD_CREATE(72).  Linux clone returns 0 in the child at the
 * instruction after syscall/svc #0, with the caller's registers, on child_stack,
 * and TLS from CLONE_SETTLS -- not entry(arg) on a zeroed frame. */
int process_clone(struct process *caller, struct trap_frame *tf, uint64_t flags,
                  uint64_t stack, uint64_t ptid, uint64_t ctid, uint64_t tls) {
  if (!caller || caller->is_kernel_process)
    return -EINVAL;
  /* Accept thread-creation flags; reject namespaces / a new AS / a new fd
     table rather than pretending to support them. */
  const uint64_t allowed =
      CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
      CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID |
      CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID | CLONE_DETACHED;
  if ((flags & ~allowed) ||
      (flags & (CLONE_VM | CLONE_THREAD)) != (CLONE_VM | CLONE_THREAD))
    return -EINVAL;
  /* Linux clone(2) does not require the child stack to be 16-aligned on x86_64;
     stack 0 keeps the caller's SP. */
  if (!stack) {
#ifdef __x86_64__
    stack = tf->lr;
#else
    stack = arch_get_user_sp();
#endif
  }
  if (!stack)
    return -EINVAL;
  if (caller->as) {
    if (!vm_range_is_user(process_group(caller)->as, stack - 16, 16))
      return -EINVAL;
    if (vm_touch(caller, stack - 16, 16, 1) != 0)
      return -EINVAL;
  } else {
    if (stack < USER_VIRT_BASE + 16 ||
        stack > USER_VIRT_BASE + USER_REGION_SIZE)
      return -EINVAL;
  }
  if ((flags & CLONE_PARENT_SETTID) && ptid) {
    if (caller->as ? (vm_touch(caller, ptid, 4, 1) != 0)
                   : (ptid < USER_VIRT_BASE ||
                      ptid + 4 > USER_VIRT_BASE + USER_REGION_SIZE))
      return -EFAULT;
  }
  if ((flags & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) && ctid) {
    if (caller->as ? (vm_touch(caller, ctid, 4, 1) != 0)
                   : (ctid < USER_VIRT_BASE ||
                      ctid + 4 > USER_VIRT_BASE + USER_REGION_SIZE))
      return -EFAULT;
  }

  int err = 0;
  struct process *t = thread_alloc_common(caller, &err);
  if (!t) return err;

  /* The child's whole register file is the caller's, except return=0 and
     user SP=child_stack.  save_context copies regs[0..29], elr, spsr, lr,
     user sp and live FPU state; override the two. */
  save_context(t, tf);
  t->context[0] = 0;
  t->context[33] = stack;
#ifdef __x86_64__
  /* On x86_64, context[30] is the frame-carried user RSP (tf->lr); update it
     so signal delivery uses child's stack.  On AArch64, context[30] is x30
     (Link Register LR) and MUST preserve the caller's LR! */
  t->context[30] = stack;
  t->context[34] = 0; /* classify user -> user selectors on resume */
  t->context[35] = 0;
#endif
#ifdef __x86_64__
  if ((caller->abi_flags & PROC_FLAG_LINUX_IA32) && (flags & CLONE_SETTLS) && tls) {
    extern int linux_compat_ia32_clone_settls(struct process *caller,
                                              struct process *child,
                                              uint64_t udesc_va)
        __attribute__((weak));
    if (linux_compat_ia32_clone_settls)
      (void)linux_compat_ia32_clone_settls(caller, t, tls);
  } else
#endif
  t->tls_base = (flags & CLONE_SETTLS) ? tls : tls_read_live();
  t->clear_child_tid = (flags & CLONE_CHILD_CLEARTID) ? ctid : 0;
  if ((flags & CLONE_PARENT_SETTID) && ptid)
    *(volatile uint32_t *)ptid = (uint32_t)t->pid;
  if ((flags & CLONE_CHILD_SETTID) && ctid)
    *(volatile uint32_t *)ctid = (uint32_t)t->pid;
  /* C1-thr: the new thread's signal mask is its creator's (Linux), never
     the pid slot's previous occupant's.  Before READY. */
  t->sig_suspended = 0;
  t->sig_saved_mask = 0;
  t->sig_poll_mask_active = 0;
  t->sig_poll_saved_mask = 0;
  {
    extern void linux_compat_sig_clone(struct process *, struct process *)
        __attribute__((weak));
    if (linux_compat_sig_clone && (caller->abi_flags & PROC_FLAG_LINUX_ABI))
      linux_compat_sig_clone(caller, t);
  }
  {
    struct process *grp = process_group(caller);
    uint64_t f2 = spinlock_acquire_irqsave(&proc_lock);
    if (grp->state == PROC_STATE_FREE || grp->state == PROC_STATE_EXITED ||
        grp->state == PROC_STATE_THREAD_DONE || grp->teardown_done ||
        (grp->as == 0 && grp->phys_block_idx < 0)) {
      if (grp->live_threads > 0)
        grp->live_threads--;
      t->as = 0;
      t->phys_block_idx = -1;
      t->state = PROC_STATE_THREAD_DONE; /* tombstone: never ran, reclaimable */
      spinlock_release_irqrestore(&proc_lock, f2);
      return -EAGAIN;
    }
    proc_mark_ready(t);
    spinlock_release_irqrestore(&proc_lock, f2);
  }
  return t->pid;
}

/* SYS_SET_TLS (75) (design sections 2/4): validate `tls` inside the caller's
 * region, store it in the calling PCB AND the live register (a save before
 * the next switch sees it).  Used once by crt0 and by every thread
 * trampoline. */
int process_set_tls(struct process *caller, uint64_t tls) {
  if (!caller || caller->is_kernel_process)
    return -EINVAL;
  if (caller->as) {
    /* P2.2 (S2): v2 TLS lives inside the image region; require a mapped,
       writable page (the TLS block is touched immediately after). */
    if (vm_range_ok(caller, tls, 16, 1) != 0)
      return -EINVAL;
  } else if (tls < USER_VIRT_BASE || tls >= USER_VIRT_BASE + USER_REGION_SIZE) {
    return -EINVAL;
  }
  caller->tls_base = tls;
  tls_write_live(tls);
  return 0;
}

#ifdef __x86_64__
/* cp P1: arch_prctl(ARCH_SET_GS).  Linux accepts any address below
 * TASK_SIZE_MAX (it need not be mapped) and answers -EPERM above it; a
 * non-canonical value would also #GP the WRMSR in ring 0.  One more rule is
 * ours: the trap-entry GS check (trap.c, trap_gs_fixup) recognises "already
 * the kernel GS" by GS_BASE lying inside cpu_locals[], so a user value there
 * would be mistaken for it -- refuse it the same way. */
int process_set_user_gs(struct process *caller, uint64_t base) {
  extern const uint64_t cpu_locals_span;
  uint64_t lo = (uint64_t)(uintptr_t)&cpu_locals[0];
  if (!caller || caller->is_kernel_process)
    return -EPERM;
  if (base >= 0x0000800000000000ull) /* not canonical-low: TASK_SIZE_MAX */
    return -EPERM;
  if (base >= lo && base - lo < cpu_locals_span)
    return -EPERM;
  caller->gs_base = base;
  user_gs_write_live(base);
  return 0;
}
#endif

/* SYS_THREAD_EXIT (74) (design sections 1/2): exit only the calling thread.
 * retval is recorded in the PCB for diagnostics (the authoritative value
 * travels via the user TCB); when the LAST member leaves, the full group
 * exit runs.  Never returns to the caller. */
void process_thread_exit(struct trap_frame *tf, uint64_t retval) {
  struct process *cur = current_process();
  if (!cur)
    return;
  if (cur->is_kernel_process) {
    kernel_exit();
    return;
  }
  struct process *grp = process_group(cur);
  cur->thread_ret = retval;

  /* M2: walk the thread's robust list (mark OWNER_DIED + wake) and drop its
     futex queue entry while the address space is still alive.  A thread that
     dies holding a robust mutex would otherwise park its joiners forever. */
  {
    extern void linux_compat_thread_exit(struct process *)
        __attribute__((weak));
    if (linux_compat_thread_exit && (cur->abi_flags & PROC_FLAG_LINUX_ABI))
      linux_compat_thread_exit(cur);
    proc_epoll_forget(cur->pid);
    proc_clear_wait_stamp(cur->pid);
  }

  /* GB-021 (Linux CLONE_CHILD_CLEARTID): a thread's last act is to zero its
     TCB tid word and wake a joiner parked on it.  Do it before the last-thread
     teardown can release the address space the word lives in. */
  uint64_t ctid = cur->clear_child_tid;
  uint32_t ctid_pre = 0;
  int ctid_touch = -1;
  int ctid_woke = -1;
  if (ctid) {
    /* L42: the joiner's whole contract is this word.  Record what it held
       BEFORE the clear, whether the page was reachable at all, and how many
       waiters the wake found -- a nonzero pre-value with woke=0 is a wake
       that arrived before the joiner parked; pre=0 with woke=0 is a joiner
       that was never on this word. */
    ctid_touch = vm_touch(cur, ctid, 4, 0);
    if (ctid_touch == 0 &&
        vm_user_read(cur, ctid, &ctid_pre, sizeof ctid_pre) != 0)
      ctid_touch = -1; /* L73: never deref the user word directly */
    cur->clear_child_tid = 0;
    if (vm_touch(cur, ctid, 4, 1) == 0) {
      uint32_t zero = 0;
      if (vm_kwrite(cur, ctid, &zero, sizeof zero) == 0)
        ctid_touch = 0;
    }
    ctid_woke = process_futex(cur, tf, ctid, 1, 1, -1);
  }
  {
    /* One row per exiting Linux-ABI thread, bounded.  `pc` is the userspace
       instruction that entered exit(2); `mod` names the DSO span it belongs
       to (base+offset) so an offline reader can tell glibc's start_thread
       from Mono's own exit trampoline without a symbol server. */
    static int texit_rows;
    if ((cur->abi_flags & PROC_FLAG_LINUX_ABI) && texit_rows < SIGTR(96)) {
      texit_rows++;
      struct kline kt;
      kl_init(&kt);
      kl_s(&kt, "[TEXIT] pid=");
      kl_i(&kt, cur->pid);
      kl_s(&kt, " pc=");
      kl_hex(&kt, (unsigned long)(tf ? tf->elr : 0));
      kl_s(&kt, " clear=");
      kl_hex(&kt, (unsigned long)ctid);
      kl_s(&kt, " pre=");
      kl_hex(&kt, (unsigned long)ctid_pre);
      kl_s(&kt, " touch=");
      kl_i(&kt, ctid_touch);
      kl_s(&kt, " woke=");
      kl_i(&kt, ctid_woke);
      kl_s(&kt, " live=");
      kl_i(&kt, grp->live_threads);
      if (cur->as && tf) {
        struct vm_region *rg = vm_region_find(cur->as, tf->elr);
        if (rg) {
          int idx = (int)(rg - cur->as->regions);
          int lo = idx;
          while (lo > 0) {
            struct vm_region *pv = &cur->as->regions[lo - 1];
            /* L47: stop at a DSO boundary.  Adjacent DSOs are often laid out
               back-to-back, so `kind` alone walks straight out of this module
               and into the *previous* library: a pc in libpthread at
               +0x86C6 was reported as base 0x1083380000+0x17C6C6 (a 1.6 MiB
               span covering four libraries), which reads as one module.  A
               module's first segment is never writable, so a writable
               predecessor is another DSO's data segment. */
            if (pv->kind != rg->kind ||
                (pv->prot & VM_PROT_WRITE) ||
                pv->base + pv->len != cur->as->regions[lo].base)
              break;
            lo--;
          }
          kl_s(&kt, " mod=");
          kl_hex(&kt, (unsigned long)cur->as->regions[lo].base);
          kl_s(&kt, "+");
          kl_hex(&kt, (unsigned long)(tf->elr - cur->as->regions[lo].base));
        }
      }
      kl_s(&kt, " ");
      kl_s(&kt, cur->name);
      kl_c(&kt, '\n');
      kl_emit(&kt);
    }
  }
  cur->exit_status = ((int)retval & 0xff) << 8;

  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  cur->futex_uaddr = 0;
  cur->wake_ms = 0;
  if (grp->live_threads > 0)
    grp->live_threads--;
  int last = (grp->live_threads == 0);
  /* H4-kglitch: the last thread owns the group's exit from here to the
     teardown's EXITED, like exit_group's owner (C1-k4).  With the leader
     gone the anchor is THREAD_DONE, and live_threads == 0 alone made every
     slot reclaimer free it in that window: waitpid answered ECHILD
     (linux_probe_exitrace X2; killgrp K6 for the exit_group path). */
  if (last && !grp->exit_owner)
    grp->exit_owner = cur->pid;
  /* Keep the caller schedulable until the teardown (if any) is done: a
     timer tick preempting this path must be able to save and later resume
     it (a THREAD_DONE state would abandon the exit path mid-teardown). */
  if (!last) {
    cur->state = PROC_STATE_THREAD_DONE;
    sched_dequeue(cur);
  }
  spinlock_release_irqrestore(&proc_lock, flags);

  if (last) {
    for (int waited = 0; group_claims_pending(grp, cur);) {
      if (++waited > 32)
        break;
      safe_wfi();
    }
    group_teardown(grp, retval);
    if (cur != grp) {
      uint64_t dflags = spinlock_acquire_irqsave(&proc_lock);
      if (cur->state != PROC_STATE_FREE && cur->state != PROC_STATE_EXITED) {
        cur->state = PROC_STATE_THREAD_DONE;
        sched_dequeue(cur);
      }
      spinlock_release_irqrestore(&proc_lock, dflags);
    }
  }

  /* THREAD_DONE / EXITED / FREE all fall outside schedule()'s save set, so
     nothing writes this PCB again. */
  schedule(tf, 0);
}

/* SYS_FUTEX (73) (design section 5): futex-lite WAIT (op 0) / WAKE (op 1),
 * Linux op numbering; other ops -ENOSYS.  Process-private (match includes
 * tgid).  The WAIT compare is the kernel's only user-word read: 4-byte
 * aligned, in-region, and loaded through the caller's PHYSICAL translation
 * of its region -- the same bytes its live per-CPU mapping carries, without
 * depending on which mapping is currently active on this CPU. */
int process_futex(struct process *caller, struct trap_frame *tf, uint64_t uaddr,
                  int op, int64_t val, int64_t timeout_ms) {
  if (!caller)
    return -EINVAL;
  struct process *grp = process_group(caller);
  /* (1) validate: 4-byte aligned always; the region bounds are checked
     where the word is actually read (WAIT), per addressing model -- v2
     through the caller's address-space walk, v1 through the legacy 32 MiB
     block window.  The WAKE path validates nothing and never dereferences
     (futex-lite contract, futex-bounds case). */
  if (uaddr & 3)
    return -EINVAL;

  /* Gate C2/C7: cross-process shared futexes (e.g. DRI3 xshmfence over
   * MAP_SHARED memfd) key on the backing physical byte address so native
   * SYS_FUTEX (XHOBBY.BIN) and Linux futex(202) wake each other across ASs. */
  uint64_t spa = grp->as ? vm_futex_shared_phys(caller, uaddr) : 0;

  if (op == 0) {
    volatile uint32_t *word;
    if (grp->as) {
      if (vm_range_ok(caller, uaddr, 4, 0) != 0)
        return -EFAULT;
      word = (volatile uint32_t *)uaddr;
    } else {
      if (uaddr < USER_VIRT_BASE ||
          uaddr + 4 > USER_VIRT_BASE + USER_REGION_SIZE)
        return -EFAULT;
      if (!grp->user_phys_base)
        return -EFAULT;
      word = (volatile uint32_t *)phys_to_virt(grp->user_phys_base + (uaddr - USER_VIRT_BASE));
    }
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    /* (2) compare under proc_lock: no lost wakeups (see process.h). */
    uint32_t word_now = *word;
    if (word_now != (uint32_t)val) {
      spinlock_release_irqrestore(&proc_lock, flags);
      return -EAGAIN;
    }
    /* (3) match: timeout_ms == 0 -> immediate -ETIMEDOUT (compare-only). */
    if (timeout_ms == 0) {
      spinlock_release_irqrestore(&proc_lock, flags);
      return -ETIMEDOUT;
    }
    caller->futex_uaddr = uaddr;
    caller->futex_phys = spa;
    caller->wake_ms =
      (timeout_ms < 0) ? 0 : timer_get_ms() + (uint64_t)timeout_ms;
    caller->context[0] = 0;   /* resume value: 0 on wake */
    tf->regs[0] = 0;
    caller->state = PROC_STATE_FUTEX; /* save-set member: context is saved */
    {
      /* Same row shape as the compat path: one key, one waiter, one park. */
      struct futex_ev ev = {0};
      ev.op = FTR_WAIT;
      ev.pid = caller->pid;
      ev.as = spa ? 0 : (uint64_t)(uintptr_t)grp->as;
      ev.uaddr = spa ? spa : uaddr;
      ev.val = (uint32_t)val;
      ev.bitset = 0xffffffffu;
      ev.timeout_ms = timeout_ms;
      ev.res = 0;
      ev.rip = tf ? tf->elr : 0;
      futex_trace_note(&ev);
    }
    spinlock_release_irqrestore(&proc_lock, flags);
    schedule(tf, 0);
    /* Not reached: the resume re-enters user space with context[0]. */
    return 0;
  }

  if (op == 1) {
    /* (1) validate as above; val < 0 -> -EINVAL; val == 0 -> 0.  Never
       dereferences uaddr. */
    if (val < 0)
      return -EINVAL;
    if (val == 0)
      return 0;
    /* (2) wake up to `val` matching waiters (INT_MAX = all). */
    int woke = 0;
    struct futex_ev ev = {0};
    ev.op = FTR_WAKE;
    ev.pid = caller->pid;
    ev.rip = tf ? tf->elr : 0;
    ev.val = (uint32_t)val;
    ev.bitset = 0xffffffffu;
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    for (int wi = 0; wi < PROC_HINT_WORDS && woke < val; wi++) {
      uint64_t lm = __atomic_load_n(&proc_live_mask[wi], __ATOMIC_ACQUIRE);
      while (lm && woke < val) {
        int b = __builtin_ctzll(lm);
        lm &= lm - 1;
        int i = (wi << 6) + b;
        if (i >= MAX_PROCESSES)
          continue;
        struct process *m = &proc_table[i];
        if (m->state != PROC_STATE_FUTEX)
          continue;
        int match = (m->tgid == grp->pid && m->futex_uaddr == uaddr) ||
                    (spa != 0 && m->futex_phys == spa
#ifdef __x86_64__
                     && !(m->abi_flags & PROC_FLAG_LINUX_ABI)
#endif
                    );
        if (!match)
          continue;
        m->futex_uaddr = 0;
        m->futex_phys = 0;
        m->wake_ms = 0;
        m->context[0] = 0; /* resume value: 0 on wake */
        proc_mark_ready(m);
        if (woke < 4) {
          ev.woke_pids[woke] = m->pid;
          ev.nwoke = (uint8_t)(woke + 1);
        }
        woke++;
      }
    }
    if (spa != 0 && woke < val) {
      extern int l_thr_futex_wake_shared_locked(uint64_t phys_addr,
                                                uint32_t max_wake,
                                                struct futex_ev *ev)
          __attribute__((weak));
      if (l_thr_futex_wake_shared_locked) {
        woke += l_thr_futex_wake_shared_locked(spa, (uint32_t)(val - woke), &ev);
      }
    }
    spinlock_release_irqrestore(&proc_lock, flags);
    if (woke == 1 && ev.nwoke >= 1)
      sched_wake_sync(ev.woke_pids[0]);
    else if (woke > 0)
      sched_wake_idle_cpus(woke);
    ev.as = spa ? 0 : (uint64_t)(uintptr_t)grp->as;
    ev.uaddr = spa ? spa : uaddr;
    ev.woke = woke;
    ev.woke_pid = woke ? ev.woke_pids[0] : -1;
    futex_trace_note(&ev);
    return woke;
  }

  return -ENOSYS;
}

/* ---------------------------------------------------------------------------
 * SEC-10 (security-plan.md #10): kernel-stack exhaustion check at syscall
 * entry.  Kernel stacks are fixed 64 KiB per-CPU slices below __stack_top
 * (boot.s / trap_init_core); they are contiguous, so an overflow does not
 * fault — it walks silently into the adjacent core's stack or kernel data
 * and corrupts control flow there.  The MMU cannot give these static
 * carve-outs a guard page without reworking the early identity map, so the
 * cheap structural defense is a depth check: every syscall entry verifies
 * the remaining slice against a margin that covers the deepest handler
 * path; below it we halt with a clear message instead of continuing on a
 * doomed stack.  (Function-level canaries from SEC-4 backstop buffer
 * overflows within a frame.)
 * ------------------------------------------------------------------------- */

#define KERNEL_STACK_BYTES (64u * 1024u)

/* Bytes left between the current SP and this CPU's stack slice bottom. */
uint64_t kernel_stack_remaining(void) {
  extern char __stack_top; /* same symbol, same spelling as used above */
  uint32_t cpu = get_cpuid();
  if (cpu >= MAX_CPUS)
    return KERNEL_STACK_BYTES; /* unknown core: assume fine, caller halts elsewhere */
  uint64_t bottom =
      (uint64_t)&__stack_top - (uint64_t)(cpu + 1) * KERNEL_STACK_BYTES;
  uint64_t sp = (uint64_t)__builtin_frame_address(0);
  return sp > bottom ? sp - bottom : 0;
}

/* 1 when the remaining slice is below `margin` — i.e. running this far
 * into the stack and then executing a normal handler path would overflow. */
int kernel_stack_low(uint64_t margin) {
  return kernel_stack_remaining() < margin ? 1 : 0;
}

#if defined(__x86_64__) && defined(KERNEL_MODE_TEST)
/* C6-p7b: kernel-task stack-sharing stress (test kernels only; reached from
 * the kstack probe, src/user/linux_probe_kstack.c, through the test-only
 * compat syscall LX_HB_TEST_KSTACK in trap.c).
 *
 * N kernel tasks yield (int 0x81 from ring 0, i.e. schedule() on the task's
 * own stack) as fast as they can for `ms` milliseconds while the probe's
 * user processes keep the run queue full.  Every yield that switches away is
 * exactly the window kstack_pin_set() describes: the task is READY, nobody
 * claims it, and the outgoing CPU is still on its stack.  A pick that
 * resumes it there counts in kstack_share_count ([KSTACK-SHARE]); each task
 * also checks a canary block in its own frame across every yield. */
#define KST_MAX 8
static int kst_ids[KST_MAX];
static volatile int kst_live;
static volatile int kst_ms;
static volatile uint64_t kst_yields, kst_bad, kst_runs;

static void kstack_stress_task(void *arg) {
  int id = *(const int *)arg;
  uint64_t t_end = timer_get_ms() + (uint64_t)kst_ms;
  volatile uint64_t canary[16];
  uint64_t n = 0, bad = 0;
  while (timer_get_ms() < t_end) {
    uint64_t seed = ((uint64_t)(id + 1) << 56) ^ (n * 0x9E3779B97F4A7C15ull);
    for (int i = 0; i < 16; i++)
      canary[i] = seed ^ (uint64_t)i;
    arch_yield();
    for (int i = 0; i < 16; i++)
      if (canary[i] != (seed ^ (uint64_t)i))
        bad++;
    n++;
  }
  __atomic_add_fetch(&kst_yields, n, __ATOMIC_SEQ_CST);
  __atomic_add_fetch(&kst_bad, bad, __ATOMIC_SEQ_CST);
  if (__atomic_sub_fetch(&kst_live, 1, __ATOMIC_SEQ_CST) == 0) {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[KSTACK-ST] done run=");
    kl_i(&kl, (long)kst_runs);
    kl_s(&kl, " yields=");
    kl_i(&kl, (long)kst_yields);
    kl_s(&kl, " canary_bad=");
    kl_i(&kl, (long)kst_bad);
    kl_s(&kl, " share=");
    kl_i(&kl, (long)kstack_share_count);
    kl_s(&kl, " pin_skips=");
    kl_i(&kl, (long)kstack_pin_skips);
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
  kernel_exit();
}

/* op 1: start `a` tasks for `b` ms (returns how many started, -EBUSY while a
 *       run is live); op 2: tasks still live; op 3: kstack_share_count;
 *       op 4: canary mismatches; op 5: yields of the finished tasks. */
int64_t kstack_stress_op(int op, int64_t a, int64_t b) {
  switch (op) {
  case 1: {
    if (__atomic_load_n(&kst_live, __ATOMIC_SEQ_CST) != 0)
      return -EBUSY;
    int nt = (a < 1) ? 1 : (a > KST_MAX ? KST_MAX : (int)a);
    kst_ms = (b < 100) ? 100 : (b > 20000 ? 20000 : (int)b);
    kst_runs++;
    int started = 0;
    __atomic_store_n(&kst_live, nt, __ATOMIC_SEQ_CST);
    for (int i = 0; i < nt; i++) {
      kst_ids[i] = i;
      if (process_create_kernel_nowait(kstack_stress_task, &kst_ids[i]) < 0)
        break;
      started++;
    }
    if (started < nt)
      __atomic_sub_fetch(&kst_live, nt - started, __ATOMIC_SEQ_CST);
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[KSTACK-ST] start run=");
    kl_i(&kl, (long)kst_runs);
    kl_s(&kl, " tasks=");
    kl_i(&kl, (long)started);
    kl_s(&kl, "/");
    kl_i(&kl, (long)nt);
    kl_s(&kl, " ms=");
    kl_i(&kl, (long)kst_ms);
    kl_c(&kl, '\n');
    kl_emit(&kl);
    return started;
  }
  case 2: return __atomic_load_n(&kst_live, __ATOMIC_SEQ_CST);
  case 3: return (int64_t)__atomic_load_n(&kstack_share_count, __ATOMIC_SEQ_CST);
  case 4: return (int64_t)__atomic_load_n(&kst_bad, __ATOMIC_SEQ_CST);
  case 5: return (int64_t)__atomic_load_n(&kst_yields, __ATOMIC_SEQ_CST);
  default: return -EINVAL;
  }
}
#endif

/* =========================================================================
 * OOM Killer Policy, Scoring, Victim Selection & Synchronous AS Reap
 * ========================================================================= */

extern uint32_t swap_total_slots(void) __attribute__((weak));

static uint64_t oom_total_mem_pages(void) {
  uint64_t ram = (uint64_t)frame_total_count();
  uint64_t lim = frame_get_soft_limit();
  if (lim != 0 && lim < ram)
    ram = lim;
  uint64_t swp = swap_total_slots ? (uint64_t)swap_total_slots() : 0;
  uint64_t tot = ram + swp;
  return tot ? tot : 1ULL;
}

int process_set_oom_score_adj(int pid, int adj) {
  if (adj < OOM_SCORE_ADJ_MIN || adj > OOM_SCORE_ADJ_MAX)
    return -EINVAL;
  if (pid <= 0 || pid >= MAX_PROCESSES)
    return -ESRCH;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  struct process *p = &proc_table[pid];
  if (p->state == PROC_STATE_FREE) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return -ESRCH;
  }
  struct process *grp = process_group(p);
  grp->oom_score_adj = (int16_t)adj;
  spinlock_release_irqrestore(&proc_lock, flags);
  return 0;
}

int process_get_oom_score_adj(int pid) {
  if (pid <= 0 || pid >= MAX_PROCESSES)
    return 0;
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  struct process *p = &proc_table[pid];
  int adj = 0;
  if (p->state != PROC_STATE_FREE)
    adj = (int)process_group(p)->oom_score_adj;
  spinlock_release_irqrestore(&proc_lock, flags);
  return adj;
}

/* Compute Linux-compatible /proc/<pid>/oom_score in [0, 1000].
 * Lock order: proc_lock (10) -> vm_lock (60). */
int process_get_oom_score(int pid) {
  if (pid <= 0 || pid >= MAX_PROCESSES)
    return 0;
  uint64_t total_pages = oom_total_mem_pages();
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  struct process *p = &proc_table[pid];
  if (p->state == PROC_STATE_FREE || p->is_kernel_process) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return 0;
  }
  struct process *grp = process_group(p);
  if (grp->is_kernel_process || grp->pid == g_protected_init_pid ||
      grp->oom_score_adj <= OOM_SCORE_ADJ_MIN) {
    spinlock_release_irqrestore(&proc_lock, flags);
    return 0;
  }
  uint64_t rss = 0, swp = 0;
  if (grp->as)
    (void)vm_as_oom_pages(grp->as, &rss, &swp);
  int adj = (int)grp->oom_score_adj;
  spinlock_release_irqrestore(&proc_lock, flags);

  uint64_t used = rss + swp;
  int64_t points = (int64_t)((used * 1000ULL) / total_pages) + (int64_t)adj;
  if (points <= 0)
    return (used > 0 && adj > OOM_SCORE_ADJ_MIN) ? 1 : 0;
  if (points > 1000)
    return 1000;
  return (int)points;
}

int process_as_swap_eligible(int tgid, int pass) {
  if (tgid <= 0 || tgid >= MAX_PROCESSES)
    return 0;
  struct process *p = &proc_table[tgid];
  /* Lockless fast filter: swap-out re-validates AS under vm_lock. */
  int st = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
  if (st == PROC_STATE_FREE || st == PROC_STATE_EXITED ||
      st == PROC_STATE_ALLOCATED || st == PROC_STATE_THREAD_DONE)
    return 0;
  if (p->is_kernel_process || p->is_thread || p->teardown_done)
    return 0;
  if (pass == 0 && g_protected_init_pid > 0 && p->pid == g_protected_init_pid)
    return 0;
  return p->as != 0;
}

/* Select the highest-scoring killable user process group under proc_lock.
 * Protects kernel threads, protected init, oom_score_adj == -1000, and
 * already-exiting processes.  Returns victim pid (>0) or 0 if none exists. */
int process_oom_select_victim(int *out_pid, char *out_name, int name_cap,
                              int64_t *out_score, int *out_adj,
                              uint64_t *out_rss_kb, uint64_t *out_swap_kb) {
  uint64_t total_pages = oom_total_mem_pages();
  int best_pid = 0;
  int have_best = 0;
  int64_t best_badness = 0;
  int64_t best_score = 0;
  uint64_t best_pages = 0;
  uint64_t best_rss = 0, best_swp = 0;
  int best_adj = 0;
  char best_name[32];
  best_name[0] = '\0';

  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *p = &proc_table[i];
    if (p->is_thread || p->is_kernel_process)
      continue;
    if (p->state == PROC_STATE_FREE || p->state == PROC_STATE_EXITED ||
        p->state == PROC_STATE_ALLOCATED || p->state == PROC_STATE_THREAD_DONE)
      continue;
    if (p->teardown_done || p->exit_owner != 0 || p->oom_killed)
      continue;
    if (g_protected_init_pid > 0 && p->pid == g_protected_init_pid)
      continue;
    if (p->oom_score_adj <= OOM_SCORE_ADJ_MIN)
      continue;
    if (!p->as)
      continue;
    if (!process_group_alive_locked(p))
      continue;

    uint64_t rss = 0, swp = 0;
    if (vm_as_oom_pages(p->as, &rss, &swp) != 0)
      continue;
    uint64_t used = rss + swp;
    if (used == 0)
      continue;

    /* Page-precision signed badness = (used * 1000) + total_pages * adj.
     * Comparing un-clamped badness preserves Linux oom_badness() ordering so a
     * large daemon with negative oom_score_adj (e.g. -900) is spared over
     * smaller unprotected processes (adj=0) instead of tying at clamped score=1. */
    int64_t badness = (int64_t)(used * 1000ULL) +
                      (int64_t)total_pages * (int64_t)p->oom_score_adj;
    int64_t base = (int64_t)((used * 1000ULL) / total_pages);
    int64_t score = base + (int64_t)p->oom_score_adj;
    if (score < 1)
      score = 1;

    if (!have_best || badness > best_badness ||
        (badness == best_badness && used > best_pages) ||
        (badness == best_badness && used == best_pages && p->pid > best_pid)) {
      have_best = 1;
      best_badness = badness;
      best_pid = p->pid;
      best_score = score;
      best_pages = used;
      best_rss = rss;
      best_swp = swp;
      best_adj = (int)p->oom_score_adj;
      int k = 0;
      for (; k < 31 && p->name[k]; k++)
        best_name[k] = p->name[k];
      best_name[k] = '\0';
    }
  }
  spinlock_release_irqrestore(&proc_lock, flags);

  if (best_pid <= 0)
    return 0;
  if (out_pid)
    *out_pid = best_pid;
  if (out_score)
    *out_score = best_score;
  if (out_adj)
    *out_adj = best_adj;
  if (out_rss_kb)
    *out_rss_kb = best_rss * 4ULL;
  if (out_swap_kb)
    *out_swap_kb = best_swp * 4ULL;
  if (out_name && name_cap > 0) {
    int k = 0;
    for (; k < name_cap - 1 && best_name[k]; k++)
      out_name[k] = best_name[k];
    out_name[k] = '\0';
  }
  return best_pid;
}

int process_reap_parked_now(void) {
  uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
  int n = proc_reap_parked_locked();
  spinlock_release_irqrestore(&proc_lock, flags);
  vm_arch_reap_roots();
  n += vdisp_reap_dead();
  if (shm_reap_dead)
    shm_reap_dead();
  return n;
}

/* Wait (bounded, fault-context-safe: no schedule()) for an OOM-killed victim's
 * CPUs to leave its address space, then tear down its AS so frames & swap
 * slots return to the pool immediately (even while a live parent keeps its
 * zombie for waitpid). */
void process_oom_wait_and_reap(int victim_pid, uint32_t max_wait_ms) {
  if (victim_pid <= 0 || victim_pid >= MAX_PROCESSES)
    return;
  uint64_t t0 = timer_get_ms();
  uint64_t last_kick = t0;
  for (;;) {
    uint64_t flags = spinlock_acquire_irqsave(&proc_lock);
    struct process *v = &proc_table[victim_pid];
    int done = (v->as == 0 && v->phys_block_idx < 0);
    if (!done && (v->state == PROC_STATE_EXITED || v->state == PROC_STATE_FREE ||
                  v->state == PROC_STATE_THREAD_DONE)) {
      int off = !process_still_running(victim_pid) ||
                slot_claimed_only_by_halted_cpus(victim_pid);
      if (off) {
        (void)proc_release_mem_locked(v);
        done = (v->as == 0 && v->phys_block_idx < 0);
      }
    }
    (void)proc_reap_parked_locked();
    spinlock_release_irqrestore(&proc_lock, flags);
    vm_arch_reap_roots();
    if (done)
      return;

    uint64_t now = timer_get_ms();
    uint32_t me = get_cpuid();
    if (me < MAX_CPUS)
      cpu_heartbeat_ms[me] = now;
    if (now - t0 >= (uint64_t)max_wait_ms)
      return;
    if (now - last_kick >= 5) {
      last_kick = now;
      for (uint32_t c = 0; c < MAX_CPUS; c++) {
        if (current_pid_of_cpu((int)c) == victim_pid)
          resched_cpu(c);
      }
      group_kick_members(&proc_table[victim_pid], 0);
    }
    vm_arch_tlb_poll();
    safe_wfi();
  }
}
