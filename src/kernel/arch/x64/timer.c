#include "timer.h"
#include "virtio_net.h"
#include "arch/cpu.h"
#include <stdint.h>
#include "kmem.h"
#include "gic.h"
#include "process.h"

static volatile uint64_t timer_ticks = 0;

// --- LAPIC timer register offsets (x2APIC MSR or xAPIC MMIO via lapic_read/write) ---
#define LAPIC_REG_LVT_TIMER 0x320u
#define LAPIC_REG_TIC_INIT  0x380u
#define LAPIC_REG_TIC_CUR   0x390u
#define LAPIC_REG_TDC       0x3E0u

// Counts per millisecond of this machine's LAPIC timer, measured once on
// the boot core (the PIT is the global time base, but only the boot core
// receives it; every other core gets its own LAPIC timer instead).
volatile uint32_t lapic_counts_per_ms = 0;

// TSC ticks per millisecond, measured in the same calibration window.
// timer_get_ms() derives from the TSC because it is a hardware clock that
// keeps advancing even with interrupts disabled.  The tick counter below
// only advances inside the PIT ISR, so a wait built on it entered from an
// IF=0 context (for example a syscall, which enters through an interrupt
// gate with interrupts off) would never observe time passing.
static uint64_t tsc_per_ms = 0;
/* Precomputed fixed-point reciprocals of tsc_per_ms so timer_get_{ns,us,ms}()
 * run as a single hardware mulq + shift instead of a 40-80 cycle variable divq:
 *   ns = (tsc * tsc_ns_mul) >> 32   where tsc_ns_mul = (1000000ULL << 32) / tsc_per_ms
 *   us = (tsc * tsc_us_mul) >> 42   where tsc_us_mul = (1000ULL    << 42) / tsc_per_ms
 *   ms = (tsc * tsc_ms_mul) >> 52   where tsc_ms_mul = (1ULL       << 52) / tsc_per_ms */
static uint64_t tsc_ns_mul = 0;
static uint64_t tsc_us_mul = 0;
static uint64_t tsc_ms_mul = 0;

static inline uint64_t rdtsc(void) {
  uint32_t lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
}

/* C1-k6: LAPIC timer counts per ms at divide-by-16, from the same window
   but divided by the exact elapsed microseconds; 0 = no one-shot timer. */
static uint64_t lapic_cnt_per_ms_exact = 0;

static uint32_t calib_start_count = 0;
static int calib_state = 0; // 0 = not started, 1 = measuring, 2 = done

static inline void outb(uint16_t port, uint8_t val) {
  __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port) {
  uint8_t v;
  __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
  return v;
}

/* Latch + read the PIT channel-0 countdown counter (8254, 1.193182 MHz).
   The counter walks 11931 counts per 10 ms period regardless of which
   interrupts are delivered, so it is the one clean wall-time reference
   available at boot (see lapic_timer_calibration_tick below). */
static uint32_t pit_counter_read(void) {
  outb(0x43, 0x00); // latch channel 0
  uint8_t lo = inb(0x40);
  uint8_t hi = inb(0x40);
  return (uint32_t)(lo | (hi << 8));
}

extern void uart_puts(const char *s);
extern void print_int(int val);

/**
 * Drives the one-time TSC calibration from the boot core's ticks.
 * Called on every CPU0 tick; the actual measurement is a single ~60 ms
 * busy-wait inside the first tick (IRQs are masked there, so the counter
 * sampling below is the only thing this core does).
 *
 * The TSC rate is measured against the PIT channel-0 COUNTER, not the
 * tick counter: on x64 the firmware (OVMF/EDK2) arms its own periodic
 * LAPIC timer on vector 32 and leaves it unmasked, so vector-32 arrives
 * far faster than the PIT's 100 Hz during early boot.  Measuring against
 * the PIT COUNT would then count the fake ticks, compute an elapsed_ms
 * that is many times the real window, and derive a tsc_per_ms that is
 * many times too low -> timer_get_ms() runs 5-15x fast, collapsing
 * LOSTWAKE_DEAD_OWNER_MS=2000 to a few hundred real-ms and making the
 * x64 idle lost-wake reaper dispose live processes (the -smp 8 desktop
 * crash).  The hardware counter is immune to that noise.
 *
 * The counter is sampled in a TIGHT loop (not once per tick): sampled at
 * the tick cadence its ~10 ms period collides with the 10 ms tick spacing
 * and a whole period can slip between two samples, biasing the clock
 * ~1.5x slow.  A few-hundred-microsecond sample interval catches every
 * wrap.
 */
