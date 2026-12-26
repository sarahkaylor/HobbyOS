#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "kmem.h"
#include "vm.h"
#include "process.h"
#include "errno.h"
#include "fs.h"
#include "program_loader.h"
#include "timer.h"
#include "frame.h"
#include "vdisplay.h"
#include "blk_cache.h"
#include "display_mode.h"
#include "arch/trap.h"
#include "linux_syscall.h"

extern void uart_puts(const char* s);

static void test_process_init_and_create(void) {
  tests_run++;
  uart_puts("  Running test_process_init_and_create...\n");

  int pid1 = process_create();
  EXPECT_EQ((pid1 >= 0 && pid1 < MAX_PROCESSES), 1);

  struct process *p1 = process_get_pcb(pid1);
  EXPECT_EQ((p1 != 0), 1);
  EXPECT_EQ(p1->pid, pid1);
  EXPECT_EQ(p1->state, PROC_STATE_ALLOCATED);
  EXPECT_EQ(p1->parent_pid, -1);

  process_free(pid1);
}

static void test_process_set_entry(void) {
  tests_run++;
  uart_puts("  Running test_process_set_entry...\n");

  int pid = process_create();
  EXPECT_EQ((pid >= 0 && pid < MAX_PROCESSES), 1);

  process_set_entry(pid, USER_VIRT_BASE, USER_VIRT_STACK);

  struct process *p = process_get_pcb(pid);
  EXPECT_EQ((p != 0), 1);
  EXPECT_EQ(p->state, PROC_STATE_READY);
  // x31 in trap_frame mapping context is elr, x33 is sp_el0
  EXPECT_EQ(p->context[31], USER_VIRT_BASE);
  EXPECT_EQ(p->context[33], USER_VIRT_STACK);

  process_free(pid);
}

static void test_process_num_cpus(void) {
  tests_run++;
  uart_puts("  Running test_process_num_cpus...\n");

  // Runtime CPU count must be sane: at least one CPU, never above the
  // static ceiling. Before any CPU has idled the getter falls back to
  // MAX_CPUS, so the range check holds in every boot state.
  int n = process_get_num_cpus();
  uart_puts("  [process] reported CPUs=");
  print_int(n);
  uart_puts("\n");
  EXPECT_EQ((n >= 1 && n <= MAX_CPUS), 1);

  // Aggregate idle time must never exceed (uptime * MAX_CPUS ms); a
  // violation would mean idle was accumulated more than once per tick.
  extern uint64_t timer_get_ms(void);
  uint64_t up = timer_get_ms();
  uint64_t idle = process_get_total_idle_ms();
  EXPECT_EQ((idle <= up * (uint64_t)MAX_CPUS), 1);
}

/* ---------------------------------------------------------------------
 * P1 (docs/browser/p1-threads-design.md): threads, groups, futex-lite.
 * ------------------------------------------------------------------- */

/* A leader's PCB is the group anchor: new members share its address space,
 * carry tgid/is_thread/live_threads exactly per section 1, and route back
 * to the anchor through process_group(). */
static void test_process_thread_group(void) {
  tests_run++;
  uart_puts("  Running test_process_thread_group...\n");

  int lid = process_create();
  EXPECT_EQ((lid >= 0 && lid < MAX_PROCESSES), 1);
  struct process *leader = process_get_pcb(lid);
  EXPECT_EQ((leader != 0), 1);
  EXPECT_EQ(leader->tgid, lid);
  EXPECT_EQ(leader->is_thread, 0);
  EXPECT_EQ(leader->live_threads, 1);

  int tid = process_thread_create(leader, USER_VIRT_BASE + 0x100, 0x50,
                                  USER_VIRT_STACK, 0);
  EXPECT_EQ((tid >= 0 && tid < MAX_PROCESSES), 1);
  struct process *t = process_get_pcb(tid);
  EXPECT_EQ((t != 0), 1);
  EXPECT_EQ(t->is_thread, 1);
  EXPECT_EQ(t->tgid, lid);
  EXPECT_EQ(t->live_threads, 0); /* "0 elsewhere" (section 1) */
  EXPECT_EQ(t->parent_pid, -1);  /* threads are never waitpid()ed */
  EXPECT_EQ(leader->live_threads, 2);
  EXPECT_EQ((t->user_phys_base == leader->user_phys_base), 1);
  EXPECT_EQ((t->user_l2_table == leader->user_l2_table), 1);
  EXPECT_EQ(t->phys_block_idx, -1); /* threads never own a block */
  EXPECT_EQ(t->state, PROC_STATE_READY);
  EXPECT_EQ((t->context[31] == USER_VIRT_BASE + 0x100), 1); /* entry/pc */
  EXPECT_EQ((t->context[33] == USER_VIRT_STACK), 1);        /* sp */
  EXPECT_EQ(t->context[32], 0); /* fresh user: SPSR/RFLAGS classify bit */
#ifdef __x86_64__
  EXPECT_EQ(t->context[5], 0x50); /* rdi = arg */
  EXPECT_EQ(t->context[34], 0);   /* cs: 0 = classify fresh */
  EXPECT_EQ(t->context[35], 0);
#else
  EXPECT_EQ(t->context[0], 0x50); /* x0 = arg */
#endif
  /* Fresh FP image at create (F1.5 per-thread contract): the clean
     architectural default, never the creator's — all-zero on aarch64; the
     x86_64 reset image (FCW=0x037F, abridged FTW=0x00 = all registers
     empty, MXCSR=0x1F80, XSAVE header XSTATE_BV=x87|SSE, rest zero). */
#ifdef __x86_64__
  {
    uint8_t *img = (uint8_t *)t->fpu_state;
    EXPECT_EQ((img[0] == 0x7F && img[1] == 0x03 && img[4] == 0x00 &&
               img[24] == 0x80 && img[25] == 0x1F && img[26] == 0), 1);
    EXPECT_EQ((img[512] == 0x03 && img[513] == 0 && img[520] == 0 &&
               img[575] == 0 && img[576] == 0 && img[1023] == 0), 1);
  }
#else
  EXPECT_EQ((t->fpu_state[0] == 0 && t->fpu_state[65] == 0), 1);
#endif

  /* Routing: leaders map to themselves, members to the anchor, NULL stays. */
  EXPECT_EQ((process_group(leader) == leader), 1);
  EXPECT_EQ((process_group(t) == leader), 1);
  EXPECT_EQ((process_group(0) == 0), 1);

  /* Cleanup: kill the thread's tombstone bookkeeping and free both. */
  t->state = PROC_STATE_THREAD_DONE;
  leader->live_threads = 0;
  process_free(tid);
  process_free(lid);
}

/* Validation: flags == 0, entry/stack inside the caller's own region,
 * stack 16-aligned with a 16-byte slot available below it. */
static void test_process_thread_validation(void) {
  tests_run++;
  uart_puts("  Running test_process_thread_validation...\n");

  int lid = process_create();
  struct process *leader = process_get_pcb(lid);
  EXPECT_EQ((leader != 0), 1);

  EXPECT_EQ(process_thread_create(leader, USER_VIRT_BASE + 0x100, 0,
                                  USER_VIRT_STACK, 1), -EINVAL);
  EXPECT_EQ(process_thread_create(leader, USER_VIRT_BASE - 4, 0,
                                  USER_VIRT_STACK, 0), -EINVAL);
  EXPECT_EQ(process_thread_create(leader, USER_VIRT_BASE + USER_REGION_SIZE, 0,
                                  USER_VIRT_STACK, 0), -EINVAL);
  EXPECT_EQ(process_thread_create(leader, USER_VIRT_BASE + 0x100, 0,
                                  USER_VIRT_STACK + 8, 0), -EINVAL);
  EXPECT_EQ(process_thread_create(leader, USER_VIRT_BASE + 0x100, 0,
                                  USER_VIRT_BASE + 8, 0), -EINVAL);
  EXPECT_EQ(process_thread_create(0, USER_VIRT_BASE + 0x100, 0,
                                  USER_VIRT_STACK, 0), -EINVAL);

  process_free(lid);
}

/* THREAD_DONE reclamation: with the table full, only a dead thread's slot
 * (or a leader tombstone with live_threads == 0) is reusable.  The unit
 * context has no CPU claims, so the still_running gate passes trivially. */
static void test_process_thread_slot_reclaim(void) {
  tests_run++;
  uart_puts("  Running test_process_thread_slot_reclaim...\n");

  int lid = process_create();
  struct process *leader = process_get_pcb(lid);
  int tid = process_thread_create(leader, USER_VIRT_BASE + 0x100, 0,
                                  USER_VIRT_STACK, 0);
  EXPECT_EQ((tid >= 0), 1);

  /* Snapshot + poison every other slot: no FREE slot and no reclaimable
     tombstone survives except the ones this test creates. */
  static int saved[MAX_PROCESSES];
  for (int i = 0; i < MAX_PROCESSES; i++) {
    saved[i] = -1;
    struct process *q = process_get_pcb(i);
    if (!q || i == lid || i == tid)
      continue;
    if (q->state == PROC_STATE_FREE || q->state == PROC_STATE_EXITED ||
        q->state == PROC_STATE_THREAD_DONE) {
      saved[i] = q->state;
      q->state = PROC_STATE_ALLOCATED; /* poison: not reclaimable */
      q->is_thread = 0;
      q->live_threads = 1;
      q->phys_block_idx = -1;
      q->futex_uaddr = 0;
      q->wake_ms = 0;
    }
  }

  /* 1. Dead thread, unclaimed: reclaimable even while the anchor is gated
     by a live member. */
  struct process *t = process_get_pcb(tid);
  t->state = PROC_STATE_THREAD_DONE;
  leader->state = PROC_STATE_THREAD_DONE;
  leader->live_threads = 1;
  int r = process_create();
  EXPECT_EQ(r, tid);
  process_free(r);
  /* Re-tombstone the scratch slot for step 2. */
  t->state = PROC_STATE_THREAD_DONE;
  t->is_thread = 1;
  t->live_threads = 0;

  /* 2. Anchor gated by a live member and the thread slot poisoned: nothing
     is reclaimable -> create fails. */
  t->state = PROC_STATE_ALLOCATED;
  t->is_thread = 0;
  t->live_threads = 1;
  r = process_create();
  EXPECT_EQ(r, -1);

  /* 3. Release the gate: the anchor tombstone is reclaimed. */
  leader->live_threads = 0;
  r = process_create();
  EXPECT_EQ(r, lid);
  process_free(r);

  /* Restore the poisoned slots so later suites see a clean table. */
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    if (!q || saved[i] == -1)
      continue;
    q->state = saved[i];
    q->is_thread = 0;
    q->live_threads = 0;
    q->phys_block_idx = -1;
  }
}

/* futex-lite machine (section 5): immediate-return paths plus a fake parked
 * waiter exercising the wake scan (no scheduler needed). */
static void test_process_futex_machine(void) {
  tests_run++;
  uart_puts("  Running test_process_futex_machine...\n");

  int lid = process_create();
  struct process *leader = process_get_pcb(lid);
  EXPECT_EQ((leader != 0), 1);
  struct trap_frame tf;
  for (int i = 0; i < (int)(sizeof(tf) / sizeof(uint64_t)); i++)
    ((uint64_t *)&tf)[i] = 0;

  /* A real word inside the leader's physical region; the kernel reads it
     through the caller's physical translation. */
  uint64_t uaddr = USER_VIRT_BASE + 0x40;
  *(volatile uint32_t *)phys_to_virt(leader->user_phys_base + 0x40) = 7;

  /* WAIT: value mismatch -> -EAGAIN; timeout 0 with a match -> -ETIMEDOUT;
     misaligned -> -EINVAL; out of region -> -EFAULT. */
  EXPECT_EQ(process_futex(leader, &tf, uaddr, 0, 8, -1), -EAGAIN);
  EXPECT_EQ(process_futex(leader, &tf, uaddr, 0, 7, 0), -ETIMEDOUT);
  EXPECT_EQ(process_futex(leader, &tf, uaddr + 2, 0, 7, -1), -EINVAL);
  EXPECT_EQ(process_futex(leader, &tf, 0x1000, 0, 7, -1), -EFAULT);

  /* WAKE: val < 0 -> -EINVAL, val == 0 -> 0, unknown op -> -ENOSYS. */
  EXPECT_EQ(process_futex(leader, &tf, uaddr, 1, -5, 0), -EINVAL);
  EXPECT_EQ(process_futex(leader, &tf, uaddr, 1, 0, 0), 0);
  EXPECT_EQ(process_futex(leader, &tf, uaddr, 2, 0, 0), -ENOSYS);

  /* Fake a parked waiter in the SAME group and wake it. */
  int wid = process_create();
  struct process *w = process_get_pcb(wid);
  w->tgid = lid;
  w->state = PROC_STATE_FUTEX;
  w->futex_uaddr = uaddr;
  w->wake_ms = 12345;
  w->context[0] = 0xdead;
  EXPECT_EQ(process_futex(leader, &tf, uaddr, 1, 1, 0), 1);
  EXPECT_EQ(w->state, PROC_STATE_READY);
  EXPECT_EQ(w->futex_uaddr, 0);
  EXPECT_EQ(w->wake_ms, 0);
  EXPECT_EQ((w->context[0] == 0), 1); /* resume value: 0 */
  EXPECT_EQ(process_futex(leader, &tf, uaddr, 1, 1, 0), 0); /* nobody left */

  /* Another group's waiter on the same word is skipped (process-private). */
  w->state = PROC_STATE_FUTEX;
  w->futex_uaddr = uaddr;
  w->tgid = MAX_PROCESSES - 1;
  EXPECT_EQ(process_futex(leader, &tf, uaddr, 1, 1, 0), 0);
  w->state = PROC_STATE_READY;
  w->tgid = lid;

  /* A waiter parked on a different word is skipped too. */
  w->state = PROC_STATE_FUTEX;
  w->futex_uaddr = uaddr + 8;
  EXPECT_EQ(process_futex(leader, &tf, uaddr, 1, 1, 0), 0);
  w->state = PROC_STATE_READY;

  /* Two waiters in the same group: partial wake (val=1) leaves one parked,
     second wake drains the remaining waiter (validates proc_live_mask walk). */
  int wid2 = process_create();
  struct process *w2 = process_get_pcb(wid2);
  w->tgid = lid;
  w->state = PROC_STATE_FUTEX;
  w->futex_uaddr = uaddr;
  w2->tgid = lid;
  w2->state = PROC_STATE_FUTEX;
  w2->futex_uaddr = uaddr;
  EXPECT_EQ(process_futex(leader, &tf, uaddr, 1, 1, 0), 1);
  EXPECT_EQ((w->state == PROC_STATE_READY) + (w2->state == PROC_STATE_READY), 1);
  EXPECT_EQ(process_futex(leader, &tf, uaddr, 1, 4, 0), 1);
  EXPECT_EQ(w->state, PROC_STATE_READY);
  EXPECT_EQ(w2->state, PROC_STATE_READY);
  process_free(wid2);

  process_free(wid);
  process_free(lid);
}

/* TLS register plumbing (section 4): validation + the PCB word. */
static void test_process_set_tls(void) {
  tests_run++;
  uart_puts("  Running test_process_set_tls...\n");

  int lid = process_create();
  struct process *leader = process_get_pcb(lid);
  EXPECT_EQ((leader != 0), 1);

  EXPECT_EQ(process_set_tls(leader, USER_VIRT_BASE + 0x200), 0);
  EXPECT_EQ((leader->tls_base == USER_VIRT_BASE + 0x200), 1);
  EXPECT_EQ(process_set_tls(leader, 0x1000), -EINVAL);
  EXPECT_EQ(process_set_tls(leader, USER_VIRT_BASE + USER_REGION_SIZE), -EINVAL);
  /* leave the live register benign for the rest of the suite */
  process_set_tls(leader, USER_VIRT_BASE);

  process_free(lid);
}

/* ---------------------------------------------------------------------
 * P5 (docs/browser/p5-exec-signals-design.md): signals, kill, SIGPIPE.
 * ------------------------------------------------------------------- */

/* Row-83 storage side: validation, storage, query-back. */
static void test_p5_sigaction_storage(void) {
  tests_run++;
  uart_puts("  Running test_p5_sigaction_storage...\n");

  int pid = process_create();
  EXPECT_EQ((pid >= 0 && pid < MAX_PROCESSES), 1);
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);
  struct process *p = process_group(process_get_pcb(pid));

  struct ho_sigaction act = {0}, old = {0};

  /* range + reserved-signal rejections (D6/D7) */
  EXPECT_EQ(process_sigaction(0, 0, 0), -EINVAL);
  EXPECT_EQ(process_sigaction(HO_SIG_MAX, 0, 0), -EINVAL);
  EXPECT_EQ(process_sigaction(HO_SIGKILL, 0, 0), -EINVAL);
  EXPECT_EQ(process_sigaction(HO_SIGSTOP, 0, 0), -EINVAL);

  /* a real handler needs a valid in-region restorer */
  act.sa_handler = USER_VIRT_BASE + 0x1000;
  act.sa_restorer = 0;
  EXPECT_EQ(process_sigaction(HO_SIGPIPE, &act, 0), -EINVAL);
  act.sa_restorer = USER_VIRT_BASE + 0x2000;
  EXPECT_EQ(process_sigaction(HO_SIGPIPE, &act, 0), 0);
  EXPECT_EQ((p->sig_handler[HO_SIGPIPE] == USER_VIRT_BASE + 0x1000), 1);
  EXPECT_EQ((p->sig_restorer == USER_VIRT_BASE + 0x2000), 1);

  /* query form returns what was stored */
  EXPECT_EQ(process_sigaction(HO_SIGPIPE, 0, &old), 0);
  EXPECT_EQ((old.sa_handler == USER_VIRT_BASE + 0x1000), 1);
  EXPECT_EQ((old.sa_restorer == USER_VIRT_BASE + 0x2000), 1);
  EXPECT_EQ(old.sa_flags, 0);

  /* SIG_IGN needs no restorer; SIG_DFL clears */
  act.sa_handler = HO_SIG_IGN;
  act.sa_restorer = 0;
  EXPECT_EQ(process_sigaction(HO_SIGPIPE, &act, 0), 0);
  EXPECT_EQ((p->sig_handler[HO_SIGPIPE] == HO_SIG_IGN), 1);
  act.sa_handler = HO_SIG_DFL;
  EXPECT_EQ(process_sigaction(HO_SIGPIPE, &act, 0), 0);
  EXPECT_EQ(p->sig_handler[HO_SIGPIPE], 0);

  set_current_process_pid(0, old_pid);
  process_free(pid);
}

