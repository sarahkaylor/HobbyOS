#include "gic.h"
#include "process.h"
#include "arch/cpu.h"
#include "kmem.h"

static volatile uint32_t current_vector[MAX_CPUS];
static volatile int x2apic_enabled = 0;
static int x2apic_logged = 0;

#define IA32_APIC_BASE_MSR 0x1Bu
#define IA32_APIC_BASE_EN  (1ULL << 11)
#define IA32_APIC_BASE_EXT (1ULL << 10)
#define X2APIC_MSR_BASE    0x800u
#define X2APIC_MSR_ID      0x802u
#define X2APIC_MSR_EOI     0x80Bu
#define X2APIC_MSR_ICR     0x830u
#define LAPIC_MMIO_BASE    0xFEE00000ULL
#define MSR_KVM_PV_EOI_EN  0x4b564d04u
#define KVM_FEATURE_PV_EOI (1u << 6)

/* Per-CPU KVM PV-EOI shared state (cache-line isolated to prevent cross-CPU
 * bouncing; 4B+ aligned normal RAM physical address written to MSR). */
static struct {
  volatile uint32_t word;
  uint8_t enabled;
  uint64_t fast;
  uint64_t slow;
} __attribute__((aligned(64))) kvm_pv_eoi_cpu[MAX_CPUS];

static volatile int kvm_pv_eoi_supported = -1;
static int kvm_pv_eoi_logged = 0;

static int cpu_has_kvm_pv_eoi(void) {
  uint32_t a, b, c, d;
  __asm__ volatile("cpuid"
                   : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                   : "a"(0x40000000u), "c"(0u));
  if (b != 0x4b4d564bu || c != 0x564b4d56u || d != 0x4du || a < 0x40000001u)
    return 0;
  __asm__ volatile("cpuid"
                   : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                   : "a"(0x40000001u), "c"(0u));
  return (a & KVM_FEATURE_PV_EOI) != 0;
}

static inline uint64_t apic_rdmsr(uint32_t msr) {
  uint32_t lo, hi;
  __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
  return ((uint64_t)hi << 32) | lo;
}

static inline void apic_wrmsr(uint32_t msr, uint64_t val) {
  __asm__ volatile("wrmsr" : : "a"((uint32_t)val), "d"((uint32_t)(val >> 32)),
                   "c"(msr) : "memory");
}

static int cpu_has_x2apic(void) {
  uint32_t a = 1, b = 0, c = 0, d = 0;
  __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
  return (c & (1u << 21)) != 0;
}

int lapic_is_x2apic(void) {
  return x2apic_enabled;
}

uint32_t lapic_read(uint32_t reg_off) {
  if (__builtin_expect(x2apic_enabled, 1)) {
    return (uint32_t)apic_rdmsr(X2APIC_MSR_BASE + (reg_off >> 4));
  }
  return *(volatile uint32_t *)phys_to_virt(LAPIC_MMIO_BASE + reg_off);
}

void lapic_write(uint32_t reg_off, uint32_t val) {
  if (__builtin_expect(x2apic_enabled, 1)) {
    apic_wrmsr(X2APIC_MSR_BASE + (reg_off >> 4), (uint64_t)val);
    return;
  }
  *(volatile uint32_t *)phys_to_virt(LAPIC_MMIO_BASE + reg_off) = val;
}

uint32_t lapic_get_id(void) {
  if (__builtin_expect(x2apic_enabled, 1)) {
    return (uint32_t)apic_rdmsr(X2APIC_MSR_ID);
  }
  return (*(volatile uint32_t *)phys_to_virt(LAPIC_MMIO_BASE + 0x20u)) >> 24;
}

void lapic_send_eoi(void) {
  uint32_t c = get_cpuid();
  if (__builtin_expect(c < MAX_CPUS && kvm_pv_eoi_cpu[c].enabled, 1)) {
    uint8_t old_bit = 0;
    __asm__ volatile("lock btrl $0, %1; setc %0"
                     : "=q"(old_bit), "+m"(kvm_pv_eoi_cpu[c].word)
                     :
                     : "cc", "memory");
    if (old_bit) {
      kvm_pv_eoi_cpu[c].fast++;
      return;
    }
    kvm_pv_eoi_cpu[c].slow++;
  }
  if (__builtin_expect(x2apic_enabled, 1)) {
    apic_wrmsr(X2APIC_MSR_EOI, 0ULL);
    return;
  }
  *(volatile uint32_t *)phys_to_virt(LAPIC_MMIO_BASE + 0xB0u) = 0;
}