static void lapic_timer_calibration_tick(void) {
  if (calib_state == 2) {
    return;
  }

  // LAPIC one-shot still measured here (parity with the old code; the
  // value is only consumed by lapic_timer_start_periodic()).
  lapic_write(LAPIC_REG_TDC, 0x3u);              // divide by 16
  lapic_write(LAPIC_REG_TIC_INIT, 0xFFFFFF00u);  // start a long one-shot count
  calib_start_count = lapic_read(LAPIC_REG_TIC_CUR);
  uint64_t t0 = rdtsc();

  // --- tight-counter accumulation over ~60 ms (12 PIT periods) ---
  uint32_t last = pit_counter_read();
  uint64_t counts = 0;
  uint64_t tsc_used = 0;
  for (;;) {
    uint32_t c = pit_counter_read();
    if (c > last) { // wrapped: this sample crossed the 0->11931 reload
      counts += last + 11931u - c;
    } else {
      counts += last - c;
    }
    last = c;
    tsc_used = rdtsc() - t0;
    // 8254 mode 3 is a square-wave counter: it decrements by TWO per
    // clock (verified: QEMU i8254.c mode 3 = count - (2*d)%count; the
    // real 8254 counts by two in mode 3 as well).  A full 11931-count
    // cycle therefore covers HALF the ~10 ms output period, i.e. ~5 ms.
    if (counts >= 12ULL * 11931ULL) {
      break; // >= ~60 ms of PIT time accumulated
    }
    // Safety bound for a dead/frozen PIT (~200 ms at 2.6 GHz): fall
    // through with whatever counts were seen.
    if (tsc_used > 700000000ULL) {
      break;
    }
  }

  uint32_t lapic_used = calib_start_count - lapic_read(LAPIC_REG_TIC_CUR);
  lapic_write(LAPIC_REG_TIC_INIT, 0u); // stop the calibration count
  /* Mode-3 count-by-two: the PIT counter decrements 2 counts per
     1.193182 MHz clock, so counts/s = 2 * 1193182 and the elapsed time
     is counts / (2 * 1193182).  (See the accumulation loop above.) */
  uint64_t elapsed_us = counts * 500000ULL / 1193182ULL;

  if (elapsed_us > 0) {
    uint32_t lapic_elapsed_ms = (uint32_t)(elapsed_us / 1000);
    lapic_counts_per_ms = lapic_used / (lapic_elapsed_ms ? lapic_elapsed_ms : 1);
    if (lapic_counts_per_ms == 0) {
      lapic_counts_per_ms = 100000; // safe default, never used on x64
    }
    tsc_per_ms = tsc_used * 1000ULL / elapsed_us;
    /* C1-k6: the one-shot needs the exact rate (lapic_counts_per_ms divides
       by whole milliseconds of a ~60 ms window, up to 1.7 % off). */
    lapic_cnt_per_ms_exact = (uint64_t)lapic_used * 1000ULL / elapsed_us;
  } else {
    lapic_counts_per_ms = 100000;
    tsc_per_ms = 0; // unmeasurable: fall back to the tick clock
  }

  /* Conservative bound: never let the TSC clock run AHEAD of wall time.
     A correct rate here is >= ~700 MHz on every machine HobbyOS runs on;
     a rate below that is a broken/emulated timebase and the tick-based
     fallback (which at least never reads as faster than realistic) is
     safer than a 5-15x fast clock collapsing the lost-wake deadlines. */
  if (tsc_per_ms > 0 && tsc_per_ms < 700000) {
    tsc_per_ms = 0;
  }
  if (tsc_per_ms > 0) {
    tsc_ns_mul = (1000000ULL << 32) / tsc_per_ms;
    tsc_us_mul = (1000ULL << 42) / tsc_per_ms;
    tsc_ms_mul = (1ULL << 52) / tsc_per_ms;
    extern void x64_vdso_update_tsc(uint64_t mul);
    x64_vdso_update_tsc(tsc_ns_mul);
  } else {
    tsc_ns_mul = 0;
    tsc_us_mul = 0;
    tsc_ms_mul = 0;
  }
  calib_state = 2;
  uart_puts("[KERNEL] LAPIC timer rate: ");
  print_int((int)lapic_counts_per_ms);
  uart_puts(" counts/ms, TSC rate: ");
  print_int((int)tsc_per_ms);
  uart_puts(" ticks/ms (PIT-counter calibrated)\n");
}

/**
 * Arms this core's LAPIC timer for periodic 10 ms ticks (vector 32).
 * Waits briefly for the boot core to finish calibration first; on timeout
 * the core simply keeps using the reschedule-IPI wake path.
 */
void lapic_timer_start_periodic(void) {
  uint64_t t0 = timer_get_ms();
  while (lapic_counts_per_ms == 0 && timer_get_ms() - t0 < 1000) {
    __asm__ volatile("pause");
  }
  if (lapic_counts_per_ms == 0) {
    return;
  }

  lapic_write(LAPIC_REG_TIC_INIT, 0u);                         // stop any pending count
  lapic_write(LAPIC_REG_LVT_TIMER, 32u | (1u << 17));          // periodic, unmasked, vector 32
  lapic_write(LAPIC_REG_TIC_INIT, lapic_counts_per_ms * 10u);  // 10 ms period
}

/**
 * Initializes the x86 8254 PIT (Programmable Interval Timer) for 100Hz periodic ticks.
 * The PIT is a single global device wired to the boot core, so only CPU0
 * programs it; secondary cores instead start their own LAPIC timer.
 */