/* Row-16 semantics (D9): validation, ESRCH, disposition outcomes. */
static void test_p5_kill_semantics(void) {
  tests_run++;
  uart_puts("  Running test_p5_kill_semantics...\n");

  int pid = process_create();
  struct process *p = process_get_pcb(pid);
  EXPECT_EQ((p != 0), 1);

  /* unknown numbers -> -EINVAL (D6); missing target -> -ESRCH */
  EXPECT_EQ(process_signal(pid, 3), -EINVAL); /* SIGQUIT is not in the set */
  EXPECT_EQ(process_signal(pid, 40), -EINVAL);
  EXPECT_EQ(process_signal(999999, HO_SIGTERM), -ESRCH);
  EXPECT_EQ(process_signal(pid, 0), -EINVAL); /* sig 0 is the trap-layer check */

  /* handler disposition: accepted-and-recorded, group survives */
  p->sig_handler[HO_SIGTERM] = USER_VIRT_BASE + 0x4000;
  EXPECT_EQ(process_signal(pid, HO_SIGTERM), 0);
  EXPECT_EQ((p->sig_pending & (1ull << (HO_SIGTERM - 1))) != 0, 1);
  EXPECT_EQ((p->state != PROC_STATE_EXITED), 1);

  /* SIG_IGN: no-op, no pending */
  p->sig_pending = 0;
  p->sig_handler[HO_SIGTERM] = HO_SIG_IGN;
  EXPECT_EQ(process_signal(pid, HO_SIGTERM), 0);
  EXPECT_EQ(p->sig_pending, 0);

  /* default: immediate group kill with a signal-shaped status byte */
  p->sig_handler[HO_SIGTERM] = HO_SIG_DFL;
  EXPECT_EQ(process_signal(pid, HO_SIGTERM), 0);
  EXPECT_EQ(p->state, PROC_STATE_EXITED);
  EXPECT_EQ(p->exit_status, HO_SIGTERM);

  process_free(pid);
}

/* M6/L32: the compat signal set is Linux's, not the native frozen set.  A
 * Linux-ABI target must accept every number kill(2)/tgkill(2) accepts
 * (1..HO_SIG_MAX-1); the native contract must not move.  This is the
 * regression for `pthread_kill failed at suspend`: Boehm's GC suspends
 * threads with pthread_kill(tid, SIGPWR=30), and -EINVAL for a live parked
 * thread is a fatal error in GC_suspend_all (it only tolerates ESRCH). */
static void test_p5_compat_signal_range(void) {
  tests_run++;
  uart_puts("  Running test_p5_compat_signal_range...\n");

  int pid = process_create();
  struct process *p = process_get_pcb(pid);
  EXPECT_EQ((p != 0), 1);

  /* native target, native set: SIGPWR / SIGXCPU / SIGQUIT stay -EINVAL */
  p->abi_flags = 0;
  EXPECT_EQ(process_signal(pid, 30), -EINVAL); /* SIGPWR  */
  EXPECT_EQ(process_signal(pid, 24), -EINVAL); /* SIGXCPU */
  EXPECT_EQ(process_signal(pid, 3), -EINVAL);  /* SIGQUIT */

  /* a Linux-ABI target accepts the SAME numbers (a real handler, so the
     disposition is "record pending", never the default action) */
  p->abi_flags |= PROC_FLAG_LINUX_ABI;
  p->sig_handler[30] = USER_VIRT_BASE + 0x5000;
  p->sig_handler[24] = USER_VIRT_BASE + 0x6000;
  p->sig_handler[3] = USER_VIRT_BASE + 0x7000;
  p->sig_pending = 0;
  EXPECT_EQ(process_signal(pid, 30), 0);
  EXPECT_EQ((p->sig_pending & (1ull << 29)) != 0, 1);
  EXPECT_EQ(process_signal(pid, 24), 0);
  EXPECT_EQ((p->sig_pending & (1ull << 23)) != 0, 1);
  EXPECT_EQ(process_signal(pid, 3), 0);
  EXPECT_EQ((p->sig_pending & (1ull << 2)) != 0, 1);

  /* rt numbers were already accepted for compat; keep them accepted */
  p->sig_handler[35] = USER_VIRT_BASE + 0x8000;
  EXPECT_EQ(process_signal(pid, 35), 0);

  /* out of range is EINVAL for every target, as Linux has it */
  EXPECT_EQ(process_signal(pid, 0), -EINVAL);
  EXPECT_EQ(process_signal(pid, HO_SIG_MAX), -EINVAL);

  process_free(pid);
}

/* M6/L46: a THREAD-DIRECTED signal belongs to exactly one PCB -- and the
 * count of PCBs a suspend is accepted for equals the count that hold the
 * pending bit.
 *
 * GC_stop_world() sem_waits once per pthread_kill(SIGPWR) that returned 0, so
 * a plant that lands on the wrong thread (or on a thread that cannot run a
 * handler) keeps Boehm's world stopped for ever.  Measured: a SIGPWR aimed at
 * the MAIN thread (tgkill(tid=main)) was recorded in the group's
 * process-directed set on the anchor, a thread created moments earlier -- not
 * yet registered with the GC -- consumed it at its trap exit, entered
 * GC_suspend_handler_inner with GC_lookup_thread()==NULL and died at VA=0x20,
 * while the collector waited for an ack the main thread could no longer give
 * (tp_starve probe, docs/rimworld-launch-log.md 33).
 *
 * The invariant pinned here is the one GC_suspend_all depends on:
 *   (a) a tid-directed signal sets the directed bit of THAT pcb and of no
 *       other pcb, and the group's process-directed set stays clear;
 *   (b) the number of accepted plants equals the number of pended pcbs;
 *   (c) a pcb that has left the suspend set (THREAD_DONE) answers -ESRCH, so
 *       the walk skips it exactly as Linux's tgkill to a dead task would.
 */
static void test_p5_directed_signal_owner(void) {
  tests_run++;
  uart_puts("  Running test_p5_directed_signal_owner...\n");

  int pid = process_create();
  struct process *p = process_group(process_get_pcb(pid));
  EXPECT_EQ((p != 0), 1);
  if (!p)
    return;
  p->abi_flags |= PROC_FLAG_LINUX_ABI;
  p->sig_handler[30] = USER_VIRT_BASE + 0x5000; /* SIGPWR, real handler */
  p->sig_handler[3] = USER_VIRT_BASE + 0x6000;  /* SIGQUIT (group-directed) */
  p->sig_pending = 0;
  p->sig_pending_dir = 0;

  /* Three members of the group, synthesized the way thread_alloc_common()
     leaves them (pid == slot, tgid == anchor, handlers on the anchor). */
  int th[3] = {-1, -1, -1};
  int got = 0;
  for (int i = 1; i < MAX_PROCESSES && got < 3; i++) {
    struct process *q = process_get_pcb(i);
    if (!q || q->state != PROC_STATE_FREE)
      continue;
    q->pid = i;
    q->tgid = pid;
    q->is_thread = 1;
    q->state = PROC_STATE_BLOCKED;
    q->abi_flags = p->abi_flags;
    q->sig_pending = 0;
    q->sig_pending_dir = 0;
    th[got++] = i;
  }
  EXPECT_EQ(got, 3);

  /* (a) thread-directed to a WORKER: only the worker holds it. */
  EXPECT_EQ(process_signal(th[0], 30), 0);
  EXPECT_EQ((p->sig_pending_dir & (1ull << 29)) != 0, 0);
  EXPECT_EQ((p->sig_pending & (1ull << 29)) != 0, 0);
  EXPECT_EQ((process_get_pcb(th[0])->sig_pending_dir & (1ull << 29)) != 0, 1);
  EXPECT_EQ((p->sig_pending & (1ull << 29)) != 0, 0); /* never group-wide */

  /* thread-directed to the MAIN thread (tgkill(main_tid)): the anchor's own
     directed set, which no member may consume -- this is the shape that stole
     the suspend.  Note the difference from process_signal(pid, ...) below:
     kill(2) on the group pid is process-directed by definition. */
  EXPECT_EQ(process_signal_directed(pid, 30, 1), 0);
  EXPECT_EQ((p->sig_pending_dir & (1ull << 29)) != 0, 1);
  EXPECT_EQ(p->sig_pending, 0);
  EXPECT_EQ(process_get_pcb(th[1])->sig_pending, 0);
  EXPECT_EQ(process_get_pcb(th[1])->sig_pending_dir, 0);
  EXPECT_EQ(process_get_pcb(th[2])->sig_pending_dir, 0);

  /* kill(2) on the group pid is process-directed: it stays on the anchor's
     process set and any member may take it (Linux's own rule). */
  EXPECT_EQ(process_signal(pid, 30), 0);
  EXPECT_EQ((p->sig_pending & (1ull << 29)) != 0, 1);
  p->sig_pending &= ~(1ull << 29);

  /* (b) count(plants accepted) == count(pcbs holding the bit). */
  int planted = 0, pended = 0;
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    if (!q || q->state == PROC_STATE_FREE)
      continue;
    if (q->tgid != pid && q->pid != pid)
      continue;
    if ((q->sig_pending_dir & (1ull << 29)) != 0)
      pended++;
  }
  EXPECT_EQ(pended, 2); /* th[0] + the anchor: exactly the two plants above */
  /* (and one plant each for the other two workers turns 2 into 4) */
  planted += process_signal(th[1], 30) == 0;
  planted += process_signal(th[2], 30) == 0;
  EXPECT_EQ(planted, 2);
  pended = 0;
  for (int i = 1; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    if (!q || q->state == PROC_STATE_FREE)
      continue;
    if (q->tgid != pid && q->pid != pid)
      continue;
    if ((q->sig_pending_dir & (1ull << 29)) != 0)
      pended++;
  }
  EXPECT_EQ(pended, 4); /* every accepted plant has exactly one owner */

  /* A process-directed signal (kill(pid) on the group leader) still lives on
     the anchor's process set -- that half of the contract must not move. */
  EXPECT_EQ(process_signal(pid, 3), 0); /* SIGQUIT, process-directed */
  EXPECT_EQ((p->sig_pending & (1ull << 2)) != 0, 1);
  EXPECT_EQ((p->sig_pending_dir & (1ull << 2)) != 0, 0);

  /* (c) out of the suspend set: -ESRCH, and no bit left behind. */
  struct process *dead = process_get_pcb(th[2]);
  dead->state = PROC_STATE_THREAD_DONE;
  dead->sig_pending_dir = 0;
  EXPECT_EQ(process_signal(th[2], 30), -ESRCH);

  /* restore */
  for (int i = 0; i < 3; i++) {
    struct process *q = process_get_pcb(th[i]);
    q->state = PROC_STATE_FREE;
    q->is_thread = 0;
    q->tgid = 0;
    q->sig_pending = 0;
    q->sig_pending_dir = 0;
  }
  p->sig_pending = 0;
  p->sig_pending_dir = 0;
  process_free(pid);
}

/* D10: the write-side SIGPIPE disposition matrix. */
static void test_p5_sigpipe_semantics(void) {
  tests_run++;
  uart_puts("  Running test_p5_sigpipe_semantics...\n");

  int pid = process_create();
  struct process *p = process_group(process_get_pcb(pid));

  /* SIG_IGN (the WebKit child): -EPIPE keeps flowing, group survives */
  p->sig_handler[HO_SIGPIPE] = HO_SIG_IGN;
  EXPECT_EQ(signal_epipe(p), 0);
  EXPECT_EQ(p->sig_pending, 0);
  EXPECT_EQ((p->state != PROC_STATE_EXITED), 1);

  /* real handler: pending bit set, survives */
  p->sig_handler[HO_SIGPIPE] = USER_VIRT_BASE + 0x3000;
  EXPECT_EQ(signal_epipe(p), 0);
  EXPECT_EQ((p->sig_pending & (1ull << (HO_SIGPIPE - 1))) != 0, 1);

  /* default: the writer's group dies immediately, WTERMSIG = SIGPIPE */
  p->sig_handler[HO_SIGPIPE] = HO_SIG_DFL;
  p->sig_pending = 0;
  EXPECT_EQ(signal_epipe(p), 1);
  EXPECT_EQ(p->state, PROC_STATE_EXITED);
  EXPECT_EQ(p->exit_status, HO_SIGPIPE);

  process_free(pid);
}

/* Row-85 storage side: env blob readback + truncation contract. */
static void test_p5_env_readback(void) {
  tests_run++;
  uart_puts("  Running test_p5_env_readback...\n");

  int pid = process_create();
  struct process *p = process_group(process_get_pcb(pid));

  EXPECT_EQ(sys_readenv(p, -1, 0, 0), 0); /* empty set */
  EXPECT_EQ(sys_readenv(p, 0, 0, 0), -EINVAL);

  const char blob[] = "A=1\0B=22";
  for (unsigned i = 0; i < sizeof(blob); i++)
    p->env[i] = blob[i];
  p->envc = 2;

  EXPECT_EQ(sys_readenv(p, -1, 0, 0), 2);

  char buf[16];
  int len = sys_readenv(p, 0, buf, sizeof(buf));
  EXPECT_EQ(len, 3);
  EXPECT_EQ(buf[0], 'A');
  EXPECT_EQ(buf[2], '1');
  EXPECT_EQ(buf[3], '\0');
  len = sys_readenv(p, 1, buf, sizeof(buf));
  EXPECT_EQ(len, 4);
  EXPECT_EQ(buf[1], '=');
  EXPECT_EQ(buf[3], '2');
  EXPECT_EQ(sys_readenv(p, 2, buf, sizeof(buf)), -EINVAL);

  /* truncation: size clamps and still NUL-terminates */
  len = sys_readenv(p, 1, buf, 3);
  EXPECT_EQ(len, 2);
  EXPECT_EQ(buf[2], '\0');

  process_free(pid);
}

/* D5.3/D5.4: unified reap delivery on the KILL path -- a parent parked in
 * WAIT_CHILD wakes with the status when a third party kills the child
 * (the confirmed wakeup gap), and SIGCHLD goes pending. */
static void test_p5_reap_delivery_on_kill(void) {
  tests_run++;
  uart_puts("  Running test_p5_reap_delivery_on_kill...\n");

  int ppid = process_create();
  int ppid2 = process_create();
  int cpid = process_create();
  EXPECT_EQ((ppid >= 0 && ppid2 >= 0 && cpid >= 0), 1);
  struct process *parent = process_get_pcb(ppid);
  struct process *parent2 = process_get_pcb(ppid2);
  struct process *child = process_get_pcb(cpid);

  child->parent_pid = ppid;
  /* Park both parents; #1 wants exactly this child, #2 wants another pid. */
  parent->state = PROC_STATE_WAIT_CHILD;
  parent->context[0] = cpid;
  parent->context[1] = USER_VIRT_BASE + 0x120;
  parent->wait_status_va = USER_VIRT_BASE + 0x120;
  parent2->state = PROC_STATE_WAIT_CHILD;
  parent2->context[0] = 9999;

  /* Third-party default kill (SIGTERM without a handler). */
  EXPECT_EQ(process_signal(cpid, HO_SIGTERM), 0);

  /* Parent #1 woke with the reap result; the status word landed in its
     region; the zombie slot was delivered (FREE). */
  EXPECT_EQ(parent->state, PROC_STATE_READY);
  EXPECT_EQ((int)parent->context[0], cpid);
  EXPECT_EQ(child->state, PROC_STATE_FREE);
  EXPECT_EQ(*(int *)phys_to_virt(parent->user_phys_base + 0x120), HO_SIGTERM);
  EXPECT_EQ((parent->sig_pending & (1ull << (HO_SIGCHLD - 1))) != 0, 1);

  /* Parent #2 was waiting for a different pid: still parked. */
  EXPECT_EQ(parent2->state, PROC_STATE_WAIT_CHILD);

  process_free(ppid2);
  process_free(ppid);
  process_free(cpid);
}

/* D5.1/D5.7: waitpid option validation, EFAULT, and the WNOHANG reap. */
static void test_p5_waitpid_validation(void) {
  tests_run++;
  uart_puts("  Running test_p5_waitpid_validation...\n");

  int ppid = process_create();
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, ppid);

  struct trap_frame tf;
  for (unsigned i = 0; i < sizeof(tf) / sizeof(uint64_t); i++)
    ((uint64_t *)&tf)[i] = 0;

  /* unknown option bits -> -EINVAL (before any child scan) */
  tf.regs[0] = -1;
  tf.regs[1] = USER_VIRT_BASE + 0x200;
  tf.regs[2] = 4;
  EXPECT_EQ(process_waitpid(&tf), -EINVAL);

  /* out-of-region status pointer -> -EFAULT */
  tf.regs[2] = 0;
  tf.regs[1] = 0x1000;
  EXPECT_EQ(process_waitpid(&tf), -EFAULT);

  /* no children at all -> -ECHILD; WUNTRACED is accepted (ignored) */
  tf.regs[1] = USER_VIRT_BASE + 0x200;
  tf.regs[2] = 1;
  struct process *wcaller = process_get_pcb(ppid);
  EXPECT_EQ(wcaller->echild_logged, 0); /* diagnostic not yet spoken */
  EXPECT_EQ(process_waitpid(&tf), -ECHILD);
  /* CI 2026-10-26: the ECHILD diagnostic must speak ONCE per PCB.  A
     long-lived parent polls waitpid() in its main loop (desktop_reap_
     children() every iteration), so ECHILD-with-no-children is its steady
     state: one line per CALL produced 811k lines in a 12-minute ARM T3 run
     (99.97% of the serial), saturated the UART, and starved the shell test
     into a false "SHELLTEST WATCHDOG: protocol stalled 25 s" FAIL.  The
     latch is the observable here -- a unit test cannot capture the console --
     and it is what makes the second and every later call silent. */
  EXPECT_EQ(wcaller->echild_logged, 1);
  tf.regs[2] = 1 | 2;
  EXPECT_EQ(process_waitpid(&tf), -ECHILD);
  EXPECT_EQ(wcaller->echild_logged, 1); /* still one, not a running count */

  /* an EXITED child reaps via WNOHANG (status ptr NULL: the write itself
     is covered by the kill-path test above and by PROC_T on device) */
  int cpid = process_create();
  struct process *ch = process_get_pcb(cpid);
  ch->parent_pid = ppid;
  ch->state = PROC_STATE_EXITED;
  ch->exit_status = 42 << 8;
  tf.regs[0] = -1;
  tf.regs[1] = 0;
  tf.regs[2] = 1;
  EXPECT_EQ(process_waitpid(&tf), cpid);
  EXPECT_EQ(ch->state, PROC_STATE_FREE);

  set_current_process_pid(0, old_pid);
  process_free(ppid);
}

