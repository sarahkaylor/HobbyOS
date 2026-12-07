#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "trap.h"
#include "setjmp.h"
#include "process.h"
#include "vm.h"
#include "errno.h"
#include "lock.h"

extern void sync_lower_handler_c(struct trap_frame *tf);
extern jmp_buf user_exit_context;

/* memset/memcpy: arch/<arch>/cpu.c defines both (ARM since the shared-code
 * pass, x64 from the start).  This file used to carry an ARM-only shim; it
 * became a duplicate symbol the moment the ARM side grew its own, breaking
 * the whole ARM unit_tests link.  Use the arch definitions; do not re-add. */

extern int cpu_current_pids[];
extern uint32_t get_cpuid(void);

static int setup_mock_process(void) {
  process_init();
  int pid = process_create();
  process_get_pcb(pid)->is_kernel_process = 1;
  set_current_process_pid(get_cpuid(), pid);
  return pid;
}

static void teardown_mock_process(void) {
  set_current_process_pid(get_cpuid(), -1);
}

static void set_esr(uint64_t ec, uint32_t iss) {
#ifdef __aarch64__
  uint64_t esr = (ec << 26) | iss;
  __asm__ volatile("msr esr_el1, %0" : : "r"(esr));
#else
  (void)ec;
  (void)iss;
#endif
}

static void test_trap_unknown_syscall(void) {
  tests_run++;
  uart_puts("  Running test_trap_unknown_syscall...\n");

  struct trap_frame tf = {0};
#ifdef __x86_64__
  tf.regs[0] = 999; // Unknown
#else
  tf.regs[8] = 999; // Unknown
#endif
  set_esr(0x15, 0); // SVC

  sync_lower_handler_c(&tf);

  EXPECT_EQ(tf.regs[0], (uint64_t)-ENOSYS); /* negative-errno convention */
}

static void test_trap_sys_get_cpuid(void) {
  tests_run++;
  uart_puts("  Running test_trap_sys_get_cpuid...\n");

  struct trap_frame tf = {0};
#ifdef __x86_64__
  tf.regs[0] = 11; // SYS_GET_CPUID
#else
  tf.regs[8] = 11; // SYS_GET_CPUID
#endif
  set_esr(0x15, 0); // SVC

  sync_lower_handler_c(&tf);

  EXPECT_EQ(tf.regs[0], 0);
}


static void test_trap_sys_open_invalid_ptr(void) {
  tests_run++;
  uart_puts("  Running test_trap_sys_open_invalid_ptr...\n");

  struct trap_frame tf = {0};
  tf.regs[8] = 4; // SYS_OPEN
  tf.regs[0] = 0x10000000; // Invalid pointer
  set_esr(0x15, 0);

  sync_lower_handler_c(&tf);

  EXPECT_EQ(tf.regs[0], (uint64_t)-EFAULT); /* invalid user ptr -> -EFAULT */
}

static void test_trap_sys_open_valid_ptr(void) {
  tests_run++;
  uart_puts("  Running test_trap_sys_open_valid_ptr...\n");
  setup_mock_process();

  char* filename = (char*)USER_VIRT_BASE;
  filename[0] = 'T'; filename[1] = 'E'; filename[2] = 'S'; filename[3] = 'T';
  filename[4] = '.'; filename[5] = 'T'; filename[6] = 'X'; filename[7] = 'T';
  filename[8] = '\0';

  struct trap_frame tf = {0};
  tf.regs[8] = 4; // SYS_OPEN
  tf.regs[0] = (uint64_t)USER_VIRT_BASE;
  set_esr(0x15, 0);

  sync_lower_handler_c(&tf);

  int fd = (int)tf.regs[0];
  EXPECT_EQ((fd >= 0), 1);

  // Cleanup
  struct trap_frame tf_close = {0};
  tf_close.regs[8] = 5; // SYS_CLOSE
  tf_close.regs[0] = tf.regs[0];
  set_esr(0x15, 0);
  sync_lower_handler_c(&tf_close);

  teardown_mock_process();
}

