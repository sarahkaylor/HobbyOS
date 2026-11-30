#include "lock.h"
#include "process.h"
#include "arch/cpu.h"
#include "kmem.h"
#include "gic.h"

extern uint64_t smp_temp_stack;
extern uint64_t smp_temp_cpu;
extern uint8_t __stack_top;

extern void uart_puts(const char* s);
extern void print_int(int val);

volatile int smp_core_ready = 0;

static inline void smp_outw(uint16_t port, uint16_t val) {
  __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t smp_inb(uint16_t port) {
  uint8_t v;
  __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
  return v;
}

static int smp_fwcfg_nb_cpus(void) {
  smp_outw(0x510, 0x0000);
  uint8_t sig[4];
  for (int i = 0; i < 4; i++)
    sig[i] = smp_inb(0x511);
  if (sig[0] != 'Q' || sig[1] != 'E' || sig[2] != 'M' || sig[3] != 'U')
    return MAX_CPUS;
  smp_outw(0x510, 0x0005); /* FW_CFG_NB_CPUS */
  uint16_t lo = smp_inb(0x511);
  uint16_t hi = smp_inb(0x511);
  int nb = (int)(lo | (hi << 8));
  if (nb < 1 || nb > MAX_CPUS)
    return MAX_CPUS;
  return nb;
}

/**
 * Initializes and powers on secondary CPU cores using standard Local APIC IPIs.
 */
void smp_init(void) {
  int acked = 1; /* C1-k6: this core plus every AP that acknowledges */
  int target_cpus = smp_fwcfg_nb_cpus();
  uart_puts("[KERNEL] Activating secondary cores via LAPIC IPIs...\n");

  // Copy trampoline code to physical address 0x7000
  extern uint8_t trampoline_start[];
  extern uint8_t trampoline_end[];
  uint8_t *dest = (uint8_t*)phys_to_virt(0x7000);
  uint8_t *src = trampoline_start;
  uint32_t len = (uint32_t)(trampoline_end - trampoline_start);

  uart_puts("[KERNEL] smp_init: copying trampoline code...\n");
  for (uint32_t i = 0; i < len; i++) {
    dest[i] = src[i];
  }
  uart_puts("[KERNEL] smp_init: trampoline copied.\n");

  for (int i = 1; i < target_cpus; i++) {
    smp_core_ready = 0;
    // Set stack pointer for the target core: __stack_top - (i * 64KB)
    smp_temp_stack = (uint64_t)&__stack_top - (i * 65536);
    smp_temp_cpu = i;

    uart_puts("[KERNEL] smp_init: Sending INIT IPI to core ");
    print_int(i);
    uart_puts("...\n");

    // Send INIT IPI to target CPU core i (x2APIC or xAPIC via lapic_send_ipi)
    lapic_send_ipi((uint32_t)i, 0x00004500u); // Trigger INIT, Level Assert

    uart_puts("[KERNEL] smp_init: Waiting after INIT IPI...\n");
    // Wait ~10ms for core to receive INIT
    for (volatile int d = 0; d < 5000000; d++);

    uart_puts("[KERNEL] smp_init: Sending STARTUP IPI...\n");
    // Send STARTUP IPI with vector 0x07 (targeting physical 0x7000)
    lapic_send_ipi((uint32_t)i, 0x00000607u); // Vector 0x07 -> 0x7000

    uart_puts("[KERNEL] smp_init: Waiting for core to acknowledge...\n");
    // Wait until the secondary core has safely booted and copied parameters
    volatile int timeout = 50000000;
    while (!smp_core_ready && timeout > 0) {
      timeout--;
      __asm__ volatile("pause" ::: "memory");
    }

    uart_puts("[KERNEL] Core ");
    print_int(i);
    if (smp_core_ready) {
      uart_puts(" power-on acknowledged.\n");
      acked++;
    } else {
      uart_puts(" power-on timeout!\n");
    }
  }
  /* C1-k6: get_cpuid() switches to its one-load path once this many CPUs
     have set GS_BASE (an AP acknowledges before its per-CPU init). */
  extern volatile uint32_t x64_gs_expected;
  x64_gs_expected = (uint32_t)acked;
}