/* W2-5 (selfhost): process_wait4 -- SYS_WAIT4 core.  The rusage out-param
 * rides tf->regs[3]; a bad buffer -> -EFAULT; a reap fills the caller's
 * Linux-shaped rusage blob (144 bytes: two timevals, then 14 longs) with
 * documented values (zeros except ru_maxrss = the v1 resident block size
 * in KiB at byte offset 32). */
static void test_p5_wait4_rusage(void) {
  tests_run++;
  uart_puts("  Running test_p5_wait4_rusage...\n");
  /* P1 (S5): the v1 status/rusage VAs below are only live on the kernel
     table (the v1 window); an earlier suite can leave a v2 root loaded, and a
     native v2 root no longer carries the identity map that used to absorb
     these stores (they landed in pool frame 0x44000400).  A v1 process always
     runs on the kernel table, so put this context there. */
  vm_arch_restore_kernel();

  int ppid = process_create();
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, ppid);
  struct process *par = process_get_pcb(ppid);

  struct trap_frame tf;
  for (unsigned i = 0; i < sizeof(tf) / sizeof(uint64_t); i++)
    ((uint64_t *)&tf)[i] = 0;

  /* Out-of-region rusage pointer -> -EFAULT (in-window status OK, no
     children yet; the rusage check precedes any child scan). */
  tf.regs[0] = -1;
  tf.regs[1] = USER_VIRT_BASE + 0x200;
  tf.regs[2] = 1;            /* WNOHANG */
  tf.regs[3] = 0x1000;       /* bogus rusage VA */
  EXPECT_EQ(process_wait4(&tf), -EFAULT);

  /* A reapable v1 child (process_create also sets user_phys_base). */
  int cpid = process_create();
  struct process *ch = process_get_pcb(cpid);
  ch->parent_pid = ppid;
  ch->state = PROC_STATE_EXITED;
  ch->exit_status = 7 << 8;

  uint64_t st_va = USER_VIRT_BASE + 0x400; /* status out */
  uint64_t ru_va = USER_VIRT_BASE + 0x500; /* rusage out, 144 B */
  tf.regs[0] = cpid;
  tf.regs[1] = st_va;
  tf.regs[2] = 1;
  tf.regs[3] = ru_va;
  EXPECT_EQ(process_wait4(&tf), cpid);
  EXPECT_EQ(ch->state, PROC_STATE_FREE);

  /* Status word: the immediate-reap path writes it through the direct
     user VA (the P2 contract -- the waiting process's own context where
     USER_VIRT_BASE is live).  At unit test time USER_VIRT_BASE is the
     boot identity map, so read it back at the SAME VA.  (The rusage
     store below deliberately goes through user_phys_base -- the v1
     physical translation -- which is why THAT one is inspected via the
     parent's physical block.) */
  EXPECT_EQ(*(int *)(uint64_t)st_va, 7 << 8);

  /* The rusage blob landed at ru_va: everything zero except the 8-byte
     ru_maxrss at byte offset 32 (USER_REGION_SIZE/1024 = 0x8000 -> one
     non-zero byte). */
  uint8_t *ru = (uint8_t *)phys_to_virt(par->user_phys_base + (ru_va - USER_VIRT_BASE));
  int nonzero = 0;
  for (int k = 0; k < (int)HO_RUSAGE_SIZE; k++)
    if (ru[k]) nonzero++;
  EXPECT_EQ(nonzero, 1);
  int64_t maxrss = 0;
  for (int k = 0; k < 8; k++)
    maxrss |= ((int64_t)ru[32 + k]) << (8 * k);
  EXPECT_EQ(maxrss, (int64_t)(USER_REGION_SIZE / 1024));

  set_current_process_pid(0, old_pid);
  process_free(ppid);
}

/* W2-10 (selfhost): the exec argv envelope must comfortably exceed the
 * old 256 B / 32-arg blob -- a 60-arg, ~480 B blob (dead at the old
 * limits) round-trips through proc_set_argv_array + sys_readargv. */
static void test_w2_argv_envelope(void) {
  tests_run++;
  uart_puts("  Running test_w2_argv_envelope...\n");

  /* Compile-time contract, made explicit at runtime. */
  EXPECT_EQ(HO_EXEC_ARGV_LEN >= 2048, 1);
  EXPECT_EQ(HO_EXEC_MAX_ARGS >= 64, 1);

  int pid = process_create();
  struct process *p = process_group(process_get_pcb(pid));
  EXPECT_EQ((p != 0), 1);

  /* 60 args of ~8 bytes each = ~480 B: over the old 256 B blob and the
     old 32-arg cap, under the new 4096 B / 128-arg envelope. */
  char blob[HO_EXEC_ARGV_LEN];
  int nargs = 60;
  int pos = 0;
  for (int i = 0; i < nargs; i++) {
    blob[pos++] = 'A';
    blob[pos++] = 'R';
    blob[pos++] = 'G';
    blob[pos++] = '-';
    blob[pos++] = (char)('0' + (i / 100) % 10);
    blob[pos++] = (char)('0' + (i / 10) % 10);
    blob[pos++] = (char)('0' + i % 10);
    blob[pos++] = '\0';
  }
  blob[pos] = '\0';
  EXPECT_EQ(pos > 256, 1);        /* provably past the old 256 B blob */

  EXPECT_EQ(proc_set_argv_array(p, blob, nargs), 0);
  EXPECT_EQ(p->eargc, nargs);
  EXPECT_EQ(sys_readargv(p, -1, 0, 0), nargs);

  char buf[64];
  int got = sys_readargv(p, 0, buf, sizeof buf);     /* "ARG-000" */
  EXPECT_EQ(got, 7);
  EXPECT_EQ(buf[0], 'A');
  EXPECT_EQ(buf[6], '0');
  got = sys_readargv(p, nargs - 1, buf, sizeof buf); /* "ARG-059" */
  EXPECT_EQ(got, 7);
  EXPECT_EQ(buf[0], 'A');
  EXPECT_EQ(buf[6], '9');
  EXPECT_EQ(sys_readargv(p, nargs, buf, sizeof buf), -1); /* out of range */

  process_free(pid);
}
static void test_p5_exec_env_and_apply(void) {
  tests_run++;
  uart_puts("  Running test_p5_exec_env_and_apply...\n");

  int pid = process_create();
  EXPECT_EQ((pid >= 0 && pid < MAX_PROCESSES), 1);
  struct process *p = process_group(process_get_pcb(pid));

  /* envp == NULL -> empty blob, count 0; bad array pointer -> -1 */
  char blob[HO_ENV_LEN];
  int cnt = -1;
  EXPECT_EQ(process_read_envp(p, 0, blob, HO_ENV_LEN, &cnt), 0);
  EXPECT_EQ(cnt, 0);
  EXPECT_EQ(blob[0], '\0');
  EXPECT_EQ(process_read_envp(p, (const char *const *)0x1000, blob,
                               HO_ENV_LEN, &cnt), -1);

  /* Two open fds, first CLOEXEC via fcntl(F_SETFD). */
  int old_pid = cpu_current_pids[0];
  set_current_process_pid(0, pid);
  int fd1 = file_open(p, "TEST.TXT", 0);
  int fd2 = file_open(p, "TEST.TXT", 0);
  EXPECT_EQ((fd1 >= 0 && fd2 >= 0), 1);
  EXPECT_EQ(file_fcntl(p, fd1, K_F_GETFD, 0), 0);
  EXPECT_EQ(file_fcntl(p, fd1, K_F_SETFD, K_FD_CLOEXEC), 0);
  EXPECT_EQ(file_fcntl(p, fd1, K_F_GETFD, 0), 1);
  EXPECT_EQ(file_fcntl(p, fd2, K_F_GETFD, 0), 0);

  /* Dispositions: caught -> DFL, ignored stays ignored, pending cleared. */
  p->sig_handler[HO_SIGTERM] = USER_VIRT_BASE + 0x5000;
  p->sig_handler[HO_SIGINT] = HO_SIG_IGN;
  p->sig_pending = 0xFFFFFFFFull;

  const char envblob[] = "A=1\0B=22\0";
  process_exec_apply(p, envblob, 2);

  EXPECT_EQ(fd_cloexec_test(p->fd_cloexec, fd1), 0); /* bit cleared */
  EXPECT_EQ(p->open_fds[fd1], -1);                  /* sweep closed it */
  EXPECT_EQ((p->open_fds[fd2] != -1), 1);           /* others survive */
  EXPECT_EQ(p->envc, 2);
  EXPECT_EQ(p->env[0], 'A');
  EXPECT_EQ(p->env[2], '1');
  EXPECT_EQ(p->env[4], 'B');
  EXPECT_EQ(p->sig_handler[HO_SIGTERM], 0);           /* caught -> DFL */
  EXPECT_EQ(p->sig_handler[HO_SIGINT], HO_SIG_IGN);   /* ignored stays */
  EXPECT_EQ(p->sig_pending, 0);
  EXPECT_EQ(sys_readenv(p, -1, 0, 0), 2);

  file_close(p, fd2);
  set_current_process_pid(0, old_pid);
  process_free(pid);
}

/* Famine fail-fast regression (P8.2 soak): with the process table full,
 * a CHILD load (real caller pid) must give up with -EAGAIN (folded to
 * -1 by the v2 wrapper) after the short child retry budget instead of
 * retrying ~30 minutes like the pre-fix loop — that outlasted the
 * transient, flooded the console, and wedged the soak at 1 round.  The
 * 2 s budget is real wall time (timer_get_ms reads the ARM generic
 * counter), so the test self-bounds; the elapsed assertion would catch a
 * regression back to the unbounded retry. */
static void test_loader_fail_fast_full_table(void) {
  tests_run++;
  uart_puts("  Running test_loader_fail_fast_full_table...\n");

  /* Snapshot + poison every PCB slot so process_create_v2() must fail.
     Mirror the slot-reclaim test's poison fields (no stale block/AS
     pointers for the reclaim scan to touch). */
  static int saved[MAX_PROCESSES];
  for (int i = 0; i < MAX_PROCESSES; i++) {
    saved[i] = -1;
    struct process *q = process_get_pcb(i);
    if (!q || q->state != PROC_STATE_FREE)
      continue;
    saved[i] = q->state;
    q->state = PROC_STATE_ALLOCATED; /* poison: not reclaimable */
    q->is_thread = 0;
    q->live_threads = 1;
    q->phys_block_idx = -1;
    q->as = 0;
    q->futex_uaddr = 0;
    q->wake_ms = 0;
  }

  uint64_t t0 = timer_get_ms();
  /* Child spawn (caller_pid >= 0): must give up (bounded), not loop for
     ~30 minutes. */
  int r = load_and_run_program_v2("NOPE.BIN", -1, -1, -1, 1, 0);
  uint64_t elapsed = timer_get_ms() - t0;

  EXPECT_EQ(r, -1);                  /* -EAGAIN folded by the wrapper */
  EXPECT_EQ((int)(elapsed < 25000), 1); /* child budget is 20 s, not 30 min */

  /* Restore the table so later suites see a clean state. */
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    if (!q || saved[i] == -1)
      continue;
    q->state = saved[i];
    q->is_thread = 0;
    q->live_threads = 0;
    q->phys_block_idx = -1;
    q->as = 0;
  }
}

/* ---------------------------------------------------------------------
 * L85: the address-space guard on the same decision.  A stale heartbeat is
 * an INFERENCE about time; a group AS still loaded on a live CPU is a FACT
 * about that CPU's translation.  The RimWorld IceWM lane measured what
 * happens when the reaper trusts the inference: [LOSTWAKE] disposing +
 * reclaiming pid=30 Loading.AsyncRead one line before the thread died
 * executing its own stack (PC=0x112B806700, the bytes of its thread name).
 * This test drives the new `as_on_live_cpu` input directly (it is a parameter
 * precisely so it can be driven), plus the torn-down case.
 * ------------------------------------------------------------------- */
static void test_lostwake_as_live_blocks_reclaim(void) {
  tests_run++;
  uart_puts("  Running test_lostwake_as_live_blocks_reclaim...\n");

  extern int cpu_current_pids[MAX_CPUS];
  extern volatile uint64_t cpu_heartbeat_ms[MAX_CPUS];
  extern spinlock_t proc_lock;

  static int saved_state[MAX_PROCESSES];
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    saved_state[i] = q ? q->state : PROC_STATE_FREE;
  }
  int saved_claims[MAX_CPUS];
  uint64_t saved_hb[MAX_CPUS];
  for (int c = 0; c < MAX_CPUS; c++) {
    saved_claims[c] = cpu_current_pids[c];
    saved_hb[c] = cpu_heartbeat_ms[c];
  }

  const int k = 9;
  const int c2 = 2;
  const uint64_t now_ms = 1000000;
  const uint64_t stale_hb = now_ms - LOSTWAKE_DEAD_OWNER_MS - 1;

  for (int i = 0; i < MAX_PROCESSES; i++) {
    if (i == k)
      continue;
    struct process *q = process_get_pcb(i);
    if (q)
      q->state = PROC_STATE_THREAD_DONE;
  }

  uint64_t f = spinlock_acquire_irqsave(&proc_lock);
  process_get_pcb(k)->state = PROC_STATE_RUNNING;
  process_get_pcb(k)->teardown_done = 0;
  cpu_current_pids[c2] = k;
  cpu_heartbeat_ms[c2] = stale_hb;

  /* Control: stale claim, no AS on any CPU, table drained -> the recovery
     still works (this is the frozen-soak case it exists for). */
  EXPECT_EQ(lostwake_stale_claim_decide_at(k, now_ms, 0), 1);

  /* The measured defect: the same slot with its AS still loaded on a CPU is
     executing; no requeue, no dispose. */
  EXPECT_EQ(lostwake_stale_claim_decide_at(k, now_ms, 1), 0);

  /* A slot already torn down is never a requeue candidate either: its group's
     AS/frames are on their way out, so resuming it runs into freed memory. */
  process_get_pcb(k)->teardown_done = 1;
  EXPECT_EQ(lostwake_stale_claim_decide_at(k, now_ms, 0), 0);
  process_get_pcb(k)->teardown_done = 0;

  spinlock_release_irqrestore(&proc_lock, f);

  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    if (q)
      q->state = saved_state[i];
  }
  for (int c = 0; c < MAX_CPUS; c++) {
    cpu_current_pids[c] = saved_claims[c];
    cpu_heartbeat_ms[c] = saved_hb[c];
  }
}

/* ---------------------------------------------------------------------
 * P8.2 class-B idle-fix regression: the lostwake stale-claim reclaim
 * decision.  Covers the frozen-soak signature — a RUNNING slot whose
 * every claimer has a stale heartbeat (a CPU that consumed the wake but
 * never ran the body and never returned to the scheduler) with the rest
 * of the table drained — and its false sides (live claimer / busy table)
 * so the historical x64 double-run (reclaiming a genuinely-running
 * process whose owner was merely print-stalled, tearing its frames) can
 * never come back without this test failing.  Runs in EL1 before the
 * scheduler, so no 30-minute soak is needed to cover the class.
 * ------------------------------------------------------------------- */