static void test_trap_sys_write_console(void) {
  tests_run++;
  uart_puts("  Running test_trap_sys_write_console...\n");

  char* str = (char*)USER_VIRT_BASE;
  str[0] = 'H'; str[1] = 'i'; str[2] = '\n'; str[3] = '\0';

  struct trap_frame tf = {0};
  tf.regs[8] = 1; // SYS_WRITE_CONSOLE
  tf.regs[0] = (uint64_t)USER_VIRT_BASE;
  set_esr(0x15, 0);

  sync_lower_handler_c(&tf);

  EXPECT_EQ(tf.regs[0], 0);
}

static void test_trap_sys_pipe(void) {
  tests_run++;
  uart_puts("  Running test_trap_sys_pipe...\n");
  setup_mock_process();

  int* fds = (int*)USER_VIRT_BASE;

  struct trap_frame tf = {0};
  tf.regs[8] = 12; // SYS_PIPE
  tf.regs[0] = (uint64_t)fds;
  set_esr(0x15, 0);

  sync_lower_handler_c(&tf);

  EXPECT_EQ(tf.regs[0], 0);
  EXPECT_EQ((fds[0] >= 0), 1);
  EXPECT_EQ((fds[1] >= 0), 1);

  // Cleanup
  struct trap_frame tf_c1 = {0}; tf_c1.regs[8] = 5; tf_c1.regs[0] = fds[0];
  set_esr(0x15, 0); sync_lower_handler_c(&tf_c1);

  struct trap_frame tf_c2 = {0}; tf_c2.regs[8] = 5; tf_c2.regs[0] = fds[1];
  set_esr(0x15, 0); sync_lower_handler_c(&tf_c2);

  teardown_mock_process();
}

static void test_trap_data_abort(void) {
  tests_run++;
  uart_puts("  Running test_trap_data_abort...\n");

  struct trap_frame tf = {0};
  tf.elr = 0x44001000;
  set_esr(0x24, 0); // Data Abort

  // Ensure no process is running to trigger longjmp
  if (setjmp(user_exit_context) == 0) {
    sync_lower_handler_c(&tf);
    // Should not reach here
    EXPECT_EQ(1, 0);
  } else {
    EXPECT_EQ(1, 1); // Success
  }
}

/* Regression (L8 x64-loadfix): the watchdog's caller-chain scans read
   downward from cpu_locals[c].kernel_stack.  A core that never powered on
   (e.g. -smp 4 under x64 KVM: cores 4-7 time out) leaves kernel_stack == 0,
   so the scan would dereference (top - 8) = -8 and fault the watchdog mid-
   dump with Vector 14 / CR2 = -8 during a long v2 load.  The guard must
   reject such tops instead of scanning them.  (x64-only: the ARM arch has
   no watchdog caller-chain scans.) */
#ifdef __x86_64__
static void test_watchdog_stack_scan_guard(void) {
  tests_run++;
  uart_puts("  Running test_watchdog_stack_scan_guard...\n");

  /* Never-booted core: kernel_stack == 0 -> must NOT scan. */
  EXPECT_EQ(watchdog_stack_scan_ok(0), 0);
  /* Stale garbage below the kernel image -> must NOT scan. */
  EXPECT_EQ(watchdog_stack_scan_ok(0x100000ULL), 0);
  EXPECT_EQ(watchdog_stack_scan_ok(0x6FFFFFFFULL), 0);
  /* Above the kernel/stack region -> must NOT scan. */
  EXPECT_EQ(watchdog_stack_scan_ok(0xFFFFFFFFFFFFFFFFULL), 0);
  /* GB-057: assert the CONTRACT against the arena itself, not against
     hardcoded addresses.  The previous version of this test asserted
     watchdog_stack_scan_ok(0x70000000) == 1 and 0x74F08BF0 == 1 -- values that
     had nothing to do with where the linker actually puts the stacks
     (__stack_top = 0x755ffbf0), so the "guard" rejected every real stack and
     the caller-chain scan never ran.  A test that encodes the same guess as
     the code cannot catch a wrong guess. */
  {
    extern void watchdog_stack_arena(uint64_t *lo, uint64_t *hi);
    uint64_t lo = 0, hi = 0;
    watchdog_stack_arena(&lo, &hi);
    EXPECT_EQ(watchdog_stack_scan_ok(hi), 1);
    EXPECT_EQ(watchdog_stack_scan_ok(lo), 1);
    EXPECT_EQ(watchdog_stack_scan_ok(hi - 64 * 1024), 1);
    EXPECT_EQ(watchdog_stack_scan_ok(hi + 8), 0);
    EXPECT_EQ(watchdog_stack_scan_ok(lo - 8), 0);
  }
}
#endif

