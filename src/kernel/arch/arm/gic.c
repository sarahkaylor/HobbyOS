#include "gic.h"
#include "process.h"

// Distributor Registers (shared layout on QEMU virt for v2 and v3)
#define GICD_CTLR         0x000
#define GICD_TYPER        0x004
#define GICD_IGROUPR(n)   (0x080 + (n) * 4)
#define GICD_ISENABLER(n) (0x100 + (n) * 4)
#define GICD_IPRIORITYR(n) (0x400 + (n) * 4)
#define GICD_ITARGETSR(n) (0x800 + (n) * 4)   // v2 only (per-SPI routing)
#define GICD_IROUTER(n)   (0x6000 + (n) * 8)  // v3 only (64-bit per-SPI routing)
#define GICD_PIDR2_V2     0xFE8               // GICv2 ArchRev nibble: 2
#define GICD_PIDR2_V3     0xFFE8              // GICv3 ArchRev nibble: 3/4

// CPU Interface Registers (v2, MMIO at GICC_BASE)
#define GICC_CTLR         0x0000
#define GICC_PMR          0x0004
#define GICC_IAR          0x000C
#define GICC_EOIR         0x0010

// v3 redistributor: each PE owns two consecutive 64KB frames starting at
// GICR_BASE.  Per ARM GICv3 spec (IHI 0069):
//   Frame 0 (RD_base,  +0x00000): GICR_CTLR, GICR_TYPER (64-bit), GICR_WAKER
//   Frame 1 (SGI_base, +0x10000): GICR_IGROUPR0, GICR_ISENABLER0, GICR_IPRIORITYR
#define GICR_RD_CTLR      0x0000
#define GICR_RD_TYPER     0x0008
#define GICR_RD_WAKER     0x0014
#define GICR_SGI_OFF      0x10000
#define GICR_IGROUPR0     0x0080
#define GICR_ISENABLER0   0x0100
#define GICR_IPRIORITYR(n) (0x0400 + (n) * 4)

static int gic_is_v3 = 0;

/* Non-writeback MMIO accessors (Linux arch/arm64/include/asm/io.h rule):
   clang -O2 otherwise unrolls volatile loops into post-indexed `str ..., [x], #imm`,
   which sets ESR_EL2.ISV=0 and aborts QEMU HVF's MMIO trap decoder. */
static inline void mmio_w32(uint64_t addr, uint32_t val) {
  __asm__ volatile("str %w0, [%1]" : : "r"(val), "r"(addr) : "memory");
}
static inline uint32_t mmio_r32(uint64_t addr) {
  uint32_t val;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
  return val;
}
static inline void mmio_w64(uint64_t addr, uint64_t val) {
  __asm__ volatile("str %0, [%1]" : : "r"(val), "r"(addr) : "memory");
}
static inline uint64_t mmio_r64(uint64_t addr) {
  uint64_t val;
  __asm__ volatile("ldr %0, [%1]" : "=r"(val) : "r"(addr) : "memory");
  return val;
}

static inline void gicd_write32(uint32_t offset, uint32_t val) {
  mmio_w32((uint64_t)GICD_BASE + offset, val);
}

static inline uint32_t gicd_read32(uint32_t offset) {
  return mmio_r32((uint64_t)GICD_BASE + offset);
}

static inline void gicd_write64(uint32_t offset, uint64_t val) {
  mmio_w64((uint64_t)GICD_BASE + offset, val);
}

static inline void gicc_write32(uint32_t offset, uint32_t val) {
  mmio_w32((uint64_t)GICC_BASE + offset, val);
}

static inline uint32_t gicc_read32(uint32_t offset) {
  return mmio_r32((uint64_t)GICC_BASE + offset);
}

/* GICv3 CPU-interface system registers (group 1).  Opcode-encoded forms so
   the assembler does not need sysreg aliases. */
static inline void icc_sre_enable(void) {
  uint64_t v;
  __asm__ volatile("mrs %0, s3_0_c12_c12_5" : "=r"(v)); // ICC_SRE_EL1
  v |= 1ULL;
  __asm__ volatile("msr s3_0_c12_c12_5, %0\nisb" : : "r"(v));
}