static void test_lostwake_stale_claim_reclaim(void) {
  tests_run++;
  uart_puts("  Running test_lostwake_stale_claim_reclaim...\n");

  extern int cpu_current_pids[MAX_CPUS];
  extern volatile uint64_t cpu_heartbeat_ms[MAX_CPUS];
  extern spinlock_t proc_lock;

  /* Snapshot everything the test touches. */
  static int saved_state[MAX_PROCESSES];
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    saved_state[i] = q ? q->state : PROC_STATE_FREE;
  }
  int saved_claims[MAX_CPUS];
  uint64_t saved_hb[MAX_CPUS];
  for (int c = 0; c < MAX_CPUS; c++) {
    saved_claims[c] = cpu_current_pids[c];
    saved_hb[c] = cpu_heartbeat_ms[c];
  }

  const int k = 5;  /* the stuck slot (pid == slot index) */
  const int c3 = 3; /* the vanished claimer */
  /* Injected clock for the decision: a fabricated mid-run instant, so the
     test is deterministic on both arches (x64's early-boot clock can be a
     small value; ARM's is uptime-based).  Stale == heartbeat older than
     LOSTWAKE_DEAD_OWNER_MS at this instant. */
  const uint64_t now_ms = 1000000;
  const uint64_t stale_hb = now_ms - LOSTWAKE_DEAD_OWNER_MS - 1;

  /* Clean the table: drain every other slot so the drain check sees
     exactly what each case sets up. */
  for (int i = 0; i < MAX_PROCESSES; i++) {
    if (i == k)
      continue;
    struct process *q = process_get_pcb(i);
    if (q)
      q->state = PROC_STATE_THREAD_DONE;
  }

  uint64_t f = spinlock_acquire_irqsave(&proc_lock);

  /* L85: this fixture fabricates a scheduler table, so it must state the
     premise it wants.  A slot left `teardown_done` by an earlier suite is not
     a requeue candidate any more (that is the new rule under test in
     test_lostwake_as_live_blocks_reclaim), and inheriting the flag here would
     make the frozen-soak case read as "already disposed". */
  int saved_td = process_get_pcb(k)->teardown_done;
  process_get_pcb(k)->teardown_done = 0;
  /* ...and the world is "every claimer stale": k may only be claimed by c3. */
  for (int c = 0; c < MAX_CPUS; c++)
    if (c != c3 && cpu_current_pids[c] == k)
      cpu_current_pids[c] = -1;

  /* Case 1: the frozen-soak signature — RUNNING, stale claim, drained:
     must reclaim. */
  process_get_pcb(k)->state = PROC_STATE_RUNNING;
  cpu_current_pids[c3] = k;
  cpu_heartbeat_ms[c3] = stale_hb;
  EXPECT_EQ(lostwake_stale_claim_reclaimable_at(k, now_ms), 1);

  /* Case 2: same, but the claimer's heartbeat is fresh (the process is
     genuinely running on a live core): must NOT reclaim — this is the
     false-positive that double-ran pids in the old stale-heartbeat
     reaper. */
  cpu_heartbeat_ms[c3] = now_ms;
  EXPECT_EQ(lostwake_stale_claim_reclaimable_at(k, now_ms), 0);
  cpu_heartbeat_ms[c3] = stale_hb;

  /* Case 3: a busy table — another slot is READY: must NOT reclaim. */
  process_get_pcb(6)->state = PROC_STATE_READY;
  EXPECT_EQ(lostwake_stale_claim_reclaimable_at(k, now_ms), 0);
  process_get_pcb(6)->state = PROC_STATE_THREAD_DONE;

  /* Case 4: another slot is RUNNING with a LIVE claimer (a live core is
     executing it): must NOT reclaim — a requeue of k could double-run. */
  process_get_pcb(6)->state = PROC_STATE_RUNNING;
  cpu_current_pids[4] = 6;
  cpu_heartbeat_ms[4] = now_ms;
  EXPECT_EQ(lostwake_stale_claim_reclaimable_at(k, now_ms), 0);
  cpu_current_pids[4] = -1;
  process_get_pcb(6)->state = PROC_STATE_THREAD_DONE;

  /* Case 5: RUNNING with NO claimer: the existing no-claimer reaper path
     owns this; the stale path must not claim it. */
  cpu_current_pids[c3] = -1;
  EXPECT_EQ(lostwake_stale_claim_reclaimable_at(k, now_ms), 0);
  cpu_current_pids[c3] = k;

  /* Case 6: not RUNNING: never reclaimable via the stale path. */
  process_get_pcb(k)->state = PROC_STATE_READY;
  EXPECT_EQ(lostwake_stale_claim_reclaimable_at(k, now_ms), 0);
  process_get_pcb(k)->state = PROC_STATE_RUNNING;
  EXPECT_EQ(lostwake_stale_claim_reclaimable_at(k, now_ms), 1); /* drained again */

  spinlock_release_irqrestore(&proc_lock, f);

  /* Restore the snapshot. */
  process_get_pcb(k)->teardown_done = saved_td;
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    if (q)
      q->state = saved_state[i];
  }
  for (int c = 0; c < MAX_CPUS; c++) {
    cpu_current_pids[c] = saved_claims[c];
    cpu_heartbeat_ms[c] = saved_hb[c];
  }
}

/* GB-057 (Coordinator, 2026-10-26): the wave-end predicate must not count a
 * RUNNING slot that only a HALTED CPU claims as live work.  Measured on the
 * intel T3 tier: two CPUs printed `resume call RETURNED (must never happen)`,
 * called cpu_halt_record() and stopped, still claiming pids 15 and 20; those two
 * slots then kept `any_alive` true for the rest of the run while six cores idled
 * in safe_wfi, so the tier never reached `System halt`.
 *
 * The rule is deliberately narrow and keys on the POSITIVE halt record, not on a
 * timeout: a slot with any live claimer, or with no claimer at all, is live work
 * exactly as before (the no-claimer case belongs to the LOSTWAKE reaper). */
static void test_halted_claimer_is_not_live_work(void) {
  tests_run++;
  uart_puts("  Running test_halted_claimer_is_not_live_work...\n");
  extern volatile uint8_t cpu_halted[];
  const int k = 7;
  static int saved_state[MAX_PROCESSES];
  int saved_claims[MAX_CPUS];
  uint8_t saved_halted[MAX_CPUS];
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    saved_state[i] = q ? q->state : PROC_STATE_FREE;
  }
  for (int c = 0; c < MAX_CPUS; c++) {
    saved_claims[c] = cpu_current_pids[c];
    saved_halted[c] = cpu_halted[c];
    cpu_current_pids[c] = -1;
    cpu_halted[c] = 0;
  }
  process_get_pcb(k)->state = PROC_STATE_RUNNING;

  /* Case 1: no claimer -- not this function's case (the reaper owns it). */
  EXPECT_EQ(slot_claimed_only_by_halted_cpus(k), 0);

  /* Case 2: one claimer, alive: genuine live work. */
  cpu_current_pids[3] = k;
  EXPECT_EQ(slot_claimed_only_by_halted_cpus(k), 0);

  /* Case 3: that claimer recorded its halt: dead by construction. */
  cpu_halted[3] = 1;
  EXPECT_EQ(slot_claimed_only_by_halted_cpus(k), 1);

  /* Case 4: a second, LIVE claimer appears: live work again (the halt of one
     CPU must not let the wave end under a CPU that is still running the slot). */
  cpu_current_pids[5] = k;
  EXPECT_EQ(slot_claimed_only_by_halted_cpus(k), 0);

  /* Case 5: both claimers halted: dead. */
  cpu_halted[5] = 1;
  EXPECT_EQ(slot_claimed_only_by_halted_cpus(k), 1);

  /* Case 6: bounds. */
  EXPECT_EQ(slot_claimed_only_by_halted_cpus(-1), 0);
  EXPECT_EQ(slot_claimed_only_by_halted_cpus(MAX_PROCESSES), 0);

  /* Restore. */
  for (int i = 0; i < MAX_PROCESSES; i++) {
    struct process *q = process_get_pcb(i);
    if (q)
      q->state = saved_state[i];
  }
  for (int c = 0; c < MAX_CPUS; c++) {
    cpu_current_pids[c] = saved_claims[c];
    cpu_halted[c] = saved_halted[c];
  }
}

/* w5 (ii): a fault-killed child must NEVER report status 0.  The trap
 * fault paths (EC=0x00/0x3C/generic) used to call process_exit(tf), which
 * reaped the stale x0 left in the frame -- a crash could false-pass as
 * rc=0 (w4-clang t23).  They now route through process_fault_set_status,
 * which stamps PROCESS_STATUS_SIGNAL|signo, and group_teardown maps that
 * marker to the waitpid SIGNAL byte (always non-zero). */
static void test_fault_kill_status_nonzero(void) {
  tests_run++;
  uart_puts("  Running test_fault_kill_status_nonzero...\n");

  /* 1) The encoder: even with a stale x0 == 0 in the frame (the exact
     t23 shape: the tool faulted at entry, x0 was 0), the stamped code
     carries the marker and turns into a non-zero signal-shaped status
     through group_teardown's mapping (process.c group_teardown). */
  struct trap_frame tf;
  tf.regs[0] = 0; /* stale "success" */
  process_fault_set_status(&tf, 11);
  uint64_t code = tf.regs[0];
  EXPECT_EQ((int)(code & PROCESS_STATUS_SIGNAL) != 0, 1);
  /* group_teardown (:552): marker set -> waitpid status = (code & 0x7f) */
  uint32_t st = ((int)(code & PROCESS_STATUS_SIGNAL))
                  ? (uint32_t)((int)code & 0x7f)
                  : ((uint32_t)((int)code & 0xff) << 8);
  EXPECT_EQ((int)st != 0, 1);
  EXPECT_EQ((int)st, 11); /* SIGSEGV */

  /* every signal number the fault paths use must encode non-zero */
  {
    struct trap_frame tf2;
    tf2.regs[0] = 0;
    process_fault_set_status(&tf2, 4);
    EXPECT_EQ((int)((tf2.regs[0] & PROCESS_STATUS_SIGNAL) != 0), 1); /* SIGILL */
  }

  /* 2) End-to-end: the default-disposition kill path (what the trap
     handler's process_fault_exit invokes) lands a non-zero signal-shaped
     status on the dead group, exactly what waitpid() reports. */
  int pid = process_create();
  struct process *p = process_group(process_get_pcb(pid));
  p->sig_handler[HO_SIGSEGV] = HO_SIG_DFL;
  EXPECT_EQ(process_signal(pid, HO_SIGSEGV), 0);
  EXPECT_EQ(p->state, PROC_STATE_EXITED);
  EXPECT_EQ(p->exit_status != 0, 1);
  EXPECT_EQ(p->exit_status, HO_SIGSEGV);
  process_free(pid);
}

/* SEC-OBS-A (security-plan.md observation A): pid doubles as an index into
 * fixed kernel pools (spawn_args_pool, spawn_ex_pool, select_wait, ...).
 * The invariant that makes this safe: pid is a dense slot index — every
 * proc_table slot has a pcb whose pid equals the slot number, and no
 * lookup succeeds outside [0, MAX_PROCESSES). */
static void test_sched_rq_layout_and_ranks(void) {
  tests_run++;
  uart_puts("  Running test_sched_rq_layout_and_ranks...\n");

  EXPECT_EQ((int)sizeof(struct sched_rq), 64);
  EXPECT_EQ((int)(((uintptr_t)&rq[0]) & 63), 0);
  if (MAX_CPUS > 1)
    EXPECT_EQ((int)(((uintptr_t)&rq[1]) & 63), 0);

  EXPECT_EQ((LOCK_RANK_PROC < LOCK_RANK_RQ), 1);
  EXPECT_EQ((LOCK_RANK_RQ < LOCK_RANK_FS), 1);
  EXPECT_EQ(LOCK_RANK_RQ, 15);

  for (int i = 0; i < MAX_CPUS; i++) {
    EXPECT_EQ(lock_rank(&rq[i].lock), LOCK_RANK_RQ);
    EXPECT_EQ(lock_class(&rq[i].lock), LOCK_CLASS_IRQ);
  }

  /* Verify proc_lock -> rq[0].lock nesting produces zero lock-order violations. */
  int viol_before = lockdbg_violations();
  uint64_t pf = spinlock_acquire_irqsave(&proc_lock);
  uint64_t rf = spinlock_acquire_irqsave(&rq[0].lock);
  spinlock_release_irqrestore(&rq[0].lock, rf);
  spinlock_release_irqrestore(&proc_lock, pf);
  EXPECT_EQ(lockdbg_violations(), viol_before);
}

static void test_sched_enqueue_and_priority_order(void) {
  tests_run++;
  uart_puts("  Running test_sched_enqueue_and_priority_order...\n");

  int pid_low = process_create();
  int pid_mid = process_create();
  int pid_hi = process_create();
  EXPECT_EQ((pid_low > 0 && pid_mid > 0 && pid_hi > 0), 1);

  struct process *p_low = process_get_pcb(pid_low);
  struct process *p_mid = process_get_pcb(pid_mid);
  struct process *p_hi = process_get_pcb(pid_hi);

  /* Test clamping + nice->prio mapping */
  sched_set_nice(p_low, 50);
  EXPECT_EQ((int)p_low->nice, 19);
  EXPECT_EQ((int)p_low->sched_prio, 7);

  sched_set_nice(p_mid, 0);
  EXPECT_EQ((int)p_mid->nice, 0);
  EXPECT_EQ((int)p_mid->sched_prio, 4);

  sched_set_nice(p_hi, -50);
  EXPECT_EQ((int)p_hi->nice, -20);
  EXPECT_EQ((int)p_hi->sched_prio, 0);

  EXPECT_EQ(sched_set_affinity(p_low, 1ULL), 0);
  EXPECT_EQ(sched_set_affinity(p_mid, 1ULL), 0);
  EXPECT_EQ(sched_set_affinity(p_hi, 1ULL), 0);

  /* Prepare as runnable user slots (avoid [NOAS] filter) */
  p_low->is_kernel_process = 1;
  p_mid->is_kernel_process = 1;
  p_hi->is_kernel_process = 1;

  p_low->state = PROC_STATE_READY;
  p_mid->state = PROC_STATE_READY;
  p_hi->state = PROC_STATE_READY;

  /* Enqueue lowest priority first, highest last */
  sched_enqueue_ready(p_low);
  sched_enqueue_ready(p_mid);
  sched_enqueue_ready(p_hi);

  EXPECT_EQ((int)p_low->rq_cpu, 0);
  EXPECT_EQ((int)p_mid->rq_cpu, 0);
  EXPECT_EQ((int)p_hi->rq_cpu, 0);
  EXPECT_EQ((rq[0].nr_running >= 3), 1);

  /* Picks must come out in strict highest-priority order: hi -> mid -> low */
  EXPECT_EQ(sched_pick_next(0, -1), pid_hi);
  EXPECT_EQ(sched_pick_next(0, -1), pid_mid);
  EXPECT_EQ(sched_pick_next(0, -1), pid_low);
  EXPECT_EQ((int)p_hi->rq_cpu, -1);
  EXPECT_EQ(p_hi->state, PROC_STATE_RUNNING);

  set_current_process_pid(0, -1);
  process_free(pid_low);
  process_free(pid_mid);
  process_free(pid_hi);
}

static void test_sched_nice_rebucket_and_aging(void) {
  tests_run++;
  uart_puts("  Running test_sched_nice_rebucket_and_aging...\n");

  int pid_a = process_create();
  int pid_b = process_create();
  EXPECT_EQ((pid_a > 0 && pid_b > 0), 1);

  struct process *pa = process_get_pcb(pid_a);
  struct process *pb = process_get_pcb(pid_b);
  pa->is_kernel_process = 1;
  pb->is_kernel_process = 1;
  EXPECT_EQ(sched_set_affinity(pa, 1ULL), 0);
  EXPECT_EQ(sched_set_affinity(pb, 1ULL), 0);

  /* Queue pa at nice +19 (prio 7), then raise priority while queued */
  sched_set_nice(pa, 19);
  pa->state = PROC_STATE_READY;
  sched_enqueue_ready(pa);
  EXPECT_EQ((int)pa->rq_cpu, 0);
  EXPECT_EQ(((rq[0].non_empty_mask & (1u << 7)) != 0), 1);

  sched_set_nice(pa, -15);
  EXPECT_EQ((int)pa->sched_prio, 1);
  EXPECT_EQ((int)pa->rq_cpu, 0);
  EXPECT_EQ(((rq[0].non_empty_mask & (1u << 1)) != 0), 1);
  EXPECT_EQ(((rq[0].non_empty_mask & (1u << 7)) == 0), 1);

  /* Dequeue pa, reset for aging test: pa=nice +19 (prio 7), pb=nice -20 (prio 0) */
  sched_dequeue(pa);
  EXPECT_EQ((int)pa->rq_cpu, -1);

  sched_set_nice(pa, 19);
  sched_set_nice(pb, -20);
  pa->state = PROC_STATE_READY;
  sched_enqueue_ready(pa);

  /* Advance pick_epoch by SCHED_AGING_THRESHOLD - 1 while pa sits in bucket 7;
   * pb (prio 0) must win each of those picks, then the next pick reaches
   * SCHED_AGING_THRESHOLD and promotes pa ahead of pb. */
  for (int i = 0; i < SCHED_AGING_THRESHOLD - 1; i++) {
    pb->state = PROC_STATE_READY;
    sched_enqueue_ready(pb);
    int p = sched_pick_next(0, -1);
    EXPECT_EQ(p, pid_b);
  }

  /* Now enqueue pb one more time; aged pa must win to prevent starvation */
  pb->state = PROC_STATE_READY;
  sched_enqueue_ready(pb);
  int winner = sched_pick_next(0, -1);
  EXPECT_EQ(winner, pid_a);

  /* Drain pb */
  EXPECT_EQ(sched_pick_next(0, -1), pid_b);

  set_current_process_pid(0, -1);
  process_free(pid_a);
  process_free(pid_b);
}

static void test_sched_affinity_validation_and_steal(void) {
  tests_run++;
  uart_puts("  Running test_sched_affinity_validation_and_steal...\n");

  int pid1 = process_create();
  int pid2 = process_create();
  int pid3 = process_create();
  EXPECT_EQ((pid1 > 0 && pid2 > 0 && pid3 > 0), 1);

  struct process *p1 = process_get_pcb(pid1);
  struct process *p2 = process_get_pcb(pid2);
  struct process *p3 = process_get_pcb(pid3);
  p1->is_kernel_process = 1;
  p2->is_kernel_process = 1;
  p3->is_kernel_process = 1;

  /* Default affinity is ~0ULL */
  EXPECT_EQ((p1->cpu_affinity == ~0ULL), 1);
  EXPECT_EQ((int)p1->nice, 0);
  EXPECT_EQ((int)p1->sched_prio, 4);

  /* Reject zero mask and off-line CPU masks with -EINVAL */
  EXPECT_EQ(sched_set_affinity(p1, 0ULL), -EINVAL);
  uint64_t bad_mask = (MAX_CPUS < 64) ? (1ULL << 63) : 0ULL;
  if (bad_mask && !(sched_online_mask() & bad_mask))
    EXPECT_EQ(sched_set_affinity(p1, bad_mask), -EINVAL);
  EXPECT_EQ((p1->cpu_affinity == ~0ULL), 1);

  /* Simulate tasks queued on rq[1] (p1 at head, p2 middle/allowed on CPU0,
   * p3 at tail pinned ONLY to CPU1) and verify CPU0 steals p2 from tail-side
   * without violating affinity or lock ordering. */
  if (MAX_CPUS >= 2) {
    uint64_t rf = spinlock_acquire_irqsave(&rq[1].lock);
    uint8_t b = 4;
    p1->state = PROC_STATE_READY;
    p2->state = PROC_STATE_READY;
    p3->state = PROC_STATE_READY;
    p1->cpu_affinity = ~0ULL;
    p2->cpu_affinity = ~0ULL;
    p3->cpu_affinity = (1ULL << 1);

    struct process *arr[3] = { p1, p2, p3 };
    for (int idx = 0; idx < 3; idx++) {
      struct process *q = arr[idx];
      q->sched_prio = b;
      q->rq_cpu = 1;
      q->rq_prev = rq[1].tail[b];
      q->rq_next = -1;
      if (rq[1].tail[b] >= 0)
        process_get_pcb(rq[1].tail[b])->rq_next = (int16_t)q->pid;
      else
        rq[1].head[b] = (int16_t)q->pid;
      rq[1].tail[b] = (int16_t)q->pid;
      rq[1].non_empty_mask |= (uint8_t)(1u << b);
      rq[1].nr_running++;
      __atomic_add_fetch(&sched_total_ready, 1u, __ATOMIC_RELEASE);
    }
    spinlock_release_irqrestore(&rq[1].lock, rf);

    /* Ensure rq[0] is empty, then steal from rq[1] */
    int stolen = sched_pick_next(0, -1);
    EXPECT_EQ(stolen, pid2);
    EXPECT_EQ((int)p2->rq_cpu, -1);
    EXPECT_EQ(p2->state, PROC_STATE_RUNNING);
    EXPECT_EQ((int)p1->rq_cpu, 1);
    EXPECT_EQ((int)p3->rq_cpu, 1);

    sched_dequeue(p1);
    sched_dequeue(p3);
    EXPECT_EQ((int)p1->rq_cpu, -1);
    EXPECT_EQ((int)p3->rq_cpu, -1);
  }

  set_current_process_pid(0, -1);
  process_free(pid1);
  process_free(pid2);
  process_free(pid3);
}