/* SEC-3 (security-plan.md #3): u_strcpy must validate AND read each byte
 * atomically — never dereference a user page it has not confirmed mapped
 * under the same lock, and keep the w8-torture property (a short string at
 * the very top of a region copies fine even when cap reaches past it).
 * NOTE: deliberately NOT setup_mock_process() — that helper calls
 * process_init(), which re-runs frame_init() and wipes the live frame
 * bitmap; doing that a second time mid-suite strands every subsystem's
 * allocated frames (observed: blk_cache reclaim stall downstream). The
 * suite's first test already ran process_init, so process_create is safe. */
static void test_u_strcpy_atomic(void) {
  tests_run++;
  uart_puts("  Running test_u_strcpy_atomic...\n");

  int pid = process_create();
  EXPECT_EQ((pid >= 0), 1);
  if (pid < 0)
    return;
  struct process *p = process_get_pcb(pid);
  p->is_kernel_process = 1;
  set_current_process_pid(get_cpuid(), pid);

  struct addr_space *as = vm_as_create(62); /* top range, torn down below */
  EXPECT_EQ((as != 0), 1);
  if (!as) {
    set_current_process_pid(get_cpuid(), -1);
    return;
  }
  p->as = as;

  EXPECT_EQ(vm_region_insert(as, USER_MMAP_BASE_V2, 0x3000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE, 0, 0),
            0);

  /* "hi" in the first page (materialized + stamped through the direct map). */
  EXPECT_EQ(vm_touch(p, USER_MMAP_BASE_V2, 1, 1), 0);
  uint64_t leaf = 0;
  EXPECT_EQ(vm_arch_walk(as, USER_MMAP_BASE_V2, &leaf), 0);
  unsigned char *pa = (unsigned char *)phys_to_virt(vm_arch_leaf_phys(leaf));
  pa[0] = 'h';
  pa[1] = 'i';
  pa[2] = 0;

  char dst[64];
  EXPECT_EQ(u_strcpy((const char *)USER_MMAP_BASE_V2, dst, sizeof(dst)), 1);
  EXPECT_EQ(dst[0], 'h');
  EXPECT_EQ(dst[1], 'i');
  EXPECT_EQ(dst[2], 0);

  /* w8-torture: string ending exactly at the region top; cap reaches past
     it.  The copy stops at the NUL and never validates beyond — success. */
  EXPECT_EQ(vm_touch(p, USER_MMAP_BASE_V2 + 0x2000, 1, 1), 0);
  EXPECT_EQ(vm_arch_walk(as, USER_MMAP_BASE_V2 + 0x2000, &leaf), 0);
  unsigned char *pa3 = (unsigned char *)phys_to_virt(vm_arch_leaf_phys(leaf));
  pa3[0xFFC] = 'e';
  pa3[0xFFD] = 'n';
  pa3[0xFFE] = 'd';
  pa3[0xFFF] = 0;
  EXPECT_EQ(u_strcpy((const char *)(USER_MMAP_BASE_V2 + 0x2FFC), dst, 64), 1);
  EXPECT_EQ(dst[0], 'e');
  EXPECT_EQ(dst[3], 0);

  /* Truncation at cap keeps NUL termination. */
  pa[0] = 'a'; pa[1] = 'b'; pa[2] = 'c'; pa[3] = 'd'; pa[4] = 0;
  EXPECT_EQ(u_strcpy((const char *)USER_MMAP_BASE_V2, dst, 4), 1);
  EXPECT_EQ(dst[0], 'a');
  EXPECT_EQ(dst[2], 'c');
  EXPECT_EQ(dst[3], 0);

  /* Hole: an unmapped source page rejects with 0 — no kernel dereference. */
  EXPECT_EQ(u_strcpy((const char *)(USER_MMAP_BASE_V2 + 0x8000), dst, 8), 0);

  p->as = 0;
  vm_as_teardown(as);
  set_current_process_pid(get_cpuid(), -1);
}