void kvm_pv_eoi_stats_drain(uint64_t *fast_out, uint64_t *slow_out) {
  static uint64_t prev_fast, prev_slow;
  uint64_t tf = 0, ts = 0;
  for (uint32_t c = 0; c < MAX_CPUS; c++) {
    tf += __atomic_load_n(&kvm_pv_eoi_cpu[c].fast, __ATOMIC_RELAXED);
    ts += __atomic_load_n(&kvm_pv_eoi_cpu[c].slow, __ATOMIC_RELAXED);
  }
  if (fast_out) *fast_out = tf - prev_fast;
  if (slow_out) *slow_out = ts - prev_slow;
  prev_fast = tf;
  prev_slow = ts;
}

void lapic_send_ipi(uint32_t dest_apic_id, uint32_t icr_lo) {
  if (__builtin_expect(x2apic_enabled, 1)) {
    /* Intel SDM Vol 3A §10.12.9: WRMSR to IA32_X2APIC_ICR is not serializing
     * with respect to prior memory stores; fence before sending the IPI, and
     * clear reserved bits 12/13 that legacy xAPIC callers may have set. */
    uint32_t clean_lo = icr_lo & ~((1u << 12) | (1u << 13));
    __asm__ volatile("mfence; lfence" ::: "memory");
    apic_wrmsr(X2APIC_MSR_ICR, ((uint64_t)dest_apic_id << 32) | (uint64_t)clean_lo);
    return;
  }
  volatile uint32_t *mm_hi = (volatile uint32_t *)phys_to_virt(LAPIC_MMIO_BASE + 0x310u);
  volatile uint32_t *mm_lo = (volatile uint32_t *)phys_to_virt(LAPIC_MMIO_BASE + 0x300u);
  uint64_t rf;
  __asm__ volatile("pushfq; popq %0; cli" : "=r"(rf) : : "memory");
  for (int i = 0; i < 100000; i++) {
    if ((*mm_lo & (1u << 12)) == 0) break;
    __asm__ volatile("pause" ::: "memory");
  }
  *mm_hi = dest_apic_id << 24;
  *mm_lo = icr_lo;
  for (int i = 0; i < 200000; i++) {
    if ((*mm_lo & (1u << 12)) == 0) break;
    __asm__ volatile("pause" ::: "memory");
  }
  if (rf & 0x200u) __asm__ volatile("sti" ::: "memory");
}

void lapic_send_ipi_all_excl_self(uint32_t vector) {
  uint32_t icr_lo = 0x000C0000u | (vector & 0xFFu);
  if (__builtin_expect(x2apic_enabled, 1)) {
    __asm__ volatile("mfence; lfence" ::: "memory");
    apic_wrmsr(X2APIC_MSR_ICR, (uint64_t)icr_lo);
    return;
  }
  *(volatile uint32_t *)phys_to_virt(LAPIC_MMIO_BASE + 0x300u) = icr_lo;
}

static inline void outb(uint16_t port, uint8_t val) {
  __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port) {
  uint8_t ret;
  __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
  return ret;
}

/**
 * Remaps the 8259 PIC (Programmable Interrupt Controller) to steer IRQs 0-15 to vectors 32-47.
 */
void pic_init(void) {
  // ICW1: Init, Expect ICW4 (0x11)
  outb(0x20, 0x11);
  outb(0xA0, 0x11);

  // ICW2: Vector offsets (Master = 32, Slave = 40)
  outb(0x21, 32);
  outb(0xA1, 40);

  // ICW3: Cascade info (Master has slave on IRQ2, Slave has cascade identity 2)
  outb(0x21, 0x04);
  outb(0xA1, 0x02);

  // ICW4: 8086 mode (0x01)
  outb(0x21, 0x01);
  outb(0xA1, 0x01);

  // Mask all interrupts by default (0xFF)
  outb(0x21, 0xFF);
  outb(0xA1, 0xFF);
}

/**
 * CPU-local interrupt initialization.
 * The legacy PIC handles global IRQ delivery, but each core must also
 * software-enable its own LAPIC: the reschedule IPI (vector 0x81) and the
 * per-core LVT timer are LAPIC-delivered, and a disabled LAPIC records
 * them as pending in IRR forever without ever injecting them.
 */