static void test_sched_thread_inheritance(void) {
  tests_run++;
  uart_puts("  Running test_sched_thread_inheritance...\n");

  int pid = process_create();
  EXPECT_EQ((pid > 0), 1);
  struct process *p = process_get_pcb(pid);
  process_set_entry(pid, USER_VIRT_BASE, USER_VIRT_STACK);

  sched_set_nice(p, -10);
  EXPECT_EQ(sched_set_affinity(p, 1ULL), 0);

  int tid = process_thread_create(p, USER_VIRT_BASE + 0x1000, 0x42,
                                  USER_VIRT_STACK, 0);
  EXPECT_EQ((tid > 0), 1);
  struct process *t = process_get_pcb(tid);
  EXPECT_EQ((int)t->nice, -10);
  EXPECT_EQ((int)t->sched_prio, (int)sched_nice_to_prio(-10));
  EXPECT_EQ((t->cpu_affinity == 1ULL), 1);
  EXPECT_EQ((t->rq_cpu >= 0), 1);

  /* Cleanly remove from runqueue before freeing parent/thread */
  sched_dequeue(t);
  EXPECT_EQ((int)t->rq_cpu, -1);
  process_free(tid);
  process_free(pid);
}

static void test_pid_slot_invariant(void) {
  tests_run++;
  uart_puts("  Running test_pid_slot_invariant...\n");

  for (int pid = 0; pid < MAX_PROCESSES; pid++) {
    struct process *pcb = process_get_pcb(pid);
    EXPECT_EQ((pcb != 0), 1);
    if (pcb) EXPECT_EQ(pcb->pid, pid);
  }
  EXPECT_EQ((process_get_pcb(-1) == 0), 1);
  EXPECT_EQ((process_get_pcb(MAX_PROCESSES) == 0), 1);
}

/* Regression test for outgoing-task claim window in schedule() and
 * scheduler/boot stack frame window in badvec_frame_window():
 * 1) When a blocking task is concurrently woken to PROC_STATE_READY while
 *    CPU 0 is still finishing its outgoing switch, CPU 0 must retain
 *    cpu_current_pids[0] == pid until after enqueueing, blocking any
 *    remote CPU from double-picking it mid-transition.
 * 2) On x86_64, badvec_frame_window() must accept CPU 0's boot/scheduler
 *    stack slice [kernel_stack, kernel_stack + KERNEL_TRAP_RESERVE_BYTES)
 *    above RSP0. */
static void test_sched_outgoing_claim_held_until_enqueued(void) {
  extern uint64_t sched_finish_outgoing(struct process *cur, uint32_t cpu,
                                        int was_running);
  tests_run++;
  uart_puts("  Running test_sched_outgoing_claim_held_until_enqueued...\n");

  int pid = process_create();
  EXPECT_EQ((pid > 0), 1);
  struct process *p = process_get_pcb(pid);
  p->is_kernel_process = 1;
  p->cpu_affinity = ~0ULL;

  /* Case A: concurrent waker flipped state to READY without enqueueing yet. */
  p->state = PROC_STATE_READY;
  p->rq_cpu = -1;
  set_current_process_pid(0, pid);
  if (MAX_CPUS >= 2)
    EXPECT_EQ(sched_pick_next(1, -1), -1);

  EXPECT_EQ((int)sched_finish_outgoing(p, 0, 0), 0);
  EXPECT_EQ(cpu_current_pids[0], -1);
  EXPECT_EQ(p->state, PROC_STATE_READY);
  EXPECT_EQ((p->rq_cpu >= 0), 1);
  uint32_t qcpu = (uint32_t)p->rq_cpu;
  EXPECT_EQ(sched_pick_next(qcpu, -1), pid);
  if (MAX_CPUS >= 2)
    EXPECT_EQ(sched_pick_next((qcpu + 1) % MAX_CPUS, -1), -1);
  set_current_process_pid(qcpu, -1);

  /* Case B: concurrent proc_mark_ready() already enqueued p while CPU 0
   * still owned it; remote pick must wait until sched_finish_outgoing drops
   * the claim. */
  p->state = PROC_STATE_BLOCKED;
  p->rq_cpu = -1;
  set_current_process_pid(0, pid);
  proc_mark_ready(p);
  EXPECT_EQ((p->rq_cpu >= 0), 1);
  if (MAX_CPUS >= 2)
    EXPECT_EQ(sched_pick_next(1, -1), -1);

  EXPECT_EQ((int)sched_finish_outgoing(p, 0, 0), 0);
  EXPECT_EQ(cpu_current_pids[0], -1);
  qcpu = (uint32_t)p->rq_cpu;
  EXPECT_EQ(sched_pick_next(qcpu, -1), pid);
  set_current_process_pid(qcpu, -1);

  /* Case C: warm wakeup keeps cache-hot last_cpu when lc_nr <= 1, while fresh
   * tasks (last_cpu == -1) spread to idle CPUs and rotate when all CPUs are busy. */
  {
    int busy_pid = process_create();
    EXPECT_EQ((busy_pid > 0), 1);
    set_current_process_pid(0, busy_pid);
    p->last_cpu = 0;
    p->state = PROC_STATE_READY;
    p->rq_cpu = -1;
    sched_enqueue_ready(p);
    EXPECT_EQ((int)p->rq_cpu, 0);
    EXPECT_EQ(sched_pick_next(0, -1), pid);
    set_current_process_pid(0, -1);

    uint64_t om = sched_online_mask();
    if ((om & ~1ULL) != 0) {
      /* Fresh task spreads away from busy CPU 0 onto an idle online CPU. */
      set_current_process_pid(0, busy_pid);
      p->last_cpu = -1;
      p->state = PROC_STATE_READY;
      p->rq_cpu = -1;
      sched_enqueue_ready(p);
      EXPECT_EQ((p->rq_cpu > 0), 1);
      EXPECT_EQ((p->rq_cpu < MAX_CPUS), 1);
      qcpu = (uint32_t)p->rq_cpu;
      EXPECT_EQ(sched_pick_next(qcpu, -1), pid);
      set_current_process_pid(qcpu, -1);

      /* All online CPUs busy with nr_running == 0: adjacent fresh PIDs rotate. */
      int pid1 = process_create();
      int pid2 = process_create();
      EXPECT_EQ((pid1 > 0 && pid2 > 0), 1);
      struct process *p1 = process_get_pcb(pid1);
      struct process *p2 = process_get_pcb(pid2);
      p1->is_kernel_process = 1;
      p1->cpu_affinity = ~0ULL;
      p2->is_kernel_process = 1;
      p2->cpu_affinity = ~0ULL;

      for (uint32_t c = 0; c < MAX_CPUS; c++) {
        if (om & (1ULL << c))
          set_current_process_pid(c, busy_pid);
      }
      p1->last_cpu = -1;
      p1->state = PROC_STATE_READY;
      p1->rq_cpu = -1;
      sched_enqueue_ready(p1);
      int c1 = p1->rq_cpu;
      EXPECT_EQ((c1 >= 0 && c1 < MAX_CPUS), 1);
      EXPECT_EQ(sched_pick_next((uint32_t)c1, -1), pid1);
      set_current_process_pid((uint32_t)c1, busy_pid);

      p2->last_cpu = -1;
      p2->state = PROC_STATE_READY;
      p2->rq_cpu = -1;
      sched_enqueue_ready(p2);
      int c2 = p2->rq_cpu;
      EXPECT_EQ((c2 >= 0 && c2 < MAX_CPUS), 1);
      EXPECT_EQ((c2 != c1), 1);
      EXPECT_EQ(sched_pick_next((uint32_t)c2, -1), pid2);

      for (uint32_t c = 0; c < MAX_CPUS; c++) {
        if (om & (1ULL << c))
          set_current_process_pid(c, -1);
      }
      process_free(pid1);
      process_free(pid2);
    }
    set_current_process_pid(0, -1);
    process_free(busy_pid);
  }
  process_free(pid);

#ifdef __x86_64__
  extern int badvec_frame_window(uint64_t p);
  uint64_t ks0 = cpu_locals[0].kernel_stack;
  if (ks0 != 0) {
    EXPECT_EQ(badvec_frame_window(ks0 + 0x170ULL), 1);
    EXPECT_EQ(badvec_frame_window(ks0 + KERNEL_TRAP_RESERVE_BYTES), 0);
  }
#endif
}

static int pt_streq(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *b) {
    if (*a != *b) return 0;
    a++;
    b++;
  }
  return *a == *b;
}

static const struct sys_proc_stat *pt_find_proc(const struct sys_stat *st,
                                                int pid) {
  for (uint32_t i = 0; i < st->proc_count; i++) {
    if (st->procs[i].pid == pid)
      return &st->procs[i];
  }
  return 0;
}

static struct sys_stat *pt_alloc_sysstat(uint64_t *phys_out, int *npages_out) {
  int np = (int)((sizeof(struct sys_stat) + FRAME_SIZE - 1) / FRAME_SIZE);
  uint64_t ph = frame_alloc_contig(np);
  if (phys_out) *phys_out = ph;
  if (npages_out) *npages_out = np;
  return ph ? (struct sys_stat *)phys_to_virt(ph) : 0;
}

static void pt_free_sysstat(uint64_t phys, int npages) {
  if (!phys) return;
  for (int i = 0; i < npages; i++)
    frame_free(phys + (uint64_t)i * FRAME_SIZE);
}

static void test_sysstat_abi_and_memory(void) {
  tests_run++;
  uart_puts("  Running test_sysstat_abi_and_memory...\n");

  EXPECT_EQ((int)sizeof(struct sys_proc_stat), 336);
  EXPECT_EQ((int)sizeof(struct sys_stat), 43160);

  uint64_t sph = 0;
  int snp = 0;
  struct sys_stat *st = pt_alloc_sysstat(&sph, &snp);
  EXPECT_EQ((st != 0), 1);
  if (!st) return;

  EXPECT_EQ(process_get_sysstat(st), 0);
  EXPECT_EQ((int)st->version, (int)SYSSTAT_VERSION);
  /* num_cpus is the count of CPUs actually seen: the ARM unit-test harness
     deliberately runs before smp_init, so it is 1 there and >=4 on x64. */
  EXPECT_EQ((int)st->num_cpus, process_get_num_cpus());
  EXPECT_EQ((st->mem_total_bytes > 0), 1);
  EXPECT_EQ((st->mem_used_bytes + st->mem_free_bytes == st->mem_total_bytes), 1);

  int pid = process_create_v2();
  EXPECT_EQ((pid > 0), 1);
  struct process *p = process_get_pcb(pid);
  EXPECT_EQ((p != 0 && p->as != 0), 1);
  p->state = PROC_STATE_READY;
  p->cwd[0] = '/';
  p->cwd[1] = 'h';
  p->cwd[2] = 'o';
  p->cwd[3] = 'm';
  p->cwd[4] = 'e';
  p->cwd[5] = '\0';
  extern void set_exe_path(struct process *p, const char *path);
  set_exe_path(p, "./../usr//bin/../SYSMON.BIN");
  EXPECT_EQ(pt_streq(p->exe_path, "/usr/SYSMON.BIN"), 1);

  /* Baseline RSS of empty AS_V2. */
  EXPECT_EQ(process_get_sysstat(st), 0);
  const struct sys_proc_stat *e0 = pt_find_proc(st, pid);
  EXPECT_EQ((e0 != 0), 1);
  EXPECT_EQ(pt_streq(e0->exe_path, "/usr/SYSMON.BIN"), 1);
  uint64_t rss0 = e0 ? e0->mem_bytes : 0;

  /* Map 16 private pages (64 KiB) in HEAP and verify RSS increases by >= 64 KiB. */
  EXPECT_EQ(vm_region_insert(p->as, USER_HEAP_BASE_V2, 16ULL * FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_HEAP,
                             VM_MAP_PRIVATE, 0, 0), 0);
  for (int i = 0; i < 16; i++) {
    uint64_t fr = frame_alloc_zeroed();
    EXPECT_EQ((fr != 0), 1);
    EXPECT_EQ(vm_map_page(p->as, USER_HEAP_BASE_V2 + (uint64_t)i * FRAME_SIZE,
                          fr, VM_PROT_READ | VM_PROT_WRITE, VMK_HEAP), 0);
  }
  EXPECT_EQ(process_get_sysstat(st), 0);
  const struct sys_proc_stat *e1 = pt_find_proc(st, pid);
  EXPECT_EQ((e1 != 0), 1);
  uint64_t rss1 = e1 ? e1->mem_bytes : 0;
  EXPECT_EQ((rss1 >= rss0 + 16ULL * FRAME_SIZE), 1);

  /* Mapping a static VMK_FB region must NOT inflate process RAM RSS by USER_FB_SIZE. */
  EXPECT_EQ(vm_region_insert(p->as, USER_FB_BASE_V2, 1024ULL * FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_FB,
                             VM_MAP_SHARED, 0, 0), 0);
  for (int i = 0; i < 1024; i++) {
    EXPECT_EQ(vm_map_page(p->as, USER_FB_BASE_V2 + (uint64_t)i * FRAME_SIZE,
                          0x40000000ULL + (uint64_t)i * FRAME_SIZE,
                          VM_PROT_READ | VM_PROT_WRITE, VMK_FB), 0);
  }
  EXPECT_EQ(process_get_sysstat(st), 0);
  const struct sys_proc_stat *e2 = pt_find_proc(st, pid);
  EXPECT_EQ((e2 != 0), 1);
  uint64_t rss2 = e2 ? e2->mem_bytes : 0;
  /* Table frames may add at most a few pages; static 4 MiB FB is excluded. */
  EXPECT_EQ((rss2 < rss1 + 32ULL * FRAME_SIZE), 1);

  /* Slot reuse must clear stale exe_path. */
  process_free(pid);
  int pid2 = process_create_v2();
  EXPECT_EQ((pid2 > 0), 1);
  struct process *p2 = process_get_pcb(pid2);
  EXPECT_EQ((p2 != 0 && p2->exe_path[0] == '\0'), 1);
  process_free(pid2);

  pt_free_sysstat(sph, snp);
}

