#include "timer.h"
#include <stdint.h>

// The ARM Generic Timer tick value for ~10ms scheduling quantum.
// Computed at init time from CNTFRQ_EL0.
static uint64_t timer_tick_value;

/**
 * Initializes the ARM Generic Virtual Timer (CNTV_*, PPI 27).
 * Uses the virtual timer/counter rather than CNTP_* (PPI 30) because Apple
 * Silicon Hypervisor.framework (-accel hvf) only exposes the EL1 virtual timer
 * (CNTP_TVAL_EL0 traps with EC=0), while QEMU TCG, KVM, and real hardware all
 * support the virtual timer natively with zero VM-exit overhead on CNTVCT_EL0.
 * Configures the timer for a 10ms periodic interrupt based on CNTFRQ_EL0.
 */
void timer_init(void) {
  // Read the timer frequency (62.5 MHz on TCG, 24 MHz on Apple Silicon HVF)
  uint64_t freq;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));

  // Set ~10ms quantum: freq / 100
  timer_tick_value = freq / 100;

  // Load the virtual timer countdown value
  __asm__ volatile("msr cntv_tval_el0, %0" : : "r"(timer_tick_value));

  // Enable the virtual timer (CNTV_CTL_EL0):
  //   bit 0 (ENABLE) = 1
  //   bit 1 (IMASK)  = 0 (don't mask the interrupt)
  uint64_t ctl = 1;
  __asm__ volatile("msr cntv_ctl_el0, %0" : : "r"(ctl));

#ifndef KERNEL_MODE_UNIT_TEST
  // Unmask GIC virtual timer interrupt PPI (INTID 27) locally
  extern void gic_enable_interrupt(uint32_t intid);
  gic_enable_interrupt(27);
#endif
}

/**
 * Reloads the timer's countdown register for the next periodic tick.
 */
void timer_reload(void) {
  // Reset the countdown for the next tick
  __asm__ volatile("msr cntv_tval_el0, %0" : : "r"(timer_tick_value));
  {
    extern void net_timer_tick(void);
    extern uint32_t get_cpuid(void);
    if (get_cpuid() == 0)
      net_timer_tick();
  }
}

/**
 * Gets the current system uptime in milliseconds based on the ARM Generic Timer.
 */
uint64_t timer_get_ms(void) {
  uint64_t count, freq;
  // Read the virtual count (cntvct_el0) and frequency (cntfrq_el0)
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(count));
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));

  // Prevent division by zero just in case
  if (freq == 0) return 0;

  uint64_t sec = count / freq;
  uint64_t rem = count % freq;
  return sec * 1000ULL + (rem * 1000ULL) / freq;
}

/**
 * Microsecond uptime from the same counter, for callers that measure RTT
 * (nfs.c rpc_call does).  x64 has had timer_get_us for that reason; ARM only
 * had the millisecond form, which left the symbol undefined at link.
 */
uint64_t timer_get_us(void) {
  uint64_t count, freq;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(count));
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
  if (freq == 0) return 0;
  uint64_t sec = count / freq;
  uint64_t rem = count % freq;
  return sec * 1000000ULL + (rem * 1000000ULL) / freq;
}

/* No host steal accounting on ARM: cntpct_el0 is the physical counter of a
 * guest that owns its vCPUs (TCG here has no scheduler to be preempted by
 * that would report it), so the wall clock IS execution time and the lock
 * audit subtracts nothing.  See timer.h. */
uint64_t timer_steal_us(void) { return 0; }