void timer_init(void) {
  if (get_cpuid() == 0) {
    // 100Hz frequency: divisor = 1193182 / 100 = 11931 (0x2E9B)
    uint32_t divisor = 1193182 / 100;

    // Command byte: Channel 0, Access mode lobyte/hibyte, Operating mode 3 (square wave), binary
    outb(0x43, 0x36);

    // Send divisor
    outb(0x40, (uint8_t)(divisor & 0xFF));
    outb(0x40, (uint8_t)((divisor >> 8) & 0xFF));

    /* Stop and mask the LAPIC timer that the firmware (OVMF/EDK2) left
       armed as a PERIODIC vec-32 source (unmasked, div-1, 10M count):
       while it runs it delivers vector-32 far faster than the PIT's
       100 Hz, corrupting the early-boot tick cadence the TSC calibration
       used to measure against.  Stop the countdown and mask the LVT so
       no stray APIC tick can fire again; the calibration below re-arms
       its own one-shot (masked) to finish the LAPIC rate census. */
    lapic_write(LAPIC_REG_TIC_INIT, 0u);
    lapic_write(LAPIC_REG_LVT_TIMER, 32u | (1u << 16)); // vec 32, masked
    lapic_send_eoi(); // drain any pre-boot LAPIC timer vector pending from OVMF

    // Unmask PIT timer interrupt locally
    extern void gic_enable_interrupt(uint32_t intid);
    gic_enable_interrupt(30);
  } else {
    /* Per-core LAPIC timer: NOT armed.  Arming the AP LVT produced, in
       every configuration tried, a machine that loads programs but has
       every AP-stop processing interrupts after a tick or two (10–34s
       stale last-seen frames, user processes pinned at their entry, the
       block-waiting loader silently starving).  The pre-AP-timer design
       — CPU0's PIT tick + the broadcast 0x81 reschedule IPI (also 100 Hz)
       — wakes APs from WFI waits and preempts user processes, and with
       the safe reaper / idle-claim / interrupt-atomic resume fixes it is
       the only configuration that has ever completed the wave.  Keep the
       diagnosis implicit: a core that runs with no per-core timer still
       receives the broadcast IPI on cpu0's tick. */
    (void)lapic_timer_start_periodic;
  }
}

/**
 * Reloads the timer's countdown register.
 * On PIT, the timer automatically reloads in Mode 3, so we just increment our ticks.
 */
void timer_reload(void) {
  timer_ticks++;
  lapic_timer_calibration_tick();
  /* L49: the Linux-ABI timer family's only clock.  A fixed 48-entry table and
     no per-timer thread: an expiry raises the configured signal or bumps a
     timerfd's counter (src/kernel/linux_compat_timers.c).  Called here because
     this is the one periodic tick the kernel actually has, on CPU 0, with
     interrupts off, and the work is lock-and-load only. */
  {
    extern void linux_compat_timer_tick(uint64_t now);
    linux_compat_timer_tick(timer_get_us()); /* C1-k6: microseconds */
  }
  /* L75: log every controller state change the MMIO registers show (CC,
     CSTS, INTMS/INTMC, admin ring indices).  CPU 0 only: one tick per
     machine, four MMIO reads, and a row only when something changed.  This
     is the instrument that turns "the controller disappeared at t=730 s"
     into a timestamped transition with both sides' register values. */
  {
    extern void virtio_blk_watch_mmio(void);
    extern void net_timer_tick(void);
    extern uint32_t get_cpuid(void);
    if (get_cpuid() == 0) {
      virtio_blk_watch_mmio();
      net_timer_tick();
    }
  }
  // NOTE: We intentionally do NOT call virtio_net_handle_irq() here.
  // The provider_loop on CPU 0 polls the RX used ring directly via poll_rx.
  // Calling handle_irq from ANY CPU's timer ISR reads inb(ISR) which clears
  // the ISR register, stealing the interrupt from CPU 0's hardware IRQ handler
  // and preventing proper packet delivery via the PIC.
}

/**
 * Gets the current system uptime in milliseconds.
 * Derived from the TSC once calibration has completed: like ARM's
 * cntpct_el0-based clock, it advances regardless of interrupt state, so
 * timeout loops work in any context.  Before calibration (early boot) it
 * falls back to the PIT tick count.
 */
uint64_t timer_get_ms(void) {
  if (tsc_ms_mul == 0) {
    return timer_ticks * 10;
  }
  return (uint64_t)(((__uint128_t)rdtsc() * tsc_ms_mul) >> 52);
}

/* Microsecond time base for the NFS RPC/latency instrumentation (L35).
 * Same TSC as timer_get_ms(), so it advances with interrupts disabled and
 * has sub-millisecond resolution.  Not for scheduling decisions: a caller
 * that must not spin should use timer_get_ms(). */
/* C1-k7: the TSC rate, for the trap profile (trapprof.c). */
uint64_t timer_tsc_per_ms(void) { return tsc_per_ms; }