static void test_sysstat_cpu_window_math(void) {
  tests_run++;
  uart_puts("  Running test_sysstat_cpu_window_math...\n");

  uint64_t sph = 0;
  int snp = 0;
  struct sys_stat *st = pt_alloc_sysstat(&sph, &snp);
  EXPECT_EQ((st != 0), 1);
  if (!st) return;

  int p1 = process_create_v2();
  int p2 = process_create_v2();
  EXPECT_EQ((p1 > 0 && p2 > 0), 1);
  struct process *pcb1 = process_get_pcb(p1);
  struct process *pcb2 = process_get_pcb(p2);
  pcb1->state = PROC_STATE_READY;
  pcb2->state = PROC_STATE_READY;

  /* Add a secondary thread to group p1 to test 2-core parallel 200% accounting. */
  int t1 = process_create();
  EXPECT_EQ((t1 > 0), 1);
  struct process *tcb1 = process_get_pcb(t1);
  tcb1->is_thread = 1;
  tcb1->tgid = p1;
  tcb1->state = PROC_STATE_READY;
  pcb1->live_threads = 2;

  /* Start clean at t = 1,000,000 us. */
  int sys_ncpu = process_get_num_cpus();
  sched_acct_test_reset(1000000ULL);
  EXPECT_EQ(process_get_sysstat(st), 0);
  EXPECT_EQ((int)st->cpu_window_valid, 0);
  EXPECT_EQ((int)st->sample_seq, 0);
  const struct sys_proc_stat *ep1 = 0;
  const struct sys_proc_stat *ep2 = 0;

  if (sys_ncpu >= 2) {
  /* Window 1 [1.0s, 2.0s]: cpu0 runs p1 for 500ms, cpu1 runs p2 for 250ms. */
  sched_acct_test_switch_in(0, p1, p1, 1000000ULL);
  sched_acct_test_switch_out(0, 1500000ULL);
  sched_acct_test_switch_in(1, p2, p2, 1000000ULL);
  sched_acct_test_switch_out(1, 1250000ULL);
  sched_acct_test_rollover(2000000ULL);

  EXPECT_EQ(process_get_sysstat(st), 0);
  EXPECT_EQ((int)st->cpu_window_valid, 1);
  EXPECT_EQ((int)st->sample_seq, 1);
  EXPECT_EQ((int)st->cpu_pct_x10[0], 500);
  EXPECT_EQ((int)st->cpu_pct_x10[1], 250);
  EXPECT_EQ((int)st->cpu_pct_x10[2], 0);
  EXPECT_EQ((int)st->cpu_pct_x10[3], 0);
  EXPECT_EQ((int)st->total_cpu_pct_x10, 750);
  ep1 = pt_find_proc(st, p1);
  ep2 = pt_find_proc(st, p2);
  EXPECT_EQ((ep1 != 0 && ep2 != 0), 1);
  EXPECT_EQ((int)ep1->cpu_pct_x10, 500);
  EXPECT_EQ((int)ep1->thread_count, 2);
  EXPECT_EQ((int)ep2->cpu_pct_x10, 250);

  /* Window 2 [2.0s, 3.0s]: p1 + t1 run continuously across boundary on 2 cores -> 200%. */
  sched_acct_test_switch_in(0, p1, p1, 2000000ULL);
  sched_acct_test_switch_in(1, t1, p1, 2000000ULL);
  sched_acct_test_rollover(3000000ULL);

  EXPECT_EQ(process_get_sysstat(st), 0);
  EXPECT_EQ((int)st->sample_seq, 2);
  EXPECT_EQ((int)st->cpu_pct_x10[0], 1000);
  EXPECT_EQ((int)st->cpu_pct_x10[1], 1000);
  EXPECT_EQ((int)st->total_cpu_pct_x10, 2000);
  ep1 = pt_find_proc(st, p1);
  ep2 = pt_find_proc(st, p2);
  EXPECT_EQ((int)ep1->cpu_pct_x10, 2000);
  EXPECT_EQ((int)ep2->cpu_pct_x10, 0);

  /* Window 3 [3.0s, 4.0s]: both threads stop at 3.5s -> 50% each = 100% total, no bleed. */
  sched_acct_test_switch_out(0, 3500000ULL);
  sched_acct_test_switch_out(1, 3500000ULL);
  sched_acct_test_rollover(4000000ULL);

  EXPECT_EQ(process_get_sysstat(st), 0);
  EXPECT_EQ((int)st->sample_seq, 3);
  EXPECT_EQ((int)st->cpu_pct_x10[0], 500);
  EXPECT_EQ((int)st->cpu_pct_x10[1], 500);
  EXPECT_EQ((int)st->total_cpu_pct_x10, 1000);
  ep1 = pt_find_proc(st, p1);
  EXPECT_EQ((int)ep1->cpu_pct_x10, 1000);

  /* Window 4 [4.0s, 5.0s]: pure idle -> 0%. */
  sched_acct_test_rollover(5000000ULL);
  EXPECT_EQ(process_get_sysstat(st), 0);
  EXPECT_EQ((int)st->sample_seq, 4);
  EXPECT_EQ((int)st->total_cpu_pct_x10, 0);
  ep1 = pt_find_proc(st, p1);
  EXPECT_EQ((int)ep1->cpu_pct_x10, 0);

  /* Window 5 [5.0s, 6.0s]: 100%-busy process migrates mid-window across 2 cores
   * with both cores rounding down independently (400.4 + 599.4 tenths = 999.8).
   * Largest-remainder apportionment must yield total == sum == 1000 >= proc. */
  sched_acct_test_switch_in(0, p1, p1, 5000000ULL);
  sched_acct_test_switch_out(0, 5400400ULL);
  sched_acct_test_switch_in(1, p1, p1, 5400400ULL);
  sched_acct_test_switch_out(1, 5999800ULL);
  sched_acct_test_rollover(6000000ULL);
  EXPECT_EQ(process_get_sysstat(st), 0);
  EXPECT_EQ((int)st->sample_seq, 5);
  ep1 = pt_find_proc(st, p1);
  EXPECT_EQ((ep1 != 0), 1);
  EXPECT_EQ((int)ep1->cpu_pct_x10, 1000);
  EXPECT_EQ((int)st->total_cpu_pct_x10, 1000);
  EXPECT_EQ((int)(st->cpu_pct_x10[0] + st->cpu_pct_x10[1]), 1000);
  EXPECT_EQ((st->total_cpu_pct_x10 >= ep1->cpu_pct_x10), 1);
  } else {
    /* Single-CPU harness (ARM unit tests deliberately run before smp_init):
       one window on cpu0 exercises the same accounting path; the multi-core
       window math is covered on x64 and by SYSSTAT in the ARM wave. */
    sched_acct_test_switch_in(0, p1, p1, 1000000ULL);
    sched_acct_test_switch_out(0, 1500000ULL);
    sched_acct_test_rollover(2000000ULL);
    EXPECT_EQ(process_get_sysstat(st), 0);
    EXPECT_EQ((int)st->cpu_window_valid, 1);
    EXPECT_EQ((int)st->sample_seq, 1);
    EXPECT_EQ((int)st->cpu_pct_x10[0], 500);
    EXPECT_EQ((int)st->total_cpu_pct_x10, 500);
    ep1 = pt_find_proc(st, p1);
    ep2 = pt_find_proc(st, p2);
    EXPECT_EQ((ep1 != 0 && ep2 != 0), 1);
    EXPECT_EQ((int)ep1->cpu_pct_x10, 500);
    EXPECT_EQ((int)ep1->thread_count, 2);
    EXPECT_EQ((int)ep2->cpu_pct_x10, 0);
  }

  /* Window 6 [6.0s, 7.0s]: 4-core fractional drift (333.4 tenths x 4 = 1333.6
   * -> 1334; naive per-core rounding would lose 2 tenths at 1332). */
  if (st->num_cpus >= 4) {
    for (uint32_t c = 0; c < 4; c++) {
      sched_acct_test_switch_in(c, p1, p1, 6000000ULL);
      sched_acct_test_switch_out(c, 6333400ULL);
    }
    sched_acct_test_rollover(7000000ULL);
    EXPECT_EQ(process_get_sysstat(st), 0);
    EXPECT_EQ((int)st->sample_seq, 6);
    ep1 = pt_find_proc(st, p1);
    EXPECT_EQ((int)ep1->cpu_pct_x10, 1334);
    EXPECT_EQ((int)st->total_cpu_pct_x10, 1334);
    uint32_t csum = st->cpu_pct_x10[0] + st->cpu_pct_x10[1] +
                    st->cpu_pct_x10[2] + st->cpu_pct_x10[3];
    EXPECT_EQ((int)csum, 1334);
  }

  /* Verify basename stripping in ent->name while preserving full exe_path. */
  {
    const char *path = "/XHOBBY.BIN";
    int k = 0;
    for (; path[k]; k++) {
      pcb2->name[k] = path[k];
      pcb2->exe_path[k] = path[k];
    }
    pcb2->name[k] = '\0';
    pcb2->exe_path[k] = '\0';
    EXPECT_EQ(process_get_sysstat(st), 0);
    ep2 = pt_find_proc(st, p2);
    EXPECT_EQ((ep2 != 0), 1);
    EXPECT_EQ(pt_streq(ep2->name, "XHOBBY.BIN"), 1);
    EXPECT_EQ(pt_streq(ep2->exe_path, "/XHOBBY.BIN"), 1);
  }

  /* Reset accounting and clean up test PCBs. */
  sched_acct_test_reset(1ULL);
  tcb1->is_thread = 0;
  tcb1->tgid = t1;
  pcb1->live_threads = 1;
  process_free(t1);
  process_free(p1);
  process_free(p2);
  pt_free_sysstat(sph, snp);
}

static void test_kill_protection_and_cleanup(void) {
  tests_run++;
  uart_puts("  Running test_kill_protection_and_cleanup...\n");

  uint64_t sph = 0;
  int snp = 0;
  struct sys_stat *st = pt_alloc_sysstat(&sph, &snp);
  EXPECT_EQ((st != 0), 1);
  if (!st) return;

  /* Kernel thread cannot be killed via process_signal(). */
  int kpid = process_create();
  EXPECT_EQ((kpid > 0), 1);
  struct process *kp = process_get_pcb(kpid);
  kp->is_kernel_process = 1;
  kp->state = PROC_STATE_READY;
  process_set_kernel_name(kpid, "[ktest]");
  kp->exe_path[0] = '\0';
  EXPECT_EQ(process_signal(kpid, HO_SIGKILL), -EPERM);
  EXPECT_EQ(kp->state, PROC_STATE_READY);

  EXPECT_EQ(process_get_sysstat(st), 0);
  const struct sys_proc_stat *ke = pt_find_proc(st, kpid);
  EXPECT_EQ((ke != 0), 1);
  EXPECT_EQ((ke->flags & (SYSSTAT_PF_KERNEL | SYSSTAT_PF_PROTECTED)),
            (SYSSTAT_PF_KERNEL | SYSSTAT_PF_PROTECTED));
  EXPECT_EQ(pt_streq(ke->exe_path, "[kernel]"), 1);

  /* Protected init process cannot be killed externally via process_signal(). */
  int ipid = process_create_v2();
  EXPECT_EQ((ipid > 0), 1);
  struct process *ip = process_get_pcb(ipid);
  ip->state = PROC_STATE_READY;
  process_set_protected_init(ipid);
  EXPECT_EQ(process_signal(ipid, HO_SIGKILL), -EPERM);
  EXPECT_EQ(ip->state, PROC_STATE_READY);
  EXPECT_EQ(process_get_sysstat(st), 0);
  const struct sys_proc_stat *ie = pt_find_proc(st, ipid);
  EXPECT_EQ((ie != 0), 1);
  EXPECT_EQ((ie->flags & SYSSTAT_PF_PROTECTED) != 0, 1);
  EXPECT_EQ((ie->flags & SYSSTAT_PF_KERNEL) == 0, 1);
  process_set_protected_init(0);

  /* Normal user process is killed cleanly, wake/futex cleared, removed from sysstat. */
  int upid = process_create_v2();
  EXPECT_EQ((upid > 0), 1);
  struct process *up = process_get_pcb(upid);
  up->state = PROC_STATE_BLOCKED;
  up->wake_ms = 999999ULL;
  up->futex_uaddr = USER_HEAP_BASE_V2;
  EXPECT_EQ(process_signal(upid, HO_SIGKILL), 0);
  EXPECT_EQ(up->state, PROC_STATE_EXITED);
  EXPECT_EQ(up->exit_status, HO_SIGKILL);
  EXPECT_EQ((int)up->wake_ms, 0);
  EXPECT_EQ((int)up->futex_uaddr, 0);
  EXPECT_EQ(process_get_sysstat(st), 0);
  EXPECT_EQ((pt_find_proc(st, upid) == 0), 1);

  kp->is_kernel_process = 0;
  process_free(kpid);
  process_free(ipid);
  process_free(upid);
  pt_free_sysstat(sph, snp);
}

static void test_c2_high_process_scale(void) {
  tests_run++;
  uart_puts("  Running test_c2_high_process_scale...\n");

  /* Verify high-slot PCB access across the full raised MAX_PROCESSES table. */
  struct process *last = process_get_pcb(MAX_PROCESSES - 1);
  ASSERT(last != 0);
  EXPECT_EQ(last->pid, MAX_PROCESSES - 1);
  EXPECT_EQ((last->open_fds != 0), 1);
  EXPECT_EQ((process_get_pcb(MAX_PROCESSES) == 0), 1);

#ifdef __x86_64__
  EXPECT_EQ((MAX_PROCESSES >= 2048), 1);
  enum { C2_SCALE_N = 900 };
#else
  enum { C2_SCALE_N = 80 };
#endif

  int free0 = process_free_slots();
  int lid = process_create();
  ASSERT(lid > 0);
  struct process *leader = process_get_pcb(lid);
  ASSERT(leader != 0);

  static int tids[1024];
  int created = 0;
  for (int i = 0; i < C2_SCALE_N; i++) {
    int tid = process_thread_create(leader, USER_VIRT_BASE + 0x100, (uint64_t)i,
                                    USER_VIRT_STACK, 0);
    if (tid < 0) break;
    tids[created++] = tid;
    struct process *tp = process_get_pcb(tid);
    ASSERT(tp != 0);
    EXPECT_EQ(tp->tgid, lid);
    EXPECT_EQ(tp->is_thread, 1);
  }
  EXPECT_EQ(created, C2_SCALE_N);
  EXPECT_EQ(leader->live_threads, 1 + created);

  /* Verify pid_mask handles PIDs > 512 cleanly on x86_64. */
  struct pid_mask pm;
  pid_mask_zero(&pm);
  for (int i = 0; i < created; i++) pid_mask_set(&pm, tids[i]);
  for (int i = 0; i < created; i++)
    EXPECT_EQ(pid_mask_test(&pm, tids[i]), 1);

  for (int i = 0; i < created; i++) {
    struct process *tp = process_get_pcb(tids[i]);
    if (tp) tp->state = PROC_STATE_THREAD_DONE;
    process_free(tids[i]);
  }
  leader->live_threads = 0;
  process_free(lid);
  EXPECT_EQ(process_free_slots(), free0);
}

/* #79 regression: a concurrent process_kill_group_sig() must bail without
 * double-teardown or clobbering state/exit_status when the leader is already
 * inside process_exit() (exit_owner != 0) or group_teardown() (teardown_done). */
static void test_exit_kill_group_sig_teardown_race(void) {
  uart_puts("  Running test_exit_kill_group_sig_teardown_race...\n");
  tests_run++;

  int free0 = process_free_slots();
  int pid = process_create();
  ASSERT(pid > 0);
  struct process *p = process_get_pcb(pid);
  ASSERT(p != 0);
  p->state = PROC_STATE_RUNNING;
  p->exit_status = (42 << 8);

  /* Case A: leader owns exit (exit_owner != 0) before group_teardown completes. */
  p->exit_owner = pid;
  p->teardown_done = 0;
  process_kill_group_sig(p, 2 /* SIGINT */);
  EXPECT_EQ((int)p->state, (int)PROC_STATE_RUNNING);
  EXPECT_EQ(p->teardown_done, 0u);
  EXPECT_EQ(p->exit_status, (42 << 8));

  /* Case B: group_teardown already claimed teardown_done (mid-fd-close window). */
  p->exit_owner = 0;
  p->teardown_done = 1;
  process_kill_group_sig(p, 2 /* SIGINT */);
  EXPECT_EQ((int)p->state, (int)PROC_STATE_RUNNING);
  EXPECT_EQ(p->exit_status, (42 << 8));

  p->teardown_done = 0;
  p->exit_owner = 0;
  p->live_threads = 0;
  process_free(pid);
  EXPECT_EQ(process_free_slots(), free0);
}

/* Tickless-idle 0x81 reschedule IPI mask (Commit 5): idle APs stay asleep
 * unless busy or needed for runnable work, while all-busy collapses to one
 * broadcast mask. */
static void test_sched_tick_ipi_mask(void) {
  tests_run++;
  uart_puts("  Running test_sched_tick_ipi_mask...\n");
  extern uint32_t sched_tick_ipi_compute_mask(uint32_t ncpu, uint32_t total_rdy);

  int saved[6];
  for (uint32_t c = 1; c < 6; c++) {
    saved[c] = cpu_current_pids[c];
    set_current_process_pid(c, -1);
  }

  /* 1. All APs idle, 0 ready tasks -> 0 IPIs sent. */
  EXPECT_EQ((int)sched_tick_ipi_compute_mask(6, 0), 0);

  /* 2. Only CPU 2 and CPU 4 busy, 0 ready tasks -> only bits 2 and 4. */
  set_current_process_pid(2, 10);
  set_current_process_pid(4, 11);
  EXPECT_EQ((int)sched_tick_ipi_compute_mask(6, 0), (int)((1u << 2) | (1u << 4)));

  /* 3. CPU 2 and CPU 4 busy + 2 global ready tasks -> busy CPUs + 2 idle APs (1, 3). */
  EXPECT_EQ((int)sched_tick_ipi_compute_mask(6, 2),
            (int)((1u << 1) | (1u << 2) | (1u << 3) | (1u << 4)));

  /* 4. All APs busy -> full AP mask (triggers single broadcast ICR write). */
  for (uint32_t c = 1; c < 6; c++) set_current_process_pid(c, 10 + (int)c);
  EXPECT_EQ((int)sched_tick_ipi_compute_mask(6, 0), (int)(((1u << 6) - 1u) & ~1u));

  for (uint32_t c = 1; c < 6; c++) set_current_process_pid(c, saved[c]);
}

static void test_orphan_wait_disabled_and_stamp_clear(void) {
  extern int process_test_orphan_wait_enabled(void);
  extern uint64_t process_test_wait_stamp(int pid);
  extern void process_test_set_wait_stamp(int pid, uint64_t ms);

  tests_run++;
  uart_puts("  Running test_orphan_wait_disabled_and_stamp_clear...\n");

  /* Non-wave modes (desktop/unit) must never exclude blocked daemons via ORPHAN-WAIT. */
  EXPECT_EQ(process_test_orphan_wait_enabled(), 0);

  int pid = process_create();
  ASSERT(pid > 0);
  struct process *p = process_get_pcb(pid);
  ASSERT(p != 0);

  /* Wakeup via process_wakeup() must clear any prior blocked wait stamp. */
  p->state = PROC_STATE_BLOCKED;
  process_test_set_wait_stamp(pid, 12345ULL);
  EXPECT_EQ((process_test_wait_stamp(pid) == 12345ULL), 1);
  process_wakeup(pid);
  EXPECT_EQ((process_test_wait_stamp(pid) == 0ULL), 1);

  /* Cancelling a park must also clear the wait stamp. */
  p->state = PROC_STATE_BLOCKED;
  process_test_set_wait_stamp(pid, 67890ULL);
  process_cancel_park(p);
  EXPECT_EQ((process_test_wait_stamp(pid) == 0ULL), 1);

  /* Freeing / reusing the slot must clear the wait stamp. */
  process_test_set_wait_stamp(pid, 99999ULL);
  process_free(pid);
  EXPECT_EQ((process_test_wait_stamp(pid) == 0ULL), 1);
}