static inline uint32_t icc_iar1(void) {
  uint64_t v;
  __asm__ volatile("mrs %0, s3_0_c12_c12_0" : "=r"(v)); // ICC_IAR1_EL1
  return (uint32_t)(v & 0xFFFFFF);
}

static inline void icc_eoir1(uint32_t intid) {
  __asm__ volatile("msr s3_0_c12_c12_1, %0" : : "r"((uint64_t)intid)); // ICC_EOIR1_EL1
}

static inline void icc_pmr(uint32_t priority) {
  __asm__ volatile("msr s3_0_c4_c6_0, %0" : : "r"((uint64_t)priority)); // ICC_PMR_EL1
}

static inline void icc_bpr1(uint32_t bpr) {
  __asm__ volatile("msr s3_0_c12_c12_3, %0" : : "r"((uint64_t)bpr)); // ICC_BPR1_EL1
}

static inline void icc_grp1_enable(void) {
  __asm__ volatile("msr s3_0_c12_c12_7, %0\nisb" : : "r"(1ULL)); // ICC_IGRPEN1_EL1
}

/* Find this PE's redistributor RD_base by walking GICR_TYPER (64-bit at +0x8). */
static uint64_t gicr_base_for_cpu(void) {
  uint32_t cpu = get_cpuid();
  for (uint64_t base = GICR_BASE; base < GICR_BASE + 0x200000; base += 0x20000) {
    uint64_t typer = mmio_r64(base + GICR_RD_TYPER);
    uint32_t aff0 = (uint32_t)((typer >> 32) & 0xFF);
    if (aff0 == cpu)
      return base;
    if (typer & (1ULL << 4)) /* Last redistributor in frame */
      break;
  }
  return GICR_BASE + (uint64_t)cpu * 0x20000;
}

static void gicd_wait_rwp(void) {
  for (int i = 0; i < 1000000; i++) {
    if (!(gicd_read32(GICD_CTLR) & (1U << 31)))
      break;
  }
}

/**
 * Detects and initializes the GIC Distributor.
 * GICv2 and GICv3 share the distributor MMIO window but differ in routing:
 * v2 uses ITARGETSR, v3 uses per-PE redistributors, Group 1 NS, and IROUTER.
 */
void gic_init_distributor(void) {
  /* Check GICv2 PIDR2 (+0xFE8, within the 4KB v2 window) BEFORE touching the
     v3 PIDR2 (+0xFFE8): GICv2's distributor MMIO window ends at +0xFFF, so
     reading +0xFFE8 on a GICv2 machine faults with an external abort. On
     GICv3, +0xFE8 is RES0 (rev_v2 == 0). */
  uint32_t pidr2_v2 = gicd_read32(GICD_PIDR2_V2);
  uint32_t rev_v2 = (pidr2_v2 >> 4) & 0xF;

  gicd_write32(GICD_CTLR, 0);
  uint32_t typer_det = gicd_read32(GICD_TYPER);
  if (rev_v2 == 2) {
    gic_is_v3 = 0;
  } else {
    uint32_t pidr2_v3 = gicd_read32(GICD_PIDR2_V3);
    uint32_t rev_v3 = (pidr2_v3 >> 4) & 0xF;
    if (rev_v3 == 3 || rev_v3 == 4) {
      gic_is_v3 = 1;
    } else {
      gic_is_v3 = (typer_det >> 24) != 0;
    }
  }

  if (gic_is_v3)
    gicd_wait_rwp();

  uint32_t typer = gicd_read32(GICD_TYPER);
  uint32_t lines = 32 * ((typer & 0x1F) + 1);

  if (gic_is_v3) {
    // Place all SPIs in Group 1 NS so they arrive via ICC_IAR1_EL1 as IRQs
    for (uint32_t i = 32; i < lines; i += 32) {
      gicd_write32(GICD_IGROUPR(i / 32), 0xFFFFFFFFU);
    }
  } else {
    // Route all SPIs to CPU 0 (v2 only)
    for (uint32_t i = 32; i < lines; i += 4) {
      gicd_write32(GICD_ITARGETSR(i / 4), 0x01010101);
    }
  }

  // Assign generic priority 0xA0 to all SPIs (v3 SGIs/PPIs are in SGI_base)
  for (uint32_t i = gic_is_v3 ? 32 : 0; i < lines; i += 4) {
    gicd_write32(GICD_IPRIORITYR(i / 4), 0xA0A0A0A0);
  }

  if (gic_is_v3) {
    // Enable Affinity Routing (ARE_NS, bit 4) + Group 0 + Group 1 NS
    gicd_write32(GICD_CTLR, (1U << 4) | 3U);
    gicd_wait_rwp();
    // Route all SPIs to PE 0 (Aff0=0) after ARE is enabled
    for (uint32_t i = 32; i < lines; i++) {
      gicd_write64(GICD_IROUTER(i), 0ULL);
    }
  } else {
    // Enable Distributor (v2)
    gicd_write32(GICD_CTLR, 1);
  }
}