void gic_init_cpu(void) {
  if (cpu_has_x2apic()) {
    uint64_t base = apic_rdmsr(IA32_APIC_BASE_MSR);
    if (!(base & IA32_APIC_BASE_EN)) {
      base |= IA32_APIC_BASE_EN;
      apic_wrmsr(IA32_APIC_BASE_MSR, base);
    }
    if (!(base & IA32_APIC_BASE_EXT)) {
      base |= IA32_APIC_BASE_EXT;
      apic_wrmsr(IA32_APIC_BASE_MSR, base);
    }
    x2apic_enabled = 1;
  }
  if (!x2apic_logged) {
    x2apic_logged = 1;
    extern void uart_puts(const char *s);
    uart_puts(x2apic_enabled ? "[APIC] x2APIC enabled (CPUID.01H:ECX[21]=1)\n"
                             : "[APIC] xAPIC MMIO mode (no x2APIC CPUID)\n");
  }
  // Keep the spurious-interrupt vector at 0xFF and set the APIC software
  // enable bit so IPI and LVT-timer delivery actually reaches this core.
  uint32_t svr = lapic_read(0xF0u);
  lapic_write(0xF0u, (svr & ~0xFFu) | 0xFFu | 0x100u);

  if (kvm_pv_eoi_supported < 0)
    kvm_pv_eoi_supported = cpu_has_kvm_pv_eoi();
  if (!kvm_pv_eoi_logged) {
    kvm_pv_eoi_logged = 1;
    if (kvm_pv_eoi_supported) {
      extern void uart_puts(const char *s);
      uart_puts("[KVM] PV-EOI enabled (CPUID.40000001H:EAX[6]=1)\n");
    }
  }
  if (kvm_pv_eoi_supported) {
    uint32_t c = get_cpuid();
    if (c < MAX_CPUS) {
      kvm_pv_eoi_cpu[c].word = 0;
      uint64_t pa = kimg_pa(&kvm_pv_eoi_cpu[c].word);
      apic_wrmsr(MSR_KVM_PV_EOI_EN, (pa & ~3ULL) | 1ULL);
      kvm_pv_eoi_cpu[c].enabled = 1;
    }
  }
}

/**
 * Initializes the interrupt controller mapping interface.
 * Mirrors the ARM layout: the distributor init also brings up the
 * local (BSP) CPU interface so the boot core can receive LAPIC vectors.
 */
void gic_init(void) {
  pic_init();
  gic_init_cpu();
}

/**
 * Unmasks a specific IRQ.
 * In HobbyOS, the ARM timer interrupt uses ID 30. We map this to PIT IRQ 0.
 */
void gic_enable_interrupt(uint32_t intid) {
  if (intid == 30) {
    // Unmask IRQ 0 (PIT timer)
    uint8_t mask = inb(0x21);
    mask &= ~(1 << 0);
    outb(0x21, mask);
  } else if (intid == 33) {
    // Keyboard (IRQ 1 / Vector 33)
    uint8_t mask = inb(0x21);
    mask &= ~(1 << 1);
    outb(0x21, mask);
  } else if (intid == 44) {
    // Mouse (IRQ 12 / Vector 44)
    // Also ensure IRQ 2 (cascade) is unmasked on Master
    uint8_t master_mask = inb(0x21);
    master_mask &= ~(1 << 2);
    outb(0x21, master_mask);

    uint8_t slave_mask = inb(0xA1);
    slave_mask &= ~(1 << 4);
    outb(0xA1, slave_mask);
  } else if (intid >= 32 && intid <= 47) {
    // Generic PIC IRQ unmask
    uint32_t irq_num = intid - 32;
    if (irq_num < 8) {
      uint8_t mask = inb(0x21);
      mask &= ~(1 << irq_num);
      outb(0x21, mask);
    } else {
      // Unmask cascade IRQ 2 on Master PIC
      uint8_t master_mask = inb(0x21);
      master_mask &= ~(1 << 2);
      outb(0x21, master_mask);

      // Unmask on Slave PIC
      uint8_t slave_mask = inb(0xA1);
      slave_mask &= ~(1 << (irq_num - 8));
      outb(0xA1, slave_mask);
    }
  }
}

/**
 * Sets the active vector for the current CPU core.
 * Called by the assembly exception handler in trap.c.
 */
void gic_set_current_vector(uint32_t cpu, uint32_t vector) {
  /* C1-k7: one line for all CPUs; store only on a change (a run of
     syscalls on one CPU keeps 0x80). */
  if (cpu < MAX_CPUS && current_vector[cpu] != vector) {
    current_vector[cpu] = vector;
  }
}

/**
 * Acknowledges the pending interrupt.
 * Maps PIT timer vector 32 to ARM tick ID 30 for complete driver compatibility.
 */
uint32_t gic_acknowledge_interrupt(void) {
  uint32_t cpu = get_cpuid();
  uint32_t vec = current_vector[cpu];

  if (vec == 32) {
    return 30; // Map PIT timer to ARM timer ID 30
  }
  return vec;
}

/**
 * Sends End of Interrupt (EOI) to the PIC.
 */
void gic_end_interrupt(uint32_t intid) {
  // If intid was mapped from vector 32 (PIT)
  if (intid == 30) {
    outb(0x20, 0x20); // Send EOI to Master PIC
    return;
  }

  uint32_t cpu = get_cpuid();
  uint32_t vec = current_vector[cpu];
  if (vec < 32 || vec > 47)
    return;

  // If vector is on Slave PIC (IRQs 8-15 are vectors 40-47)
  if (vec >= 40) {
    outb(0xA0, 0x20); // Send EOI to Slave
  }
  outb(0x20, 0x20);     // Send EOI to Master
}