uint64_t timer_get_us(void) {
  if (tsc_us_mul == 0) {
    return timer_ticks * 10000;
  }
  return (uint64_t)(((__uint128_t)rdtsc() * tsc_us_mul) >> 42);
}

uint64_t timer_get_ns(void) {
  if (tsc_ns_mul == 0) {
    return timer_ticks * 10000000ULL;
  }
  return (uint64_t)(((__uint128_t)rdtsc() * tsc_ns_mul) >> 32);
}

/* Host steal time for this CPU (timer.h).  The number is the KVM paravirtual
 * record the CPU brought up in arch/x64/mmu.c (registered for PV TLB flush);
 * KVM has accounted it since the vCPU was created, so it is a clock, not a
 * sample.  Under TCG or on bare metal the record is not registered and this
 * returns 0 -- i.e. "no host deschedules here", which is true of both. */
uint64_t timer_steal_us(void) {
  extern uint64_t vm_arch_steal_ns(uint32_t cpu);
  extern uint32_t get_cpuid(void);
  return vm_arch_steal_ns(get_cpuid()) / 1000;
}

/* ---- C1-k6: the high-resolution one-shot (docs/cp-k6.md §1) ------------
 *
 * Each CPU's LAPIC timer, in ONE-SHOT mode on its own vector (HRT_VECTOR,
 * 0x84), fires at the nearest park deadline that CPU was asked to cover
 * (process.c hrt_cover_locked).  It is never periodic and never vector 32:
 * the periodic AP LVT that timer_init() describes above preempted a resumed
 * process at its first instruction on every tick; a one-shot fires once per
 * deadline, and its handler (trap.c) only preempts user mode, exactly like
 * the 0x81 IPI does.  Divide-by-16, the calibration's divider.  Returns 1 if
 * the one-shot is now armed for deadline_us. */
#define HRT_VECTOR_X64 0x84u
static uint8_t hrt_lvt_ready[MAX_CPUS];
static uint64_t hrt_lapic_deadline_us[MAX_CPUS];

void hrt_arch_fired(uint32_t cpu) {
  if (cpu < MAX_CPUS) hrt_lapic_deadline_us[cpu] = 0;
}

int hrt_arch_arm_us(uint64_t deadline_us, uint64_t now_us) {
  if (!lapic_cnt_per_ms_exact || deadline_us <= now_us) return 0;
  uint32_t cpu = get_cpuid();
  if (cpu >= MAX_CPUS) return 0;
  uint64_t armed = hrt_lapic_deadline_us[cpu];
  /* Coalesce redundant LAPIC TIC_INIT MSR writes: if already armed for <=
   * deadline_us (or within 250 us for >= 250 us waits), skip the VM-exit. */
  if (armed > now_us &&
      (armed <= deadline_us ||
       (deadline_us >= now_us + 250ULL && armed <= deadline_us + 250ULL))) {
    return 1;
  }
  uint64_t span = deadline_us - now_us;
  uint64_t count = (span * lapic_cnt_per_ms_exact + 999) / 1000;
  if (count == 0) count = 1;
  if (count > 0xFFFFFFF0ULL) count = 0xFFFFFFF0ULL;
  if (!hrt_lvt_ready[cpu]) {
    lapic_write(LAPIC_REG_TIC_INIT, 0u);
    lapic_write(LAPIC_REG_TDC, 0x3u);                   /* divide by 16 */
    lapic_write(LAPIC_REG_LVT_TIMER, HRT_VECTOR_X64);   /* one-shot, unmasked */
    hrt_lvt_ready[cpu] = 1;
  }
  hrt_lapic_deadline_us[cpu] = deadline_us;
  lapic_write(LAPIC_REG_TIC_INIT, (uint32_t)count);     /* (re)starts the countdown */
  return 1;
}

/* ---- Two-page x86_64 Linux vDSO (AT_SYSINFO_EHDR) ------------------------
 *
 * Page 0 (CP_VVAR_VA, mapped RO): kernel-updated TSC reciprocal & RTC offset.
 * Page 1 (CP_VDSO_VA, mapped RX): valid ELF64 ET_DYN shared object
 * ("linux-vdso.so.1", version "LINUX_2.6") exporting:
 *   __vdso_clock_gettime / clock_gettime
 *   __vdso_gettimeofday  / gettimeofday
 *   __vdso_time          / time
 *   __vdso_getcpu        / getcpu
 *
 * Eliminates ring-3 -> ring-0 syscall traps for CLOCK_MONOTONIC /
 * MONOTONIC_RAW / MONOTONIC_COARSE / BOOTTIME / REALTIME / REALTIME_COARSE
 * (~10 ns userspace rdtsc + mul + shrd, bit-identical to timer_get_ns()).
 */
struct ho_vvar_data {
  uint64_t seq;          /* +0  even = stable */
  uint64_t tsc_ns_mul;   /* +8  (1000000ULL << 32) / tsc_per_ms */
  uint64_t rt_offset_ns; /* +16 hb_rt_base_ms * 1000000ULL */
  uint64_t valid;        /* +24 1 once tsc_ns_mul calibrated */
  uint64_t rt_valid;     /* +32 1 once RTC realtime base anchored */
};