/**
 * Initializes the GIC CPU Interface for the current core.
 * v2: MMIO GICC.  v3: per-PE redistributor (RD_base + SGI_base) + ICC_* sysregs.
 */
void gic_init_cpu(void) {
  if (gic_is_v3) {
    uint64_t rd = gicr_base_for_cpu();
    uint64_t sgi = rd + GICR_SGI_OFF;

    // Wake this PE's redistributor (RD_base + GICR_RD_WAKER)
    uint32_t waker = mmio_r32(rd + GICR_RD_WAKER);
    waker &= ~(1U << 1);                 // ProcessorSleep = 0
    mmio_w32(rd + GICR_RD_WAKER, waker);
    for (int i = 0; i < 1000000; i++) {
      if (!(mmio_r32(rd + GICR_RD_WAKER) & (1U << 2)))
        break;                            // ChildrenAsleep clear
    }

    // Put all SGIs and PPIs in Group 1 NS and assign priority 0xA0
    mmio_w32(sgi + GICR_IGROUPR0, 0xFFFFFFFFU);
    for (uint32_t n = 0; n < 8; n++) {
      mmio_w32(sgi + GICR_IPRIORITYR(n), 0xA0A0A0A0U);
    }

    // CPU interface via system registers
    icc_sre_enable();
    icc_pmr(0xF0);
    icc_bpr1(0);
    icc_grp1_enable();

    /* Enable this core's private virtual timer PPI (27) in its SGI_base
       (unless unit tests keep the timer masked). */
#ifndef KERNEL_MODE_UNIT_TEST
    mmio_w32(sgi + GICR_ISENABLER0, (1U << 27));
#endif
    return;
  }

  // Allow all priority levels higher than 0xF0
  gicc_write32(GICC_PMR, 0xF0);

  // Enable CPU Interface
  gicc_write32(GICC_CTLR, 1);
}

/**
 * Global GIC initialization. Configures both distributor and the primary CPU's interface.
 */
void gic_init(void) {
  gicd_write32(GICD_CTLR, 0); // Reset distributor

  gic_init_distributor();
  gic_init_cpu();
}

/**
 * Unmasks a specific interrupt ID in the GIC.
 * v3: SGIs/PPIs live in each PE's redistributor SGI_base; SPIs in distributor.
 */
void gic_enable_interrupt(uint32_t intid) {
  if (gic_is_v3 && intid < 32) {
    uint64_t sgi = gicr_base_for_cpu() + GICR_SGI_OFF;
    mmio_w32(sgi + GICR_ISENABLER0, (1U << intid));
    return;
  }
  gicd_write32(GICD_ISENABLER(intid / 32), 1U << (intid % 32));
}

/**
 * Acknowledges a pending interrupt and returns its ID.
 */
uint32_t gic_acknowledge_interrupt(void) {
  // Reading IAR also acknowledges the interrupt in the GIC hardware
  if (gic_is_v3)
    return icc_iar1();
  return gicc_read32(GICC_IAR) & 0x3FF;
}

/**
 * Signals End Of Interrupt (EOI) to the GIC.
 */
void gic_end_interrupt(uint32_t intid) {
  if (gic_is_v3)
    icc_eoir1(intid);
  else
    gicc_write32(GICC_EOIR, intid);
}