/* L73: the fault-report path must never dereference a user pointer.
 *
 * The wall this lane chased: a user #PF whose faulting address WAS the frame
 * pointer (cr2 == rbp == 0x11CB280000, one past the end of a 16 MiB anon
 * region) made the report's `*(uint64_t *)rbp` a second, KERNEL-mode #PF on
 * the same hole.  The process was killed with "[KERNEL] Kernel-mode #PF in
 * user address space" and the row that would have said what the game did was
 * never printed -- it is emitted after those reads.
 *
 * kpf_user_peek2 is the accessor the report uses now.  A fault inside this
 * test would take the whole unit suite down, which is the strongest assertion
 * available here: the negative cases must answer -1, not #PF.
 */
/* Both L73 tests below drive `kpf_user_peek2` and `l73_test_entry`, which
 * live in arch/x64/trap.c.  They are x64 coverage; the ARM tier gets stubs
 * that assert nothing rather than an undefined symbol at link time (the
 * whole ARM unit suite failed to link because of this). */
#ifdef __x86_64__
static void test_l73_user_peek_hole(void) {
  tests_run++;
  uart_puts("  Running test_l73_user_peek_hole...\n");

  int pid = process_create();
  EXPECT_EQ((pid >= 0), 1);
  if (pid < 0)
    return;
  struct process *p = process_get_pcb(pid);
  p->is_kernel_process = 1;
  set_current_process_pid(get_cpuid(), pid);

  struct addr_space *as = vm_as_create(61);
  EXPECT_EQ((as != 0), 1);
  if (!as) {
    set_current_process_pid(get_cpuid(), -1);
    return;
  }
  p->as = as;

  /* One RW anon region of two pages at the mmap arena base. */
  EXPECT_EQ(vm_region_insert(as, USER_MMAP_BASE_V2, 0x2000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE, 0, 0),
            0);

  uint64_t base = USER_MMAP_BASE_V2, end = USER_MMAP_BASE_V2 + 0x2000;
  uint64_t q[2];

  /* (1) A hole: the first page past the region.  Refused, both words zero. */
  EXPECT_EQ(kpf_user_peek2(p, end, q), -1);
  EXPECT_EQ(q[0], 0);
  EXPECT_EQ(q[1], 0);

  /* (2) The straddle -- the exact wall shape: the FIRST word is the last 8
     bytes of the region, the SECOND lands on the hole at `end`.  A
     page-at-a-time accessor must refuse the whole read. */
  EXPECT_EQ(kpf_user_peek2(p, end - 8, q), -1);

  /* (3) NULL and a VA below the user window. */
  EXPECT_EQ(kpf_user_peek2(p, 0, q), -1);
  EXPECT_EQ(kpf_user_peek2(p, 0x1000, q), -1);

  /* (4) A readable pointer: delivered word for word. */
  uint64_t w[2] = {0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL};
  EXPECT_EQ(vm_kwrite(p, base + 0x100, w, (int)sizeof w), 0);
  EXPECT_EQ(kpf_user_peek2(p, base + 0x100, q), 0);
  EXPECT_EQ(q[0], w[0]);
  EXPECT_EQ(q[1], w[1]);

  p->as = 0;
  vm_as_teardown(as);
  set_current_process_pid(get_cpuid(), -1);
}

/* L73: every path-taking entry point must answer -EFAULT for a pointer that
 * is not wholly readable, including the nastier shape -- a string that ends
 * flush with its region and has no NUL inside it (the old "validate 1 byte,
 * then scan with raw loads" walked straight into the hole). */
extern void l73_test_entry(struct trap_frame *tf, int which);