static uint8_t g_vvar_page[4096] __attribute__((aligned(4096)));
static uint8_t g_vdso_page[4096] __attribute__((aligned(4096)));
static volatile int g_vdso_built = 0;

/* Position-independent vDSO machine code copied to g_vdso_page + 0x800.
 * At runtime in ring 3, ho_vdso_code_start sits at CP_VDSO_VA + 0x800, so
 * (ho_vdso_code_start - 0x1800) == CP_VDSO_VA - 0x1000 == CP_VVAR_VA. */
__asm__(
".text\n"
".p2align 4\n"
".global ho_vdso_code_start\n"
".global ho_vdso_clock_gettime\n"
".global ho_vdso_gettimeofday\n"
".global ho_vdso_time\n"
".global ho_vdso_getcpu\n"
".global ho_vdso_code_end\n"
"ho_vdso_code_start:\n"
"ho_vdso_clock_gettime:\n"
"    test %rsi, %rsi\n"
"    jz .Lvdso_cg_sys\n"
"    lea ho_vdso_code_start(%rip), %r8\n"
"    sub $0x1800, %r8\n"
"    cmpq $0, 24(%r8)\n"
"    je .Lvdso_cg_sys\n"
"    xor %r10d, %r10d\n"
"    cmp $1, %edi\n"
"    je .Lvdso_cg_go\n"
"    cmp $4, %edi\n"
"    je .Lvdso_cg_go\n"
"    cmp $6, %edi\n"
"    je .Lvdso_cg_go\n"
"    cmp $7, %edi\n"
"    je .Lvdso_cg_go\n"
"    test %edi, %edi\n"
"    je .Lvdso_cg_rt\n"
"    cmp $5, %edi\n"
"    jne .Lvdso_cg_sys\n"
".Lvdso_cg_rt:\n"
"    cmpq $0, 32(%r8)\n"
"    je .Lvdso_cg_sys\n"
"    mov 16(%r8), %r10\n"
".Lvdso_cg_go:\n"
"    mov 8(%r8), %r9\n"
"    lfence\n"
"    rdtsc\n"
"    shl $32, %rdx\n"
"    or %rdx, %rax\n"
"    mul %r9\n"
"    shrd $32, %rdx, %rax\n"
"    add %r10, %rax\n"
"    xor %edx, %edx\n"
"    mov $1000000000, %ecx\n"
"    div %rcx\n"
"    mov %rax, (%rsi)\n"
"    mov %rdx, 8(%rsi)\n"
"    xor %eax, %eax\n"
"    ret\n"
".Lvdso_cg_sys:\n"
"    mov $228, %eax\n"
"    syscall\n"
"    ret\n"
".p2align 4\n"
"ho_vdso_gettimeofday:\n"
"    test %rsi, %rsi\n"
"    jnz .Lvdso_gtod_sys\n"
"    test %rdi, %rdi\n"
"    jz .Lvdso_gtod_ok\n"
"    lea ho_vdso_code_start(%rip), %r8\n"
"    sub $0x1800, %r8\n"
"    cmpq $0, 24(%r8)\n"
"    je .Lvdso_gtod_sys\n"
"    cmpq $0, 32(%r8)\n"
"    je .Lvdso_gtod_sys\n"
"    mov 8(%r8), %r9\n"
"    mov 16(%r8), %r10\n"
"    lfence\n"
"    rdtsc\n"
"    shl $32, %rdx\n"
"    or %rdx, %rax\n"
"    mul %r9\n"
"    shrd $32, %rdx, %rax\n"
"    add %r10, %rax\n"
"    xor %edx, %edx\n"
"    mov $1000000000, %ecx\n"
"    div %rcx\n"
"    mov %rax, (%rdi)\n"
"    mov %rdx, %rax\n"
"    xor %edx, %edx\n"
"    mov $1000, %ecx\n"
"    div %rcx\n"
"    mov %rax, 8(%rdi)\n"
".Lvdso_gtod_ok:\n"
"    xor %eax, %eax\n"
"    ret\n"
".Lvdso_gtod_sys:\n"
"    mov $96, %eax\n"
"    syscall\n"
"    ret\n"
".p2align 4\n"
"ho_vdso_time:\n"
"    lea ho_vdso_code_start(%rip), %r8\n"
"    sub $0x1800, %r8\n"
"    cmpq $0, 24(%r8)\n"
"    je .Lvdso_tm_sys\n"
"    cmpq $0, 32(%r8)\n"
"    je .Lvdso_tm_sys\n"
"    mov 8(%r8), %r9\n"
"    mov 16(%r8), %r10\n"
"    lfence\n"
"    rdtsc\n"
"    shl $32, %rdx\n"
"    or %rdx, %rax\n"
"    mul %r9\n"
"    shrd $32, %rdx, %rax\n"
"    add %r10, %rax\n"
"    xor %edx, %edx\n"
"    mov $1000000000, %ecx\n"
"    div %rcx\n"
"    test %rdi, %rdi\n"
"    jz .Lvdso_tm_done\n"
"    mov %rax, (%rdi)\n"
".Lvdso_tm_done:\n"
"    ret\n"
".Lvdso_tm_sys:\n"
"    mov $201, %eax\n"
"    syscall\n"
"    ret\n"
".p2align 4\n"
"ho_vdso_getcpu:\n"
"    mov $309, %eax\n"
"    syscall\n"
"    ret\n"
"ho_vdso_code_end:\n"
);