/* Regression #54/#55 (1): a dead-group READY ghost thread queued on rq[cpu]
 * (local queue, hrt_boost target, or remote work-steal victim) must be
 * dequeued and marked PROC_STATE_THREAD_DONE by sched_pick_next() instead of
 * staying on rq[cpu] with nr_running > 0 (which livelocked schedule():4383). */
static void test_sched_dead_ghost_dequeued_on_pick(void) {
  tests_run++;
  uart_puts("  Running test_sched_dead_ghost_dequeued_on_pick...\n");

  int free0 = process_free_slots();
  int lid = process_create();
  ASSERT(lid > 0);
  struct process *leader = process_get_pcb(lid);
  ASSERT(leader != 0);
  EXPECT_EQ(sched_set_affinity(leader, 1ULL), 0);

  int tid = process_thread_create(leader, USER_VIRT_BASE + 0x100, 0,
                                  USER_VIRT_STACK, 0);
  ASSERT(tid > 0);
  struct process *t = process_get_pcb(tid);
  ASSERT(t != 0);
  EXPECT_EQ((int)t->rq_cpu, 0);
  EXPECT_EQ((int)rq[0].nr_running, 1);

  /* 1. Local normal scan: kill the group anchor while sibling stays READY on rq[0]. */
  leader->state = PROC_STATE_EXITED;
  leader->teardown_done = 1;
  leader->live_threads = 0;

  EXPECT_EQ(sched_pick_next(0, -1), -1);
  EXPECT_EQ((int)rq[0].nr_running, 0);
  EXPECT_EQ((int)t->rq_cpu, -1);
  EXPECT_EQ(t->state, PROC_STATE_THREAD_DONE);
  sched_dequeue(t);

  /* 2. hrt_boost path: dead-group ghost passed as hrt_boost is pruned too. */
  leader->state = PROC_STATE_RUNNING;
  leader->teardown_done = 0;
  leader->live_threads = 2;
  t->state = PROC_STATE_BLOCKED;
  sched_enqueue_ready(t);
  EXPECT_EQ((int)t->rq_cpu, 0);
  EXPECT_EQ((int)rq[0].nr_running, 1);

  leader->state = PROC_STATE_EXITED;
  leader->teardown_done = 1;
  leader->live_threads = 0;
  EXPECT_EQ(sched_pick_next(0, tid), -1);
  EXPECT_EQ((int)rq[0].nr_running, 0);
  EXPECT_EQ((int)t->rq_cpu, -1);
  EXPECT_EQ(t->state, PROC_STATE_THREAD_DONE);
  sched_dequeue(t);

  /* 3. Work-steal path: dead-group ghost queued on rq[1] is pruned by CPU 0. */
  if (MAX_CPUS >= 2) {
    uint64_t rf = spinlock_acquire_irqsave(&rq[1].lock);
    uint8_t b = t->sched_prio;
    t->state = PROC_STATE_READY;
    t->cpu_affinity = ~0ULL;
    t->rq_cpu = 1;
    t->rq_prev = rq[1].tail[b];
    t->rq_next = -1;
    if (rq[1].tail[b] >= 0)
      process_get_pcb(rq[1].tail[b])->rq_next = (int16_t)t->pid;
    else
      rq[1].head[b] = (int16_t)t->pid;
    rq[1].tail[b] = (int16_t)t->pid;
    rq[1].non_empty_mask |= (uint8_t)(1u << b);
    rq[1].nr_running++;
    __atomic_add_fetch(&sched_total_ready, 1u, __ATOMIC_RELEASE);
    spinlock_release_irqrestore(&rq[1].lock, rf);

    EXPECT_EQ(sched_pick_next(0, -1), -1);
    EXPECT_EQ((int)rq[1].nr_running, 0);
    EXPECT_EQ((int)t->rq_cpu, -1);
    EXPECT_EQ(t->state, PROC_STATE_THREAD_DONE);
    sched_dequeue(t);
  }

  leader->teardown_done = 0;
  leader->live_threads = 0;
  process_free(tid);
  process_free(lid);
  EXPECT_EQ(process_free_slots(), free0);
}

/* Regression #54/#55 (2): sched_enqueue_ready() must refuse to resurrect a
 * terminal slot (THREAD_DONE / EXITED / FREE) or a secondary thread whose
 * group anchor is exiting or dead (exit_owner != 0 / teardown_done != 0 /
 * EXITED / dead tombstone), while still allowing fresh ALLOCATED processes,
 * the group's own exit_owner, and live workers of a pthread_exit()-ed leader. */
static void test_sched_enqueue_refuses_dead_resurrection(void) {
  tests_run++;
  uart_puts("  Running test_sched_enqueue_refuses_dead_resurrection...\n");

  int free0 = process_free_slots();
  int lid = process_create();
  ASSERT(lid > 0);
  struct process *leader = process_get_pcb(lid);
  ASSERT(leader != 0);
  EXPECT_EQ(sched_set_affinity(leader, 1ULL), 0);

  int tid = process_thread_create(leader, USER_VIRT_BASE + 0x100, 0,
                                  USER_VIRT_STACK, 0);
  ASSERT(tid > 0);
  struct process *t = process_get_pcb(tid);
  ASSERT(t != 0);
  sched_dequeue(t);
  EXPECT_EQ((int)t->rq_cpu, -1);

  /* Case A: already PROC_STATE_THREAD_DONE -> must not resurrect. */
  t->state = PROC_STATE_THREAD_DONE;
  sched_enqueue_ready(t);
  EXPECT_EQ((int)t->rq_cpu, -1);
  EXPECT_EQ(t->state, PROC_STATE_THREAD_DONE);
  sched_dequeue(t);

  /* Case B: sibling of a group in exit_group drain (exit_owner == lid). */
  leader->exit_owner = lid;
  leader->teardown_done = 0;
  t->state = PROC_STATE_BLOCKED;
  sched_enqueue_ready(t);
  EXPECT_EQ((int)t->rq_cpu, -1);
  EXPECT_EQ(t->state, PROC_STATE_THREAD_DONE);
  sched_dequeue(t);

  /* Case C: sibling of a torn-down group (teardown_done != 0). */
  leader->exit_owner = 0;
  leader->teardown_done = 1;
  t->state = PROC_STATE_BLOCKED;
  sched_enqueue_ready(t);
  EXPECT_EQ((int)t->rq_cpu, -1);
  EXPECT_EQ(t->state, PROC_STATE_THREAD_DONE);
  sched_dequeue(t);

  /* Case D: sibling of an EXITED leader. */
  leader->teardown_done = 0;
  leader->state = PROC_STATE_EXITED;
  t->state = PROC_STATE_BLOCKED;
  sched_enqueue_ready(t);
  EXPECT_EQ((int)t->rq_cpu, -1);
  EXPECT_EQ(t->state, PROC_STATE_THREAD_DONE);
  sched_dequeue(t);

  /* Case E: sibling of a THREAD_DONE leader tombstone with 0 live threads. */
  leader->state = PROC_STATE_THREAD_DONE;
  leader->live_threads = 0;
  t->state = PROC_STATE_BLOCKED;
  sched_enqueue_ready(t);
  EXPECT_EQ((int)t->rq_cpu, -1);
  EXPECT_EQ(t->state, PROC_STATE_THREAD_DONE);
  sched_dequeue(t);

  /* Case F (positive): newly created ALLOCATED process still enqueues cleanly. */
  int npid = process_create();
  ASSERT(npid > 0);
  struct process *np = process_get_pcb(npid);
  ASSERT(np != 0);
  EXPECT_EQ(np->state, PROC_STATE_ALLOCATED);
  EXPECT_EQ(sched_set_affinity(np, 1ULL), 0);
  sched_enqueue_ready(np);
  EXPECT_EQ(np->state, PROC_STATE_READY);
  EXPECT_EQ((int)np->rq_cpu, 0);
  EXPECT_EQ(sched_pick_next(0, -1), npid);
  set_current_process_pid(0, -1);
  process_free(npid);

  /* Case G (positive): secondary thread that IS exit_owner remains schedulable
   * while finishing group_teardown(), and a live worker of a pthread_exit()-ed
   * leader (live_threads > 0) remains schedulable too. */
  leader->state = PROC_STATE_THREAD_DONE;
  leader->live_threads = 0;
  leader->teardown_done = 1;
  leader->exit_owner = tid;
  t->state = PROC_STATE_BLOCKED;
  sched_enqueue_ready(t);
  EXPECT_EQ(t->state, PROC_STATE_READY);
  EXPECT_EQ((int)t->rq_cpu, 0);
  EXPECT_EQ(sched_pick_next(0, -1), tid);
  set_current_process_pid(0, -1);

  leader->teardown_done = 0;
  leader->exit_owner = 0;
  leader->live_threads = 1;
  t->state = PROC_STATE_BLOCKED;
  sched_enqueue_ready(t);
  EXPECT_EQ(t->state, PROC_STATE_READY);
  EXPECT_EQ((int)t->rq_cpu, 0);
  EXPECT_EQ(sched_pick_next(0, -1), tid);
  set_current_process_pid(0, -1);

  leader->exit_owner = 0;
  leader->teardown_done = 0;
  leader->live_threads = 0;
  t->state = PROC_STATE_THREAD_DONE;
  process_free(tid);
  process_free(lid);
  EXPECT_EQ(process_free_slots(), free0);
}

/* Regression #54/#55 (3): an unpickable task (cpu_affinity mismatch) left on
 * rq[0] must NOT advance rq[0].enq_seq across sched_pick_next(0, -1) (so
 * schedule():4383 does not infinite-spin with IF=0), whereas a genuine
 * sched_enqueue_ready() onto rq[0] MUST advance rq[0].enq_seq. */
static void test_sysstat_memory_recovery_and_cache(void) {
  tests_run++;
  uart_puts("  Running test_sysstat_memory_recovery_and_cache...\n");

  uint64_t sph = 0;
  int snp = 0;
  struct sys_stat *st = pt_alloc_sysstat(&sph, &snp);
  EXPECT_EQ((st != 0), 1);
  if (!st) return;

  /* 1. Populate blk_cache (if initialized) and verify clean cache frames are
   *    reported in mem_cached_kib and excluded from mem_used_bytes. */
  if (blk_cache_is_ready()) {
    uint8_t secbuf[512];
    (void)blk_cache_read(0, secbuf, 1);
    EXPECT_EQ(process_get_sysstat(st), 0);
    EXPECT_EQ((st->mem_cached_kib > 0), 1);
    EXPECT_EQ((st->mem_used_bytes + st->mem_free_bytes == st->mem_total_bytes), 1);
    /* The block cache is its own category: non-zero after a read and never
     * larger than the reclaimable cache it belongs to. */
    EXPECT_EQ((st->mem_blk_cache_bytes > 0), 1);
    EXPECT_EQ((st->mem_blk_cache_bytes <=
               (uint64_t)st->mem_cached_kib * 1024ULL), 1);
  }

  /* Drain any parked slots before taking baseline. */
  (void)process_reap_parked_now();
  EXPECT_EQ(process_get_sysstat(st), 0);
  uint64_t used_base = st->mem_used_bytes;
  uint64_t progs_base = st->mem_proc_bytes;
  int free_base = frame_free_count();

  /* mem_proc_bytes is the sum of the per-process resident figures.  The
   * entry list is capped, so require equality only below the cap. */
  {
    uint64_t procs_sum = 0;
    for (uint32_t i = 0; i < st->proc_count; i++) {
      if ((st->procs[i].flags & SYSSTAT_PF_KERNEL) == 0)
        procs_sum += st->procs[i].mem_bytes;
    }
    if (st->proc_count < SYSSTAT_MAX_PROCS)
      EXPECT_EQ((st->mem_proc_bytes == procs_sum), 1);
    else
      EXPECT_EQ((st->mem_proc_bytes >= procs_sum), 1);
  }

  /* 2. Process kill memory recovery: allocate & map 64 pages in a v2 process,
   *    verify sysstat mem_used_bytes rises, kill, reap, and verify exact recovery. */
  {
    int pid = process_create_v2();
    EXPECT_EQ((pid > 0), 1);
    struct process *p = process_get_pcb(pid);
    EXPECT_EQ((p != 0 && p->as != 0), 1);
    p->state = PROC_STATE_READY;
    EXPECT_EQ(vm_region_insert(p->as, USER_HEAP_BASE_V2, 64ULL * FRAME_SIZE,
                               VM_PROT_READ | VM_PROT_WRITE, VMK_HEAP,
                               VM_MAP_PRIVATE, 0, 0), 0);
    for (int i = 0; i < 64; i++) {
      uint64_t fr = frame_alloc_zeroed();
      EXPECT_EQ((fr != 0), 1);
      EXPECT_EQ(vm_map_page(p->as, USER_HEAP_BASE_V2 + (uint64_t)i * FRAME_SIZE,
                            fr, VM_PROT_READ | VM_PROT_WRITE, VMK_HEAP), 0);
    }
    EXPECT_EQ(process_get_sysstat(st), 0);
    EXPECT_EQ((st->mem_used_bytes >= used_base + 64ULL * FRAME_SIZE), 1);
    EXPECT_EQ((st->mem_proc_bytes >= progs_base + 64ULL * FRAME_SIZE), 1);
    /* Guard against double-counting: 64 mapped pages may add page-table
     * frames on top, but nothing close to another 64 pages. */
    EXPECT_EQ((st->mem_proc_bytes <
               progs_base + 64ULL * FRAME_SIZE + 64ULL * 1024ULL), 1);

    EXPECT_EQ(process_signal(pid, HO_SIGKILL), 0);
    (void)process_reap_parked_now();
    EXPECT_EQ(process_get_sysstat(st), 0);
    EXPECT_EQ((st->mem_used_bytes <= used_base), 1);
    EXPECT_EQ((st->mem_proc_bytes <= progs_base), 1);
    EXPECT_EQ(frame_free_count(), free_base);
  }

  /* 3. Virtual display cleanup on process kill: attach a memfd-backed vdisplay
   *    (touching pages), close the fd so only vdisplay holds the object, then
   *    kill the process and verify zero leaked frames. */
  {
    int pid = process_create_v2();
    EXPECT_EQ((pid > 0), 1);
    struct process *p = process_get_pcb(pid);
    EXPECT_EQ((p != 0 && p->as != 0), 1);
    p->state = PROC_STATE_READY;
    int mfd = file_memfd_create(p, "vdisp-leak-test", 0);
    EXPECT_EQ((mfd >= 0), 1);
    struct vm_object *obj = file_memfd_obj(p, mfd);
    EXPECT_EQ((obj != 0), 1);
    uint64_t surf_sz = (uint64_t)DISPLAY_STRIDE_BYTES * DISPLAY_HEIGHT;
    EXPECT_EQ(vm_object_truncate(obj, surf_sz), 0);
    /* Materialize several backing pages via vm_map_fb_obj + vm_touch. */
    int64_t fb_va = vdisp_sys_attach(p, mfd);
    EXPECT_EQ((fb_va == 0), 1);
    EXPECT_EQ(file_close(p, mfd), 0);
    int64_t map_va = vdisp_map_fb(p, vdisp_attached(p));
    EXPECT_EQ((map_va > 0), 1);
    EXPECT_EQ(vm_touch(p, (uint64_t)map_va, 8ULL * FRAME_SIZE, 1), 0);
    EXPECT_EQ((frame_free_count() < free_base), 1);

    EXPECT_EQ(process_signal(pid, HO_SIGKILL), 0);
    (void)process_reap_parked_now();
    EXPECT_EQ(frame_free_count(), free_base);
  }

  /* 4. SysV SHM IPC_RMID cleanup on process exit: create + attach + touch +
   *    IPC_RMID, then kill owner and verify zero leaked frames. */
  {
    extern int64_t hb_shm_native(struct process *p, int op, uint64_t a1,
                                 uint64_t a2, uint64_t a3);
    int pid = process_create_v2();
    EXPECT_EQ((pid > 0), 1);
    struct process *p = process_get_pcb(pid);
    EXPECT_EQ((p != 0 && p->as != 0), 1);
    p->state = PROC_STATE_READY;
    int shmid = (int)hb_shm_native(p, 0 /* shmget */, 0 /* IPC_PRIVATE */,
                                   16ULL * FRAME_SIZE, 0600);
    EXPECT_EQ((shmid >= 0), 1);
    int64_t va = hb_shm_native(p, 1 /* shmat */, (uint64_t)shmid, 0, 0);
    EXPECT_EQ((va > 0), 1);
    EXPECT_EQ(vm_touch(p, (uint64_t)va, 8ULL * FRAME_SIZE, 1), 0);
    EXPECT_EQ(hb_shm_native(p, 3 /* shmctl */, (uint64_t)shmid, 0 /* IPC_RMID */,
                            0), 0);
    EXPECT_EQ((frame_free_count() < free_base), 1);

    EXPECT_EQ(process_signal(pid, HO_SIGKILL), 0);
    (void)process_reap_parked_now();
    EXPECT_EQ(frame_free_count(), free_base);
  }

  pt_free_sysstat(sph, snp);
}