static void test_l73_entry_points_reject_holes(void) {
  tests_run++;
  uart_puts("  Running test_l73_entry_points_reject_holes...\n");

  int pid = process_create();
  EXPECT_EQ((pid >= 0), 1);
  if (pid < 0)
    return;
  struct process *p = process_get_pcb(pid);
  p->is_kernel_process = 1;
  set_current_process_pid(get_cpuid(), pid);

  struct addr_space *as = vm_as_create(61);
  EXPECT_EQ((as != 0), 1);
  if (!as) {
    set_current_process_pid(get_cpuid(), -1);
    return;
  }
  p->as = as;
  EXPECT_EQ(vm_region_insert(as, USER_MMAP_BASE_V2, 0x2000,
                             VM_PROT_READ | VM_PROT_WRITE, VMK_ANON,
                             VM_MAP_PRIVATE, 0, 0),
            0);
  uint64_t end = USER_MMAP_BASE_V2 + 0x2000;

  struct trap_frame tf;
  for (unsigned i = 0; i < sizeof(tf) / sizeof(uint64_t); i++)
    ((uint64_t *)&tf)[i] = 0;
#ifdef __x86_64__
  tf.cs = 0x33; /* user mode frame */
#else
  tf.spsr = 0; /* SPSR = EL0t: user mode frame (no `cs` selector on ARM) */
#endif

  /* (1) the path pointer is a hole */
  for (int w = 0; w <= 5; w++) {
    tf.regs[0] = 0;
    tf.regs[4] = 0;   /* arg2: flags / index / newpath / args */
    tf.regs[3] = 0;   /* arg3 */
    tf.regs[5] = end; /* arg1: the path itself */
    l73_test_entry(&tf, w);
    EXPECT_EQ((int64_t)tf.regs[0], -EFAULT);
  }
  /* spawn(6) answers its own legacy -1 for a bad filename (its callers test
     "negative", not a specific errno); the point here is that it REJECTS
     instead of walking the hole. */
  tf.regs[0] = 0;
  tf.regs[4] = tf.regs[3] = tf.regs[9] = 0;
  tf.regs[5] = end;
  l73_test_entry(&tf, 6);
  EXPECT_EQ(((int64_t)tf.regs[0] < 0), 1);

  /* (2) the straddle: "ABC" in the last three bytes of the region, no NUL
     anywhere inside it.  A byte-wise accessor stops at the hole and answers
     -EFAULT; a raw strcpy would have read the hole in kernel mode. */
  const char abc[3] = {'A', 'B', 'C'};
  EXPECT_EQ(vm_kwrite(p, end - 3, abc, (int)sizeof abc), 0);
  for (int w = 0; w <= 4; w++) {
    tf.regs[0] = 0;
    tf.regs[4] = 0;
    tf.regs[3] = 0;
    tf.regs[5] = end - 3;
    l73_test_entry(&tf, w);
    EXPECT_EQ((int64_t)tf.regs[0], -EFAULT);
  }

  p->as = 0;
  vm_as_teardown(as);
  set_current_process_pid(get_cpuid(), -1);
}
#else /* !__x86_64__: the accessor + entry hook are x64-only */
static void test_l73_user_peek_hole(void) {}
static void test_l73_entry_points_reject_holes(void) {}
#endif

/* SEC-4 (security-plan.md #4): the stack canary must be seeded non-zero at
 * boot (a zero guard is invisible to memset-style smashes).  Detection
 * itself is compiler-generated; the build check that instrumented functions
 * reference __stack_chk_guard lives with the toolchain, not here. */
static void test_ssp_guard_seeded(void) {
  tests_run++;
  uart_puts("  Running test_ssp_guard_seeded...\n");
  extern uint64_t __stack_chk_guard;
  EXPECT_EQ((__stack_chk_guard != 0), 1);
}

/* SEC-10 (security-plan.md #10): the stack-depth guard must track real SP
 * movement and report low against a margin.  Deliberately does NOT consume
 * enough to trip the entry check itself — that would halt the suite; the
 * margin parameter lets both directions be tested safely. */