extern const uint8_t ho_vdso_code_start[];
extern const uint8_t ho_vdso_clock_gettime[];
extern const uint8_t ho_vdso_gettimeofday[];
extern const uint8_t ho_vdso_time[];
extern const uint8_t ho_vdso_getcpu[];
extern const uint8_t ho_vdso_code_end[];

struct vdso_ehdr64 {
  uint8_t  e_ident[16];
  uint16_t e_type;
  uint16_t e_machine;
  uint32_t e_version;
  uint64_t e_entry;
  uint64_t e_phoff;
  uint64_t e_shoff;
  uint32_t e_flags;
  uint16_t e_ehsize;
  uint16_t e_phentsize;
  uint16_t e_phnum;
  uint16_t e_shentsize;
  uint16_t e_shnum;
  uint16_t e_shstrndx;
};
struct vdso_phdr64 {
  uint32_t p_type;
  uint32_t p_flags;
  uint64_t p_offset;
  uint64_t p_vaddr;
  uint64_t p_paddr;
  uint64_t p_filesz;
  uint64_t p_memsz;
  uint64_t p_align;
};
struct vdso_dyn64 {
  int64_t  d_tag;
  uint64_t d_val;
};
struct vdso_sym64 {
  uint32_t st_name;
  uint8_t  st_info;
  uint8_t  st_other;
  uint16_t st_shndx;
  uint64_t st_value;
  uint64_t st_size;
};
struct vdso_verdef {
  uint16_t vd_version;
  uint16_t vd_flags;
  uint16_t vd_ndx;
  uint16_t vd_cnt;
  uint32_t vd_hash;
  uint32_t vd_aux;
  uint32_t vd_next;
};
struct vdso_verdaux {
  uint32_t vda_name;
  uint32_t vda_next;
};

_Static_assert(sizeof(struct vdso_ehdr64) == 64, "Elf64_Ehdr size");
_Static_assert(sizeof(struct vdso_phdr64) == 56, "Elf64_Phdr size");
_Static_assert(sizeof(struct vdso_dyn64) == 16, "Elf64_Dyn size");
_Static_assert(sizeof(struct vdso_sym64) == 24, "Elf64_Sym size");
_Static_assert(sizeof(struct vdso_verdef) == 20, "Elf64_Verdef size");
_Static_assert(sizeof(struct vdso_verdaux) == 8, "Elf64_Verdaux size");

static uint32_t vdso_elf_hash(const char *name) {
  uint32_t h = 0, g;
  while (*name) {
    h = (h << 4) + (uint8_t)*name++;
    g = h & 0xF0000000u;
    if (g) h ^= g >> 24;
    h &= ~g;
  }
  return h;
}

static uint32_t vdso_str_add(uint8_t *strtab, uint32_t *pos, const char *s) {
  uint32_t off = *pos;
  while (*s) strtab[(*pos)++] = (uint8_t)*s++;
  strtab[(*pos)++] = 0;
  return off;
}