static void test_sched_enq_seq_prevents_unpickable_spin(void) {
  tests_run++;
  uart_puts("  Running test_sched_enq_seq_prevents_unpickable_spin...\n");

  int free0 = process_free_slots();
  int pid_unpick = process_create();
  int pid_ok = process_create();
  ASSERT(pid_unpick > 0 && pid_ok > 0);
  struct process *p_unpick = process_get_pcb(pid_unpick);
  struct process *p_ok = process_get_pcb(pid_ok);
  ASSERT(p_unpick != 0 && p_ok != 0);
  p_unpick->is_kernel_process = 1;
  p_ok->is_kernel_process = 1;

  /* Place an unpickable-on-CPU-0 task (affinity = CPU 1 only) directly on rq[0]. */
  if (MAX_CPUS >= 2) {
    uint64_t rf = spinlock_acquire_irqsave(&rq[0].lock);
    uint8_t b = 4;
    p_unpick->state = PROC_STATE_READY;
    p_unpick->cpu_affinity = (1ULL << 1);
    p_unpick->sched_prio = b;
    p_unpick->rq_cpu = 0;
    p_unpick->rq_prev = rq[0].tail[b];
    p_unpick->rq_next = -1;
    if (rq[0].tail[b] >= 0)
      process_get_pcb(rq[0].tail[b])->rq_next = (int16_t)p_unpick->pid;
    else
      rq[0].head[b] = (int16_t)p_unpick->pid;
    rq[0].tail[b] = (int16_t)p_unpick->pid;
    rq[0].non_empty_mask |= (uint8_t)(1u << b);
    rq[0].nr_running++;
    __atomic_add_fetch(&sched_total_ready, 1u, __ATOMIC_RELEASE);
    spinlock_release_irqrestore(&rq[0].lock, rf);

    uint32_t seq0 = __atomic_load_n(&rq[0].enq_seq, __ATOMIC_ACQUIRE);
    EXPECT_EQ(sched_pick_next(0, -1), -1);
    /* Task stays queued for CPU 1, yet enq_seq did NOT advance. */
    EXPECT_EQ((int)rq[0].nr_running, 1);
    EXPECT_EQ((int)p_unpick->rq_cpu, 0);
    EXPECT_EQ(__atomic_load_n(&rq[0].enq_seq, __ATOMIC_ACQUIRE), seq0);

    sched_dequeue(p_unpick);
    EXPECT_EQ((int)rq[0].nr_running, 0);
    EXPECT_EQ((int)p_unpick->rq_cpu, -1);
  }

  /* Genuine sched_enqueue_ready() onto rq[0] must advance enq_seq. */
  EXPECT_EQ(sched_set_affinity(p_ok, 1ULL), 0);
  p_ok->state = PROC_STATE_BLOCKED;
  uint32_t seq_before = __atomic_load_n(&rq[0].enq_seq, __ATOMIC_ACQUIRE);
  sched_enqueue_ready(p_ok);
  EXPECT_EQ((int)p_ok->rq_cpu, 0);
  EXPECT_EQ(__atomic_load_n(&rq[0].enq_seq, __ATOMIC_ACQUIRE), seq_before + 1u);
  EXPECT_EQ(sched_pick_next(0, -1), pid_ok);
  EXPECT_EQ((int)rq[0].nr_running, 0);
  EXPECT_EQ(__atomic_load_n(&rq[0].enq_seq, __ATOMIC_ACQUIRE), seq_before + 1u);

  set_current_process_pid(0, -1);
  process_free(pid_unpick);
  process_free(pid_ok);
  EXPECT_EQ(process_free_slots(), free0);
}

static void test_shm_ia32_and_compat_va_bounds(void) {
  tests_run++;
  uart_puts("  Running test_shm_ia32_and_compat_va_bounds...\n");

  extern int64_t hb_shm_native(struct process *p, int op, uint64_t a1,
                               uint64_t a2, uint64_t a3);
  int free0 = frame_free_count();
  int pid64 = process_create_v2();
  ASSERT(pid64 > 0);
  struct process *p64 = process_get_pcb(pid64);
  ASSERT(p64 != 0 && p64->as != 0);
  p64->state = PROC_STATE_READY;
  p64->abi_flags = PROC_FLAG_LINUX_ABI;

  if (vm_as_set_layout(p64->as, VM_LAYOUT_COMPAT) == 0) {
    uint64_t len = 4ULL * FRAME_SIZE;
    int shmid = (int)hb_shm_native(p64, 0 /* shmget */, 0 /* IPC_PRIVATE */,
                                   len, 0600);
    EXPECT_EQ((shmid >= 0), 1);
    int64_t va64 = hb_shm_native(p64, 1 /* shmat */, (uint64_t)shmid, 0, 0);
    EXPECT_EQ((va64 >= (int64_t)0x4000000000ULL), 1);
    EXPECT_EQ(((uint64_t)va64 + len <= CP_VA_HI), 1);
    EXPECT_EQ(vm_touch(p64, (uint64_t)va64, len, 1), 0);
    EXPECT_EQ(hb_shm_native(p64, 2 /* shmdt */, (uint64_t)va64, 0, 0), 0);
    EXPECT_EQ(hb_shm_native(p64, 3 /* shmctl */, (uint64_t)shmid,
                            0 /* IPC_RMID */, 0), 0);
  }
  EXPECT_EQ(process_signal(pid64, HO_SIGKILL), 0);
  (void)process_reap_parked_now();
  EXPECT_EQ(frame_free_count(), free0);

#ifdef __x86_64__
  int pid32 = process_create_v2();
  ASSERT(pid32 > 0);
  struct process *p32 = process_get_pcb(pid32);
  ASSERT(p32 != 0 && p32->as != 0);
  p32->state = PROC_STATE_READY;
  p32->abi_flags = PROC_FLAG_LINUX_ABI | PROC_FLAG_LINUX_IA32;
  EXPECT_EQ(vm_as_set_layout(p32->as, VM_LAYOUT_COMPAT), 0);
  p32->as->va_lo = 0x10000ULL;
  p32->as->va_hi = 0xFFFF0000ULL;

  uint64_t len32 = 4ULL * FRAME_SIZE;
  int shmid32 = (int)hb_shm_native(p32, 0 /* shmget */, 0 /* IPC_PRIVATE */,
                                   len32, 0600);
  EXPECT_EQ((shmid32 >= 0), 1);
  int64_t va32 = hb_shm_native(p32, 1 /* shmat */, (uint64_t)shmid32, 0, 0);
  EXPECT_EQ((va32 > 0), 1);
  EXPECT_EQ(((uint64_t)va32 >= 0x10000ULL), 1);
  EXPECT_EQ(((uint64_t)va32 + len32 <= 0xFFFF0000ULL), 1);
  EXPECT_EQ(((uint64_t)(uint32_t)(uint64_t)va32 == (uint64_t)va32), 1);
  EXPECT_EQ(vm_range_hits_hole(p32->as, (uint64_t)va32, len32), 0);
  EXPECT_EQ(vm_touch(p32, (uint64_t)va32, len32, 1), 0);
  EXPECT_EQ(hb_shm_native(p32, 2 /* shmdt */, (uint64_t)va32, 0, 0), 0);

  /* Hinted IA-32 rejects: crossing 0xFFFF0000, kernel hole, and <4K SHM_RND. */
  EXPECT_EQ(hb_shm_native(p32, 1 /* shmat */, (uint64_t)shmid32,
                          0xFFFF0000ULL - FRAME_SIZE, 0),
            -EINVAL);
  EXPECT_EQ(hb_shm_native(p32, 1 /* shmat */, (uint64_t)shmid32, KIMG_BASE, 0),
            -EINVAL);
  EXPECT_EQ(hb_shm_native(p32, 1 /* shmat */, (uint64_t)shmid32, 0x100ULL,
                          020000 /* SHM_RND */),
            -EINVAL);
  EXPECT_EQ(hb_shm_native(p32, 3 /* shmctl */, (uint64_t)shmid32,
                          0 /* IPC_RMID */, 0),
            0);

  EXPECT_EQ(process_signal(pid32, HO_SIGKILL), 0);
  (void)process_reap_parked_now();
  EXPECT_EQ(frame_free_count(), free0);
#endif
}

static int64_t pt_mremap_call(struct process *p, int ia32_trap,
                              uint64_t old_addr, uint64_t old_len,
                              uint64_t new_len, uint64_t flags,
                              uint64_t new_addr) {
  extern int linux_compat_dispatch(struct process *p, struct trap_frame *tf,
                                   uint64_t nr);
  struct trap_frame tf;
  uint8_t *z = (uint8_t *)&tf;
  for (unsigned i = 0; i < sizeof(tf); i++)
    z[i] = 0;
#ifdef __x86_64__
  if (ia32_trap) {
    tf.vector = 0x85u;
    tf.regs[1] = old_addr;
    tf.regs[2] = old_len;
    tf.regs[3] = new_len;
    tf.regs[4] = flags;
    tf.regs[5] = new_addr;
  } else {
    tf.regs[5] = old_addr;
    tf.regs[4] = old_len;
    tf.regs[3] = new_len;
    tf.regs[9] = flags;
    tf.regs[7] = new_addr;
  }
#else
  (void)ia32_trap;
  tf.regs[0] = old_addr;
  tf.regs[1] = old_len;
  tf.regs[2] = new_len;
  tf.regs[3] = flags;
  tf.regs[4] = new_addr;
#endif
  int hit = linux_compat_dispatch(p, &tf, L_SYS_mremap);
  if (hit != 1)
    return -ENOSYS;
  return (int64_t)tf.regs[0];
}

static void test_mremap_ia32_and_compat_va_bounds(void) {
  tests_run++;
  uart_puts("  Running test_mremap_ia32_and_compat_va_bounds...\n");

  int free0 = frame_free_count();
  static uint8_t pat[FRAME_SIZE];
  static uint8_t rd[FRAME_SIZE];
  for (unsigned i = 0; i < FRAME_SIZE; i++)
    pat[i] = (uint8_t)(0x5Au ^ (i & 0xFFu));

  /* 1. 64-bit compat: MREMAP_MAYMOVE falls back to [khole_hi, CP_MMAP_TOP)
        when the native [USER_MMAP_BASE_V2, USER_MMAP_LIMIT_V2) window is full. */
  int pid64 = process_create_v2();
  ASSERT(pid64 > 0);
  struct process *p64 = process_get_pcb(pid64);
  ASSERT(p64 != 0 && p64->as != 0);
  p64->state = PROC_STATE_READY;
  p64->abi_flags = PROC_FLAG_LINUX_ABI;
  EXPECT_EQ(vm_as_set_layout(p64->as, VM_LAYOUT_COMPAT), 0);

  uint64_t src64 = USER_MMAP_BASE_V2;
  EXPECT_EQ(vm_region_insert(p64->as, src64, FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, 0, 0),
            0);
  EXPECT_EQ(vm_kwrite(p64, src64, pat, FRAME_SIZE), 0);
  /* Fill the rest of [USER_MMAP_BASE_V2, USER_MMAP_LIMIT_V2) to block both
     in-place growth and native-window placement. */
  EXPECT_EQ(vm_region_insert(p64->as, USER_MMAP_BASE_V2 + FRAME_SIZE,
                             USER_MMAP_LIMIT_V2 - USER_MMAP_BASE_V2 -
                                 FRAME_SIZE,
                             0, VMK_ANON, VM_MAP_PRIVATE, 0, 0),
            0);

  int64_t dst64 = pt_mremap_call(p64, 0, src64, FRAME_SIZE, 2ULL * FRAME_SIZE,
                                 L_MREMAP_MAYMOVE, 0);
  EXPECT_EQ((dst64 > 0), 1);
  EXPECT_EQ(((uint64_t)dst64 != src64), 1);
#ifdef __x86_64__
  EXPECT_EQ(((uint64_t)dst64 >= CP_KHOLE_HI &&
             (uint64_t)dst64 + 2ULL * FRAME_SIZE <= CP_MMAP_TOP),
            1);
#else
  EXPECT_EQ(((uint64_t)dst64 >= ARM_COMPAT_KHOLE_HI &&
             (uint64_t)dst64 + 2ULL * FRAME_SIZE <= CP_MMAP_TOP),
            1);
#endif
  EXPECT_EQ(vm_range_hits_hole(p64->as, (uint64_t)dst64, 2ULL * FRAME_SIZE), 0);
  EXPECT_EQ((vm_region_find(p64->as, src64) == 0), 1);
  for (unsigned i = 0; i < FRAME_SIZE; i++)
    rd[i] = 0;
  EXPECT_EQ(vm_user_read(p64, (uint64_t)dst64, rd, FRAME_SIZE), 0);
  int diff64 = 0;
  for (unsigned i = 0; i < FRAME_SIZE; i++) {
    if (rd[i] != pat[i])
      diff64++;
  }
  EXPECT_EQ(diff64, 0);

  EXPECT_EQ(process_signal(pid64, HO_SIGKILL), 0);
  (void)process_reap_parked_now();
  EXPECT_EQ(frame_free_count(), free0);

#ifdef __x86_64__
  /* 2. IA-32 compat: MREMAP_MAYMOVE stays strictly < 0xFFFF0000 without
        truncation or -ENOMEM, and MREMAP_FIXED rejects > 0xFFFF0000 / hole. */
  int pid32 = process_create_v2();
  ASSERT(pid32 > 0);
  struct process *p32 = process_get_pcb(pid32);
  ASSERT(p32 != 0 && p32->as != 0);
  p32->state = PROC_STATE_READY;
  p32->abi_flags = PROC_FLAG_LINUX_ABI | PROC_FLAG_LINUX_IA32;
  EXPECT_EQ(vm_as_set_layout(p32->as, VM_LAYOUT_COMPAT), 0);
  p32->as->va_lo = 0x10000ULL;
  p32->as->va_hi = 0xFFFF0000ULL;

  uint64_t src32_va = 0x80000000ULL;
  EXPECT_EQ(vm_region_insert(p32->as, src32_va, FRAME_SIZE,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE | VM_MAP_ANONYMOUS, 0, 0),
            0);
  EXPECT_EQ(vm_kwrite(p32, src32_va, pat, FRAME_SIZE), 0);
  /* Place blocker immediately after src32 so in-place grow must move. */
  EXPECT_EQ(vm_region_insert(p32->as, src32_va + FRAME_SIZE, FRAME_SIZE, 0,
                             VMK_ANON, VM_MAP_PRIVATE, 0, 0),
            0);

  int64_t dst32 = pt_mremap_call(p32, 1, src32_va, FRAME_SIZE,
                                 2ULL * FRAME_SIZE, L_MREMAP_MAYMOVE, 0);
  EXPECT_EQ((dst32 > 0), 1);
  EXPECT_EQ(((uint64_t)dst32 != src32_va), 1);
  EXPECT_EQ(((uint64_t)dst32 >= 0x10000ULL &&
             (uint64_t)dst32 + 2ULL * FRAME_SIZE <= 0xFFFF0000ULL),
            1);
  EXPECT_EQ(((uint64_t)(uint32_t)(uint64_t)dst32 == (uint64_t)dst32), 1);
  EXPECT_EQ(vm_range_hits_hole(p32->as, (uint64_t)dst32, 2ULL * FRAME_SIZE), 0);
  EXPECT_EQ((vm_region_find(p32->as, src32_va) == 0), 1);
  for (unsigned i = 0; i < FRAME_SIZE; i++)
    rd[i] = 0;
  EXPECT_EQ(vm_user_read(p32, (uint64_t)dst32, rd, FRAME_SIZE), 0);
  int diff32 = 0;
  for (unsigned i = 0; i < FRAME_SIZE; i++) {
    if (rd[i] != pat[i])
      diff32++;
  }
  EXPECT_EQ(diff32, 0);

  /* MREMAP_FIXED crossing 0xFFFF0000 or targeting KIMG_BASE must fail -EINVAL
     without disturbing the live mapping at dst32. */
  EXPECT_EQ(pt_mremap_call(p32, 1, (uint64_t)dst32, 2ULL * FRAME_SIZE,
                           2ULL * FRAME_SIZE,
                           L_MREMAP_MAYMOVE | L_MREMAP_FIXED,
                           0xFFFF0000ULL - FRAME_SIZE),
            -EINVAL);
  EXPECT_EQ(pt_mremap_call(p32, 1, (uint64_t)dst32, 2ULL * FRAME_SIZE,
                           2ULL * FRAME_SIZE,
                           L_MREMAP_MAYMOVE | L_MREMAP_FIXED, KIMG_BASE),
            -EINVAL);
  EXPECT_EQ((vm_region_find(p32->as, (uint64_t)dst32) != 0), 1);

  EXPECT_EQ(process_signal(pid32, HO_SIGKILL), 0);
  (void)process_reap_parked_now();
  EXPECT_EQ(frame_free_count(), free0);
#endif
}

void process_test_suite(void) {
  uart_puts("process_test_suite:\n");
  vm_arch_restore_kernel(); /* P1 (S5): v1-context tests run on the kernel table */
  test_process_init_and_create();
  test_pid_slot_invariant(); /* SEC-OBS-A: pid == bounded slot index */
  test_process_set_entry();
  test_process_num_cpus();
  test_process_thread_group();
  test_process_thread_validation();
  test_process_thread_slot_reclaim();
  test_loader_fail_fast_full_table();
  test_lostwake_stale_claim_reclaim();
  test_lostwake_as_live_blocks_reclaim(); /* L85 */
  test_halted_claimer_is_not_live_work(); /* GB-057 */
  test_process_futex_machine();
  test_process_set_tls();
  test_p5_sigaction_storage();
  test_p5_kill_semantics();
  test_p5_compat_signal_range();
  test_p5_directed_signal_owner(); /* M6/L46: tid-directed signals */
  test_p5_sigpipe_semantics();
  test_fault_kill_status_nonzero(); /* w5 (ii) */
  test_p5_env_readback();
  test_p5_reap_delivery_on_kill();
  test_p5_waitpid_validation();
  test_p5_wait4_rusage();      /* W2-5 (selfhost) */
  test_w2_argv_envelope();     /* W2-10 (selfhost) */
  test_p5_exec_env_and_apply();
  test_sched_rq_layout_and_ranks();
  test_sched_enqueue_and_priority_order();
  test_sched_nice_rebucket_and_aging();
  test_sched_affinity_validation_and_steal();
  test_sched_thread_inheritance();
  test_sched_outgoing_claim_held_until_enqueued();
  test_sysstat_abi_and_memory();
  test_sysstat_memory_recovery_and_cache();
  test_sysstat_cpu_window_math();
  test_kill_protection_and_cleanup();
  test_c2_high_process_scale();
  test_exit_kill_group_sig_teardown_race();
  test_sched_tick_ipi_mask();
  test_orphan_wait_disabled_and_stamp_clear();
  test_sched_dead_ghost_dequeued_on_pick();
  test_sched_enqueue_refuses_dead_resurrection();
  test_sched_enq_seq_prevents_unpickable_spin();
  test_shm_ia32_and_compat_va_bounds();
  test_mremap_ia32_and_compat_va_bounds();
}

#endif // KERNEL_MODE_UNIT_TEST