static uint64_t __attribute__((noinline)) stack_probe(void) {
  return kernel_stack_remaining();
}

/* A genuinely deeper stack: C allocates frames at entry and clang happily
 * collapses single-call buffer frames, but recursive levels cannot be
 * merged — each level is a real SP subtraction. */
static uint64_t __attribute__((noinline)) probe_recurse(int n) {
  volatile int pad = n; /* forces a per-level frame */
  if (n == 0)
    return kernel_stack_remaining();
  uint64_t v = probe_recurse(n - 1);
  pad ^= (int)v; /* frame live across the call: blocks tail-call elision */
  return v;
}

static void test_kernel_stack_guard(void) {
  tests_run++;
  uart_puts("  Running test_kernel_stack_guard...\n");

  uint64_t r1 = stack_probe();
  /* Sanity: we run on the 64 KiB slice, so remaining is in (0, 64KiB]. */
  EXPECT_EQ((r1 > 0 && r1 <= 64u * 1024u), 1);

  uint64_t r2 = probe_recurse(512);
  /* Deeper stack -> strictly less remaining; 512 levels of >=32-byte
     frames is a guaranteed >=16 KiB drop, so assert conservatively. */
  EXPECT_EQ((r2 < r1), 1);
  EXPECT_EQ((r1 - r2 >= 8u * 1024u), 1);

  /* Both directions of the threshold at the current (unwound) depth: a
     margin larger than what's left reports low; a small one does not. */
  EXPECT_EQ(kernel_stack_low(r1 + 1), 1);
  EXPECT_EQ(kernel_stack_low(4096), 0);
}

static void test_trap_irq_context_invariant(void) {
  tests_run++;
  uart_puts("  Running test_trap_irq_context_invariant...\n");

  extern int process_test_idle_jump_clears_irq(int which);
  EXPECT_EQ(process_test_idle_jump_clears_irq(0), 0);
  EXPECT_EQ(process_test_idle_jump_clears_irq(1), 0);
  EXPECT_EQ(lock_audit_in_irq(), 0);

#ifdef __x86_64__
  extern void general_interrupt_handler(struct trap_frame *tf);
  extern volatile int trap_test_last_sys_in_irq;
  struct trap_frame tf;
  for (unsigned i = 0; i < sizeof(tf) / sizeof(uint64_t); i++)
    ((uint64_t *)&tf)[i] = 0;
  tf.vector = 0x80;
  tf.cs = 0x08;
  tf.regs[0] = 11; /* SYS_GET_CPUID */
  trap_test_last_sys_in_irq = -1;
  general_interrupt_handler(&tf);
  EXPECT_EQ(tf.regs[0], 0);
  EXPECT_EQ(trap_test_last_sys_in_irq, 0);
  EXPECT_EQ(lock_audit_in_irq(), 0);
#endif
}

void trap_test_suite(void) {
  uart_puts("trap_test_suite:\n");
  vm_arch_restore_kernel(); /* P1 (S5): the USER_VIRT_BASE (v1) tests need the kernel table */
  test_trap_unknown_syscall();
  test_trap_sys_get_cpuid();
  test_trap_irq_context_invariant();
  test_u_strcpy_atomic(); /* SEC-3 */
  test_l73_user_peek_hole(); /* L73: report path never derefs a user pointer */
  test_l73_entry_points_reject_holes(); /* L73: hole/straddle -> -EFAULT */
  test_ssp_guard_seeded(); /* SEC-4 */
  test_kernel_stack_guard(); /* SEC-10 */
#ifdef __x86_64__
  test_watchdog_stack_scan_guard();
#endif

  // The following tests simulate EL0 exceptions and trigger the scheduler.
  // However, because they are called from EL1 C code with a mock trap frame,
  // the scheduler's return via 'eret' jumps to the mock user address instead
  // of returning to the C caller, corrupting the execution flow.
  // test_trap_sys_open_invalid_ptr();
  // test_trap_sys_open_valid_ptr();
  // test_trap_sys_write_console();
  // test_trap_sys_pipe();
  // test_trap_data_abort();
}

#endif // KERNEL_MODE_UNIT_TEST