static void x64_vdso_build(void) {
  if (__atomic_load_n(&g_vdso_built, __ATOMIC_ACQUIRE))
    return;
  for (uint32_t i = 0; i < 4096; i++) g_vdso_page[i] = 0;

  /* Section offsets inside the 4 KiB vDSO ELF page (PT_LOAD p_vaddr = 0). */
  const uint32_t OFF_DYN    = 0x100u;
  const uint32_t OFF_HASH   = 0x200u;
  const uint32_t OFF_STRTAB = 0x300u;
  const uint32_t OFF_SYMTAB = 0x400u;
  const uint32_t OFF_VERSYM = 0x600u;
  const uint32_t OFF_VERDEF = 0x640u;
  const uint32_t OFF_CODE   = 0x800u;

  uint32_t code_len = (uint32_t)(ho_vdso_code_end - ho_vdso_code_start);
  if (code_len == 0 || OFF_CODE + code_len > 4096u)
    return;
  for (uint32_t i = 0; i < code_len; i++)
    g_vdso_page[OFF_CODE + i] = ho_vdso_code_start[i];

  /* Build .dynstr */
  uint8_t *strtab = g_vdso_page + OFF_STRTAB;
  uint32_t spos = 1; /* index 0 = "" */
  uint32_t off_soname = vdso_str_add(strtab, &spos, "linux-vdso.so.1");
  uint32_t off_ver26  = vdso_str_add(strtab, &spos, "LINUX_2.6");
  uint32_t off_vcg    = vdso_str_add(strtab, &spos, "__vdso_clock_gettime");
  uint32_t off_cg     = vdso_str_add(strtab, &spos, "clock_gettime");
  uint32_t off_vgtod  = vdso_str_add(strtab, &spos, "__vdso_gettimeofday");
  uint32_t off_gtod   = vdso_str_add(strtab, &spos, "gettimeofday");
  uint32_t off_vtm    = vdso_str_add(strtab, &spos, "__vdso_time");
  uint32_t off_tm     = vdso_str_add(strtab, &spos, "time");
  uint32_t off_vgcpu  = vdso_str_add(strtab, &spos, "__vdso_getcpu");
  uint32_t off_gcpu   = vdso_str_add(strtab, &spos, "getcpu");

  uint64_t o_cg   = OFF_CODE + (uint64_t)(ho_vdso_clock_gettime - ho_vdso_code_start);
  uint64_t o_gtod = OFF_CODE + (uint64_t)(ho_vdso_gettimeofday  - ho_vdso_code_start);
  uint64_t o_tm   = OFF_CODE + (uint64_t)(ho_vdso_time          - ho_vdso_code_start);
  uint64_t o_gcpu = OFF_CODE + (uint64_t)(ho_vdso_getcpu        - ho_vdso_code_start);
  uint64_t s_cg   = (uint64_t)(ho_vdso_gettimeofday - ho_vdso_clock_gettime);
  uint64_t s_gtod = (uint64_t)(ho_vdso_time         - ho_vdso_gettimeofday);
  uint64_t s_tm   = (uint64_t)(ho_vdso_getcpu       - ho_vdso_time);
  uint64_t s_gcpu = (uint64_t)(ho_vdso_code_end     - ho_vdso_getcpu);

  /* Build .dynsym (10 symbols: STN_UNDEF + LINUX_2.6 + 8 functions). */
  const uint32_t NSYMS = 10u;
  struct vdso_sym64 *syms = (struct vdso_sym64 *)(g_vdso_page + OFF_SYMTAB);
  const char *sym_names[10] = {
    "", "LINUX_2.6", "__vdso_clock_gettime", "clock_gettime",
    "__vdso_gettimeofday", "gettimeofday", "__vdso_time", "time",
    "__vdso_getcpu", "getcpu"
  };
  /* [1] LINUX_2.6 (SHN_ABS=0xFFF1, STB_GLOBAL|STT_OBJECT=0x11) */
  syms[1] = (struct vdso_sym64){ off_ver26, 0x11u, 0, 0xFFF1u, 0, 0 };
  /* [2..9] Exported functions (STB_GLOBAL|STT_FUNC=0x12, STB_WEAK|STT_FUNC=0x22) */
  syms[2] = (struct vdso_sym64){ off_vcg,   0x12u, 0, 1u, o_cg,   s_cg   };
  syms[3] = (struct vdso_sym64){ off_cg,    0x22u, 0, 1u, o_cg,   s_cg   };
  syms[4] = (struct vdso_sym64){ off_vgtod, 0x12u, 0, 1u, o_gtod, s_gtod };
  syms[5] = (struct vdso_sym64){ off_gtod,  0x22u, 0, 1u, o_gtod, s_gtod };
  syms[6] = (struct vdso_sym64){ off_vtm,   0x12u, 0, 1u, o_tm,   s_tm   };
  syms[7] = (struct vdso_sym64){ off_tm,    0x22u, 0, 1u, o_tm,   s_tm   };
  syms[8] = (struct vdso_sym64){ off_vgcpu, 0x12u, 0, 1u, o_gcpu, s_gcpu };
  syms[9] = (struct vdso_sym64){ off_gcpu,  0x22u, 0, 1u, o_gcpu, s_gcpu };

  /* Build SysV DT_HASH (nbucket = 16, nchain = NSYMS). */
  const uint32_t NBUCKETS = 16u;
  uint32_t *ht = (uint32_t *)(g_vdso_page + OFF_HASH);
  ht[0] = NBUCKETS;
  ht[1] = NSYMS;
  uint32_t *buckets = ht + 2;
  uint32_t *chains  = buckets + NBUCKETS;
  for (uint32_t i = 1; i < NSYMS; i++) {
    uint32_t b = vdso_elf_hash(sym_names[i]) % NBUCKETS;
    chains[i] = buckets[b];
    buckets[b] = i;
  }

  /* Build .gnu.version (DT_VERSYM): version index 2 ("LINUX_2.6") for all. */
  uint16_t *vsym = (uint16_t *)(g_vdso_page + OFF_VERSYM);
  vsym[0] = 0u;
  for (uint32_t i = 1; i < NSYMS; i++) vsym[i] = 2u;

  /* Build .gnu.version_d (DT_VERDEF): 1=linux-vdso.so.1 (BASE), 2=LINUX_2.6. */
  struct vdso_verdef *vd1 = (struct vdso_verdef *)(g_vdso_page + OFF_VERDEF);
  struct vdso_verdaux *va1 = (struct vdso_verdaux *)(g_vdso_page + OFF_VERDEF + 20u);
  *vd1 = (struct vdso_verdef){
    1u, 1u /* VER_FLG_BASE */, 1u, 1u, vdso_elf_hash("linux-vdso.so.1"), 20u, 32u
  };
  *va1 = (struct vdso_verdaux){ off_soname, 0u };

  struct vdso_verdef *vd2 = (struct vdso_verdef *)(g_vdso_page + OFF_VERDEF + 32u);
  struct vdso_verdaux *va2 = (struct vdso_verdaux *)(g_vdso_page + OFF_VERDEF + 52u);
  *vd2 = (struct vdso_verdef){
    1u, 0u, 2u, 1u, vdso_elf_hash("LINUX_2.6"), 20u, 0u
  };
  *va2 = (struct vdso_verdaux){ off_ver26, 0u };

  /* Build .dynamic (10 entries including DT_NULL). */
  struct vdso_dyn64 *dyn = (struct vdso_dyn64 *)(g_vdso_page + OFF_DYN);
  dyn[0] = (struct vdso_dyn64){ 14,          off_soname }; /* DT_SONAME */
  dyn[1] = (struct vdso_dyn64){ 4,           OFF_HASH   }; /* DT_HASH */
  dyn[2] = (struct vdso_dyn64){ 5,           OFF_STRTAB }; /* DT_STRTAB */
  dyn[3] = (struct vdso_dyn64){ 6,           OFF_SYMTAB }; /* DT_SYMTAB */
  dyn[4] = (struct vdso_dyn64){ 10,          spos       }; /* DT_STRSZ */
  dyn[5] = (struct vdso_dyn64){ 11,          24u        }; /* DT_SYMENT */
  dyn[6] = (struct vdso_dyn64){ 0x6ffffff0L, OFF_VERSYM }; /* DT_VERSYM */
  dyn[7] = (struct vdso_dyn64){ 0x6ffffffcL, OFF_VERDEF }; /* DT_VERDEF */
  dyn[8] = (struct vdso_dyn64){ 0x6ffffffdL, 2u         }; /* DT_VERDEFNUM */
  dyn[9] = (struct vdso_dyn64){ 0,           0u         }; /* DT_NULL */

  /* Build Elf64_Ehdr and Elf64_Phdr[2] (PT_LOAD + PT_DYNAMIC). */
  struct vdso_ehdr64 *eh = (struct vdso_ehdr64 *)g_vdso_page;
  eh->e_ident[0] = 0x7Fu; eh->e_ident[1] = 'E'; eh->e_ident[2] = 'L'; eh->e_ident[3] = 'F';
  eh->e_ident[4] = 2u; /* ELFCLASS64 */
  eh->e_ident[5] = 1u; /* ELFDATA2LSB */
  eh->e_ident[6] = 1u; /* EV_CURRENT */
  eh->e_type      = 3u;  /* ET_DYN */
  eh->e_machine   = 62u; /* EM_X86_64 */
  eh->e_version   = 1u;
  eh->e_phoff     = 64u;
  eh->e_ehsize    = 64u;
  eh->e_phentsize = 56u;
  eh->e_phnum     = 2u;

  struct vdso_phdr64 *ph = (struct vdso_phdr64 *)(g_vdso_page + 64u);
  ph[0] = (struct vdso_phdr64){ 1u /* PT_LOAD */,    5u /* R|X */, 0u,      0u,      0u,      4096u, 4096u, 4096u };
  ph[1] = (struct vdso_phdr64){ 2u /* PT_DYNAMIC */, 4u /* R */,   OFF_DYN, OFF_DYN, OFF_DYN, 160u,  160u,  8u    };

  __atomic_store_n(&g_vdso_built, 1, __ATOMIC_RELEASE);
}

void x64_vdso_update_tsc(uint64_t mul) {
  struct ho_vvar_data *vv = (struct ho_vvar_data *)g_vvar_page;
  vv->tsc_ns_mul = mul;
  __atomic_store_n(&vv->valid, mul ? 1ULL : 0ULL, __ATOMIC_RELEASE);
}

void x64_vdso_update_rt(uint64_t rt_base_ms) {
  struct ho_vvar_data *vv = (struct ho_vvar_data *)g_vvar_page;
  vv->rt_offset_ns = rt_base_ms * 1000000ULL;
  __atomic_store_n(&vv->rt_valid, 1ULL, __ATOMIC_RELEASE);
}

int x64_vdso_get_pages(uint64_t *vvar_pa, uint64_t *vdso_pa) {
  x64_vdso_build();
  if (!__atomic_load_n(&g_vdso_built, __ATOMIC_ACQUIRE))
    return 0;
  if (vvar_pa) *vvar_pa = kimg_pa(g_vvar_page);
  if (vdso_pa) *vdso_pa = kimg_pa(g_vdso_page);
  return 1;
}
