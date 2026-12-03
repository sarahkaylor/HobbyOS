#include <stdint.h>
#include "mmu.h"
#include "process.h"
#include "lock.h"
#include "frame.h"
#include "vm.h"

extern uint32_t get_cpuid(void);

// 4KB Table Arrays (4-level 48-bit VA: L0 -> L1 -> L2 -> L3)
uint64_t l0_table[MAX_CPUS][512] __attribute__((aligned(4096)));
uint64_t l1_table[MAX_CPUS][512] __attribute__((aligned(4096)));
static uint64_t l2_table_0[512] __attribute__((aligned(4096)));
uint64_t l2_table_1[MAX_CPUS][512] __attribute__((aligned(4096)));
/* WE1 (arm-16gib-map): identity map tables for 2..18 GiB (L1[2..17]) so a
   16 GiB guest boots (Limine loads the flat image near RAM top).  Stored as a
   contiguous 2D array so mmu_init_tables needs no pointer table in .rodata
   (flat ARM64 binary runs at a runtime slide without relocations). */
static uint64_t l2_ram_tables[16][512] __attribute__((aligned(4096)));
/* P2.2 (S2): the kernel half of a v2 root's 1-2 GiB window.  v1 roots
   keep per-CPU l2_table_1[c] (which carries the legacy user overlay);
   v2 roots share this kernel-only table instead: the 0x44000000-0x46000000
   overlay hole is left UNMAPPED so a v2 process cannot see whatever v1
   mapping the CPU last installed (design sections 1.4/1.5). */
static uint64_t l2_kernel_1[512] __attribute__((aligned(4096)));
static spinlock_t mmu_lock;

/* Detected at boot from ID_AA64MMFR0_EL1.ASIDBits[7:4]: 1 = 16-bit hardware
   ASIDs (TCR_EL1.AS=1, Apple Silicon HVF), 0 = 8-bit hardware ASIDs
   (Cortex-A53 TCG, folded modulo 255 with per-CPU root tracking). */
static int arm_asid_16bit;
static uint64_t arm_hw_asid_root[MAX_CPUS][256] __attribute__((aligned(64)));

static inline uint16_t arm_hw_asid(uint16_t asid) {
  if (arm_asid_16bit || asid == 0)
    return asid;
  return (uint16_t)(1u + ((uint32_t)(asid - 1u) % 255u));
}

int arm_mmu_asid_bits(void) { return arm_asid_16bit ? 16 : 8; }

/* P2.2 (S2): per-CPU "last context was a v2 AS" flag.  v1 overlay leaves
   are global (nG=0), so the v1<->v2 mode change needs a full local flush;
   v2->v2 switch is TTBR0 + isb only (design section 7.1). */
static uint8_t v2_live[MAX_CPUS];
/* P2.2 (S2): the root_phys this CPU is currently translating through
   (0 = kernel/host table).  Used to hand the CPU back to the kernel
   table before an AS is freed or when a CPU stops running user code. */
static uint64_t v2_active_root[MAX_CPUS];
/* H8-root: the root TTBR0 really holds, written only after the write to
   TTBR0 and its isb (v2_active_root is written before it, and cleared
   before the restore's TTBR0 write): a CPU leaving a root reads as on it
   until the change has taken effect.  One cache line per CPU (C1-k7). */
static struct { volatile uint64_t ttbr; } __attribute__((aligned(64))) arm_ttbr_pub[MAX_CPUS];
/* H8-root (ASID reuse): ASID = tgid, so a new process on a reused pid runs
   under the dead one's ASID, and a v2 -> v2 switch is TTBR0 + isb only.
   TLB and walk-cache entries a CPU still held for the old root (an
   ASID-tagged walk-cache entry is used for any root with that ASID; the
   root frame itself may even be reused) would serve the new process.
   arm_asid_gen[a] counts the roots allocated under ASID a; arm_asid_seen[c][a]
   is the generation CPU c last ran under it.  A switch to a newer generation
   flushes that ASID locally first.  Each row of arm_asid_seen is written
   only by its own CPU (768 bytes, line-aligned). */
static volatile uint32_t arm_asid_gen[MAX_PROCESSES];
static uint32_t arm_asid_seen[MAX_CPUS][MAX_PROCESSES] __attribute__((aligned(64)));

#define MAIR_DEVICE_nGnRnE  0x00
#define MAIR_NORMAL_WB      0xFF  // Normal Inner/Outer Write-Back RW-Allocate (required for HVF exclusives + speed)

#define PT_MEM_DEVICE       0
#define PT_MEM_NORMAL       1

#define PT_SH_IS            (0b11ULL << 8) // Inner Shareable (required for exclusives + SMP coherency)
#define PT_KERNEL_RW        (0b00 << 6) // AP[2:1] Kernel Read/Write, User No Access
#define PT_USER_RW          (0b01 << 6) // AP[2:1] User Read/Write, Kernel Read/Write

// Level 2 Block Descriptor (2MB) limits
// 512 entries * 2MB = 1GB of mapped physical space

/**
 * Initializes the ARM64 page tables for the kernel and user space.
 * Sets up a two-level translation scheme (L1 and L2) with 2MB block descriptors.
 * Configures kernel identity mappings and initial user-space layout.
 */
void mmu_init_tables(void) {
  spinlock_init(&mmu_lock);
  // 2. Clear tables
  for (int c = 0; c < MAX_CPUS; c++) {
    for (int i = 0; i < 512; i++) {
      l0_table[c][i] = 0;
      l1_table[c][i] = 0;
      l2_table_1[c][i] = 0;
    }
    // 3. Link L0 -> L1 -> L2 Tables
    // Descriptor type: 0b11 (Table)
    l0_table[c][0] = ((uint64_t)&l1_table[c]) | 0b11;
    l1_table[c][0] = ((uint64_t)&l2_table_0) | 0b11;
    l1_table[c][1] = ((uint64_t)&l2_table_1[c]) | 0b11;
    for (int t = 0; t < 16; t++) {
      l1_table[c][2 + t] = ((uint64_t)&l2_ram_tables[t]) | 0b11;
    }
  }

  for (int i = 0; i < 512; i++) {
    l2_table_0[i] = 0;
  }

  // 4. Populate L2 Tables
  // L2 Table 0 covers KERNEL_START - KERNEL_END (1GB)
  // Each L2 entry covers 2MB (Level 2 Block Descriptor)
  for (int i = 0; i < 512; i++) {
    uint64_t addr = (uint64_t)i * 0x200000; // 2MB blocks
    uint64_t attr = (PT_MEM_DEVICE << 2) | PT_KERNEL_RW | (1 << 10) | 0b01;
    attr |= (1ULL << 54) | (1ULL << 53); // UXN and PXN
    l2_table_0[i] = addr | attr;
  }

  // Populate L2 Table 2..17 (2GB - 18GB) as Normal WB Inner-Shareable
  for (int t = 0; t < 16; t++) {
    uint64_t base = 0x80000000ULL + (uint64_t)t * 0x40000000ULL;
    for (int i = 0; i < 512; i++) {
      uint64_t addr = base + (uint64_t)i * 0x200000;
      uint64_t attr = (PT_MEM_NORMAL << 2) | PT_KERNEL_RW | PT_SH_IS | (1 << 10) | 0b01;
      attr |= (1ULL << 54); // UXN=1
      l2_ram_tables[t][i] = addr | attr;
    }
  }

  // L2 Table 1 covers USER_START - 0x7FFFFFFF (RAM, 1GB)
  for (int i = 0; i < 512; i++) {
    uint64_t addr = USER_START + (uint64_t)i * 0x200000;
    uint64_t attr = (PT_MEM_DEVICE << 2) | PT_KERNEL_RW | (1 << 10) | 0b01;

    // Map up to 1GB as normal RAM if it's within the USER range
    if (addr >= USER_START && addr <= 0x7FFFFFFF) {
      attr = (PT_MEM_NORMAL << 2) | PT_SH_IS | (1 << 10) | 0b01;

      if (addr >= USER_VIRT_BASE && addr <= (USER_VIRT_BASE + USER_REGION_SIZE - 1)) {
        // User space: RW for user, no access for kernel
        attr |= (0b01ULL << 6); // AP[2:1] = 01 (User RW, Kernel RW)
        attr |= (1ULL << 53);   // PXN=1 (Privileged Execute Never)
        // UXN=0 (Unprivileged Execute allowed)
      } else {
        // Kernel space: RW for kernel, no access for user
        attr |= (0b00ULL << 6); // AP[2:1] = 00 (Kernel RW, User None)
        // PXN=0 so kernel can execute its own code
        attr |= (1ULL << 54);   // UXN=1 (User cannot execute kernel pages)
      }
    } else {
      attr |= (1ULL << 54) | (1ULL << 53); // Device default fallback
    }
    // L2 Table 1 covers USER_START - 0x7FFFFFFF (RAM, 1GB)
    for (int c = 0; c < MAX_CPUS; c++) {
      l2_table_1[c][i] = addr | attr;
    }
    // P2.2 (S2): the v2 roots' kernel-only twin.  Entries [32..47] (the
    // legacy 0x44000000 window) stay unmapped; everything else is the
    // kernel identity map with kernel attributes.
    if (i >= USER_VIRT_L2_INDEX &&
        i < USER_VIRT_L2_INDEX + (int)(USER_REGION_SIZE / 0x200000)) {
      l2_kernel_1[i] = 0;
    } else {
      uint64_t kattr = (PT_MEM_NORMAL << 2) | PT_KERNEL_RW | PT_SH_IS | (1 << 10) | 0b01;
      kattr |= (1ULL << 54); // UXN=1
      l2_kernel_1[i] = addr | kattr;
    }
  }
}

/**
 * Configures the current CPU's MMU-related system registers (MAIR, TCR, TTBR0).
 * Enables the MMU and sets memory attribute policies.
 */
void mmu_init_core(void) {
  // 1. Configure the MAIR_EL1 attributes
  uint64_t mair = (MAIR_DEVICE_nGnRnE << (8 * PT_MEM_DEVICE)) |
                  (MAIR_NORMAL_WB << (8 * PT_MEM_NORMAL));
  __asm__ volatile("msr mair_el1, %0" : : "r"(mair));

  // 5. Setup TCR_EL1 (Translation Control Register)
  // T0SZ=16 (48-bit VA, 4-level L0->L1->L2->L3), 4KB Granule,
  // Inner Shareable (0b11), WB-WA (0b01), IPS = 40-bit IPA.
  // Enable 16-bit hardware ASIDs (TCR_EL1.AS=1) when ID_AA64MMFR0_EL1.ASIDBits == 2.
  uint64_t mmfr0 = 0;
  __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
  int asid16 = (((mmfr0 >> 4) & 0xFULL) == 2ULL);
  if (get_cpuid() == 0)
    arm_asid_16bit = asid16;

  uint64_t tcr = (16ULL) |            // T0SZ = 16 (48-bit VA, 256 TiB)
                 (1ULL << 23) |       // EPD1 (Disable TTBR1)
                 (0b00ULL << 14) |    // TG0 = 4KB Granule
                 (0b11ULL << 12) |    // SH0 = Inner Shareable
                 (0b01ULL << 10) |    // ORGN0 = Normal memory, Outer WB-WA
                 (0b01ULL << 8) |     // IRGN0 = Normal memory, Inner WB-WA
                 (2ULL << 32) |       // IPS = 40-bit IPA
                 (asid16 ? (1ULL << 36) : 0ULL); // AS = 16-bit ASID if supported

  __asm__ volatile("msr tcr_el1, %0" : : "r"(tcr));

  // 6. Set TTBR0_EL1 for this specific CPU (L0 root)
  uint32_t cpu = get_cpuid();
  __asm__ volatile("msr ttbr0_el1, %0" : : "r"((uint64_t)&l0_table[cpu]));

  // Invalidate Stage 1 TLB to clear any stale entries from UEFI/early boot
  __asm__ volatile(
      "dsb sy\n"
      "tlbi vmalle1\n"
      "dsb sy\n"
      "isb\n"
  );

  // 7. Enable MMU + Data/Instruction Caches + EL0 cache-maint/CTR/DC ZVA in SCTLR_EL1
  //    (UCT|UCI|DZE are required by Linux AArch64 userland & V8 JIT __clear_cache)
  uint64_t sctlr;
  __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
  sctlr |= (1ULL << 0) | (1ULL << 2) | (1ULL << 12) | // M, C, I
           (1ULL << 14) | (1ULL << 15) | (1ULL << 26); // DZE, UCT, UCI
  sctlr &= ~(1ULL << 1); // Ensure strict alignment checking 'A' is disabled
  __asm__ volatile("msr sctlr_el1, %0" : : "r"(sctlr));

  // Allow EL0 access to physical/virtual generic counter (CNTFRQ/CNTPCT/CNTVCT)
  uint64_t cntkctl;
  __asm__ volatile("mrs %0, cntkctl_el1" : "=r"(cntkctl));
  cntkctl |= (1ULL << 0) | (1ULL << 1); // EL0PCTEN | EL0VCTEN
  __asm__ volatile("msr cntkctl_el1, %0" : : "r"(cntkctl));

  // Sync and invalidate TLB once more with MMU enabled
  __asm__ volatile(
      "dsb sy\n"
      "tlbi vmalle1\n"
      "dsb sy\n"
      "isb\n"
  );
}

/**
 * Global MMU initialization. Sets up tables and enables the MMU for the primary CPU.
 */
void mmu_init(void) {
  mmu_init_tables();
  mmu_init_core();
}

/**
 * Creates a 2MB block descriptor with user-space RW permissions.
 * Used for mapping user code and data.
 *
 * Parameters:
 *   phys_addr - The physical address to map.
 *
 * Returns:
 *   A 64-bit page table entry (descriptor).
 */
uint64_t mmu_make_user_block_desc(uint64_t phys_addr) {
  // Build a 2MB block descriptor matching the user-space attributes
  // used in mmu_init() for the USER_VIRT_BASE range:
  //   Normal WB Inner-Shareable, AP=01 (User RW), PXN=1, UXN=0, AF=1
  uint64_t attr = (PT_MEM_NORMAL << 2) | PT_SH_IS | (1 << 10) | 0b01; // AttrIdx=1, IS, AF, Block
  attr |= (0b01ULL << 6);   // AP[2:1] = 01 (User RW, Kernel RW)
  attr |= (1ULL << 53);     // PXN=1 (Privileged Execute Never)
  // UXN=0 (User can execute)
  return phys_addr | attr;
}

/**
 * Switches the user-space memory mapping for the current CPU.
 * Re-maps the USER_VIRT_BASE range to a new physical base address.
 * Invalidates the TLB to ensure the change takes effect immediately.
 *
 * Parameters:
 *   phys_base - The new physical base address for the user process.
 */
void mmu_switch_user_mapping(uint64_t phys_base) {
  uint64_t flags = spinlock_acquire_irqsave(&mmu_lock);
  /* P2.2 (S2): a v1 context requires the kernel table; if the previous
     user context was a v2 AS, hand the CPU back first. */
  vm_arch_restore_kernel();
  // The user virtual address USER_VIRT_BASE falls in L1 index 1 (USER_START-USER_END),
  // L2 index USER_VIRT_L2_INDEX.
  // Map multiple 2MB blocks based on USER_REGION_SIZE.
  int num_blocks = USER_REGION_SIZE / 0x200000;
  if (USER_REGION_SIZE % 0x200000) num_blocks++;

  uint32_t cpu = get_cpuid();
  for (int i = 0; i < num_blocks; i++) {
    l2_table_1[cpu][USER_VIRT_L2_INDEX + i] = mmu_make_user_block_desc(phys_base + (uint64_t)i * 0x200000);
  }

  /* P2.2 (S2): this is a v1 context now; the next v2 switch must do the
     full mode-change flush (v1 overlay leaves are global). */
  v2_live[cpu] = 0;

  // Invalidate TLB and synchronize
  __asm__ volatile(
      "dsb sy\n"
      "tlbi vmalle1\n"
      "dsb sy\n"
      "isb\n"
  );
  spinlock_release_irqrestore(&mmu_lock, flags);
}

/**
 * Maps the physical framebuffer memory into the user-space address range.
 * Specifically maps to virtual address USER_FB_VIRT_BASE (L2 index USER_FB_L2_INDEX).
 *
 * Parameters:
 *   phys_addr - The physical address of the framebuffer.
 */
void mmu_map_user_framebuffer(uint64_t phys_addr) {
  uint64_t flags = spinlock_acquire_irqsave(&mmu_lock);
  // Map to user virtual address USER_FB_VIRT_BASE
  for (int c = 0; c < MAX_CPUS; c++) {
    l2_table_1[c][USER_FB_L2_INDEX] = mmu_make_user_block_desc(phys_addr);
    l2_table_1[c][USER_FB_L2_INDEX + 1] = mmu_make_user_block_desc(phys_addr + 0x200000);
  }

  // Invalidate TLB and synchronize across all CPUs
  __asm__ volatile(
      "dsb sy\n"
      "tlbi vmalle1is\n"
      "dsb sy\n"
      "isb\n"
  );
  spinlock_release_irqrestore(&mmu_lock, flags);
}

void __clear_cache(void *begin, void *end) {
  const int cache_line_size = 64;
  uint64_t begin_addr = (uint64_t)begin & ~(cache_line_size - 1);

  // Clean Data Cache to Point of Unification (PoU)
  for (uint64_t addr = begin_addr; addr < (uint64_t)end; addr += cache_line_size) {
    __asm__ volatile("dc cvau, %0" : : "r" (addr) : "memory");
  }
  __asm__ volatile("dsb ish" : : : "memory");

  // Invalidate Entire Instruction Cache (Inner Shareable)
  // We do this instead of by VA because the user VA is not mapped in the kernel
  // when this function is called, and I-cache invalidation requires the execution VA.
  __asm__ volatile("ic ialluis" : : : "memory");
  __asm__ volatile("dsb ish\nisb" : : : "memory");
}

volatile void *mmu_map_mmio_range(uint64_t phys_addr, uint64_t size) {
  (void)size;
  return (volatile void *)(uintptr_t)phys_addr; /* identity (device attrs in L1[0]) */
}

/* ---------------------------------------------------------------------
 * P2.2 (S2): v2 address spaces (design sections 1.4 / 5.3 / 7.1).
 *
 * Per-AS L1 root (a 4 KiB frame) duplicating the kernel entries (with
 * l2_kernel_1 for the 1-2 GiB window) + per-AS L2/L3 tables for the
 * 32 GiB user window at USER_VA_BASE (L1[64..95]).  4 KiB leaves are
 * nG=1 tagged with the group ASID; the kernel half is nG=0 global.
 * ------------------------------------------------------------------- */

#define ARM_L3_PAGE 0b11ULL
#define ARM_AP_RW (0b01ULL << 6)
#define ARM_AP_RO (0b11ULL << 6)
#define ARM_AF (1ULL << 10)
#define ARM_NG (1ULL << 11)
#define ARM_PXN_BIT (1ULL << 53)
#define ARM_UXN_BIT (1ULL << 54)
/* Software bits (bits [58:55] are ignored by the hardware walker when
   the leaf is a valid page descriptor):
   - bit 55: frame is owned by a shared object (memfd/fb) — teardown must not free it.
   - bit 56: software dirty bit (ARMv8.0 Cortex-A53 lacks HW DBM).
   - bit 57: software-writable marker set while dirty-trapping (AP demoted to RO). */
#define ARM_LEAF_SHARED (1ULL << 55)
#define ARM_LEAF_DIRTY (1ULL << 56)
#define ARM_LEAF_SW_WRITE (1ULL << 57)
#define ARM_OA_MASK 0x0000FFFFFFFFF000ULL

static void (*arm_swap_free_cb)(uint64_t slot);

void vm_arch_register_swap_free_cb(void (*cb)(uint64_t slot)) {
  __atomic_store_n(&arm_swap_free_cb, cb, __ATOMIC_RELEASE);
}

static inline void arm_notify_swap_free(uint64_t swap_pte) {
  void (*cb)(uint64_t) = __atomic_load_n(&arm_swap_free_cb, __ATOMIC_ACQUIRE);
  if (cb)
    cb(mmu_swap_pte_slot(swap_pte));
}

static uint64_t arm_v2_leaf_desc(uint64_t phys, uint16_t prot, uint16_t kind) {
  uint64_t d = (phys & ARM_OA_MASK) | (PT_MEM_NORMAL << 2) | PT_SH_IS | ARM_AF |
               ARM_NG | ARM_PXN_BIT | ARM_L3_PAGE;
  if (prot & VM_PROT_WRITE)
    d |= ARM_AP_RW | ARM_LEAF_DIRTY;
  else
    d |= ARM_AP_RO;
  if (!(prot & VM_PROT_EXEC))
    d |= ARM_UXN_BIT;
  if (kind == VMK_FB || kind == VMK_SHARED)
    d |= ARM_LEAF_SHARED;
  return d;
}

static void arm_v2_flush_va(uint16_t asid, uint64_t va) {
  /* ARMv8-A (DDI 0487): ASID occupies bits [63:48] of TTBR0_EL1 and TLBI
     operands — bits [55:48] when TCR_EL1.AS=0 (8-bit ASID, [63:56] RES0),
     and bits [63:48] when TCR_EL1.AS=1 (16-bit ASID).  In both modes the
     shift is << 48, never << 56. */
  uint16_t hw = arm_hw_asid(asid);
  uint64_t op = ((va >> 12) & 0xFFFFFFFFFFFULL) | ((uint64_t)hw << 48);
  __asm__ volatile("dsb ishst\n"
                   "tlbi vae1is, %0\n"
                   "dsb ish\n"
                   "isb" ::"r"(op)
                   : "memory");
}

static inline int arm_v2_va_allowed(const struct addr_space *as, uint64_t va) {
  if (!as || va >= (1ULL << 48))
    return 0;
  if (as->layout == VM_LAYOUT_COMPAT)
    return (va >= CP_VA_LO && va < ARM_COMPAT_LOW_HI) ||
           (va >= ARM_COMPAT_VA_LO && va < CP_VA_HI);
  uint64_t l0i = (va >> 39) & 0x1FF;
  uint64_t l1i = (va >> 30) & 0x1FF;
  return l0i == 0 && l1i >= 64 && l1i <= 95;
}

/* Walk (optionally allocating) 4-level L0->L1->L2->L3 to the L3 leaf slot for
   `va`; NULL when the VA is outside the AS window or a table run is exhausted. */
static uint64_t *arm_v2_walk_alloc(struct addr_space *as, uint64_t va,
                                   int alloc) {
  if (!arm_v2_va_allowed(as, va))
    return 0;
  /* w5 (iii): never walk a dead address space. */
  if (!as->root_phys)
    return 0;
  uint64_t *l0 = (uint64_t *)as->root_phys;
  uint64_t l0i = (va >> 39) & 0x1FF;
  uint64_t l1d = l0[l0i];
  uint64_t *l1;
  if (!(l1d & 1)) {
    if (!alloc)
      return 0;
    uint64_t t = frame_alloc_zeroed();
    if (!t)
      return 0;
    l1 = (uint64_t *)t;
    l0[l0i] = t | 0b11;
    as->table_frames++;
  } else {
    l1 = (uint64_t *)(l1d & ARM_OA_MASK);
  }
  uint64_t l1i = (va >> 30) & 0x1FF;
  uint64_t l2d = l1[l1i];
  uint64_t *l2;
  if (!(l2d & 1)) {
    if (!alloc)
      return 0;
    uint64_t t = frame_alloc_zeroed();
    if (!t)
      return 0;
    l2 = (uint64_t *)t;
    l1[l1i] = t | 0b11;
    as->table_frames++;
  } else if (l0i == 0 && l1i == 0 &&
             (l2d & ARM_OA_MASK) == (uint64_t)&l2_table_0) {
    /* Low-VA compat band [0x10000, 0x08000000) (L2[0..63]): clone L2[64..511]
       (kernel MMIO 0x08000000..0x3FFFFFFF) into a per-AS L2 on first map so
       L2[0..63] hold private user L3 tables without touching kernel MMIO. */
    if (!alloc)
      return 0;
    uint64_t t = frame_alloc_zeroed();
    if (!t)
      return 0;
    l2 = (uint64_t *)t;
    for (int i = 64; i < 512; i++)
      l2[i] = l2_table_0[i];
    __asm__ volatile("dsb ishst" ::: "memory");
    l1[0] = t | 0b11;
    as->table_frames++;
    uint16_t hw = arm_hw_asid(as->asid);
    __asm__ volatile("dsb ishst\n"
                     "tlbi aside1is, %0\n"
                     "dsb ish\n"
                     "isb" ::"r"((uint64_t)hw << 48)
                     : "memory");
  } else {
    l2 = (uint64_t *)(l2d & ARM_OA_MASK);
  }
  uint64_t l2i = (va >> 21) & 0x1FF;
  uint64_t l3d = l2[l2i];
  uint64_t *l3;
  if (!(l3d & 1)) {
    if (!alloc)
      return 0;
    uint64_t t = frame_alloc_zeroed();
    if (!t)
      return 0;
    l3 = (uint64_t *)t;
    l2[l2i] = t | 0b11;
    as->table_frames++;
  } else if ((l3d & 3) != 3) {
    /* Never interpret a 2 MiB block descriptor as an L3 table pointer. */
    return 0;
  } else {
    l3 = (uint64_t *)(l3d & ARM_OA_MASK);
  }
  return &l3[(va >> 12) & 0x1FF];
}

uint64_t vm_arch_root_alloc(struct addr_space *as) {
  uint64_t root = frame_alloc_zeroed();
  if (!root)
    return 0;
  uint64_t l1_0 = frame_alloc_zeroed();
  if (!l1_0) {
    frame_free(root);
    return 0;
  }
  if (as->asid < MAX_PROCESSES) /* H8-root: a new generation of this ASID */
    __atomic_add_fetch(&arm_asid_gen[as->asid], 1, __ATOMIC_ACQ_REL);
  uint64_t *l0 = (uint64_t *)root;
  uint64_t *l1 = (uint64_t *)l1_0;
  l0[0] = l1_0 | 0b11;
  l1[0] = ((uint64_t)&l2_table_0) | 0b11;
  l1[1] = ((uint64_t)&l2_kernel_1) | 0b11;
  for (int t = 0; t < 16; t++) {
    l1[2 + t] = ((uint64_t)&l2_ram_tables[t]) | 0b11;
  }
  as->table_frames += 2;
  return root;
}

int vm_arch_map(struct addr_space *as, uint64_t va, uint64_t phys,
                uint16_t prot, uint16_t kind) {
  uint64_t *pte = arm_v2_walk_alloc(as, va, 1);
  if (!pte)
    return -1;
  uint64_t old = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
  /* ARMv8-A Break-Before-Make: if replacing a valid mapping with a different
     physical output address (e.g. COW), invalidate the old leaf before
     installing the new one so real silicon never raises a TLB conflict abort. */
  if ((old & 1) && ((old & ARM_OA_MASK) != (phys & ARM_OA_MASK))) {
    __atomic_store_n(pte, 0, __ATOMIC_RELEASE);
    arm_v2_flush_va(as->asid, va);
  }
  __atomic_store_n(pte, arm_v2_leaf_desc(phys, prot, kind), __ATOMIC_RELEASE);
  arm_v2_flush_va(as->asid, va);
  return 0;
}

void vm_arch_unmap(struct addr_space *as, uint64_t va) {
  uint64_t *pte = arm_v2_walk_alloc(as, va, 0);
  if (!pte)
    return;
  uint64_t leaf = __atomic_exchange_n(pte, 0, __ATOMIC_ACQ_REL);
  if (mmu_pte_is_swap(leaf)) {
    arm_notify_swap_free(leaf);
    return;
  }
  if (!(leaf & 1))
    return;
  arm_v2_flush_va(as->asid, va);
  if (!(leaf & ARM_LEAF_SHARED))
    frame_free(leaf & ARM_OA_MASK);
}

/* C1-k4: see vm.h. */
uint64_t vm_arch_unmap_keep(struct addr_space *as, uint64_t va) {
  uint64_t *pte = arm_v2_walk_alloc(as, va, 0);
  if (!pte)
    return 0;
  uint64_t leaf = __atomic_exchange_n(pte, 0, __ATOMIC_ACQ_REL);
  if (mmu_pte_is_swap(leaf)) {
    arm_notify_swap_free(leaf);
    return 0;
  }
  if (!(leaf & 1))
    return 0;
  arm_v2_flush_va(as->asid, va);
  return (leaf & ARM_LEAF_SHARED) ? 0 : (leaf & ARM_OA_MASK);
}

void vm_arch_prot(struct addr_space *as, uint64_t va, uint16_t prot) {
  uint64_t *pte = arm_v2_walk_alloc(as, va, 0);
  if (!pte)
    return;
  uint64_t leaf = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
  if (mmu_pte_is_swap(leaf)) {
    uint64_t nswap = mmu_make_swap_pte(mmu_swap_pte_slot(leaf), prot,
                                       mmu_swap_pte_kind(leaf),
                                       mmu_swap_pte_flags(leaf));
    __atomic_store_n(pte, nswap, __ATOMIC_RELEASE);
    return;
  }
  if (!(leaf & 1))
    return;
  uint16_t kind = (leaf & ARM_LEAF_SHARED) ? VMK_SHARED : VMK_ANON;
  uint64_t nl = arm_v2_leaf_desc(leaf & ARM_OA_MASK, prot, kind);
  if (!(leaf & ARM_AF))
    nl &= ~ARM_AF;
  if (!(prot & VM_PROT_WRITE) && (leaf & ARM_LEAF_DIRTY))
    nl |= ARM_LEAF_DIRTY;
  __atomic_store_n(pte, nl, __ATOMIC_RELEASE);
  arm_v2_flush_va(as->asid, va);
}

int vm_arch_walk(struct addr_space *as, uint64_t va, uint64_t *leaf) {
  uint64_t *pte = arm_v2_walk_alloc(as, va, 0);
  if (!pte)
    return -1;
  uint64_t v = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
  if (!(v & 1))
    return -1;
  if (leaf)
    *leaf = v;
  return 0;
}

int vm_arch_walk_raw(struct addr_space *as, uint64_t va, uint64_t *pte_out) {
  uint64_t *pte = arm_v2_walk_alloc(as, va, 0);
  if (!pte) {
    if (pte_out)
      *pte_out = 0;
    return -1;
  }
  uint64_t v = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
  if (mmu_pte_is_none(v)) {
    if (pte_out)
      *pte_out = 0;
    return -1;
  }
  if (pte_out)
    *pte_out = v;
  return 0;
}

int vm_arch_set_swap_pte(struct addr_space *as, uint64_t va, uint64_t swap_pte,
                         uint64_t *old_phys_out) {
  if (old_phys_out)
    *old_phys_out = 0;
  if (!mmu_pte_is_swap(swap_pte))
    return -1;
  uint64_t *pte = arm_v2_walk_alloc(as, va, 1);
  if (!pte)
    return -1;
  uint64_t old = __atomic_exchange_n(pte, swap_pte, __ATOMIC_ACQ_REL);
  if (old & 1ULL) {
    arm_v2_flush_va(as->asid, va);
    if (old_phys_out && !(old & ARM_LEAF_SHARED))
      *old_phys_out = old & ARM_OA_MASK;
  }
  return 0;
}

uint64_t vm_arch_clear_swap_pte(struct addr_space *as, uint64_t va) {
  uint64_t *pte = arm_v2_walk_alloc(as, va, 0);
  if (!pte)
    return 0;
  uint64_t old = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
  while (mmu_pte_is_swap(old)) {
    if (__atomic_compare_exchange_n(pte, &old, 0ULL, 0, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE))
      return old;
  }
  return 0;
}

int vm_arch_swap_collect_and_clear(struct addr_space *as, uint64_t va,
                                   uint64_t end,
                                   void (*on_swap)(void *ctx, uint64_t swap_pte),
                                   void *ctx) {
  if (!as || !as->root_phys)
    return 0;
  va &= ~0xFFFULL;
  int n = 0;
  while (va < end) {
    uint64_t nx = vm_arch_skip_absent(as, va);
    if (nx != va) {
      if (nx < va)
        break;
      va = nx;
      continue;
    }
    uint64_t tend = (va | 0x1FFFFFULL) + 1;
    if (tend > end || tend < va)
      tend = end;
    uint64_t *pte = arm_v2_walk_alloc(as, va, 0);
    if (!pte) {
      va = tend;
      continue;
    }
    for (uint64_t a = va; a < tend; a += FRAME_SIZE, pte++) {
      uint64_t old = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
      while (mmu_pte_is_swap(old)) {
        if (__atomic_compare_exchange_n(pte, &old, 0ULL, 0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
          n++;
          if (on_swap)
            on_swap(ctx, old);
          break;
        }
      }
    }
    va = tend;
  }
  return n;
}

int vm_arch_test_and_clear_accessed(struct addr_space *as, uint64_t va) {
  uint64_t *pte = arm_v2_walk_alloc(as, va, 0);
  if (!pte)
    return -1;
  uint64_t old = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
  for (;;) {
    if (!(old & 1ULL))
      return -1;
    if (!(old & ARM_AF))
      return 0;
    uint64_t nw = old & ~ARM_AF;
    if (__atomic_compare_exchange_n(pte, &old, nw, 0, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
      arm_v2_flush_va(as->asid, va);
      return 1;
    }
  }
}

int vm_arch_test_and_clear_dirty(struct addr_space *as, uint64_t va) {
  uint64_t *pte = arm_v2_walk_alloc(as, va, 0);
  if (!pte)
    return -1;
  uint64_t old = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
  for (;;) {
    if (!(old & 1ULL))
      return -1;
    int was_dirty = (old & ARM_LEAF_DIRTY) != 0;
    int can_arm_trap = !(old & ARM_LEAF_SHARED) &&
                       ((old & (3ULL << 6)) == ARM_AP_RW);
    if (!was_dirty && !can_arm_trap)
      return 0;
    uint64_t nw = old & ~ARM_LEAF_DIRTY;
    if (can_arm_trap) {
      nw = (nw & ~(3ULL << 6)) | ARM_AP_RO | ARM_LEAF_SW_WRITE;
    }
    if (__atomic_compare_exchange_n(pte, &old, nw, 0, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
      if (can_arm_trap)
        arm_v2_flush_va(as->asid, va);
      return was_dirty ? 1 : 0;
    }
  }
}

/* Lock-free fast-path for ARM64 L3 Access Flag faults (DFSC/IFSC=0x0B) and
 * software-dirty write traps (DFSC=0x0F, write=1, ARM_LEAF_SW_WRITE set).
 * Returns 1 if resolved in-place (caller may eret), 0 to fall through to
 * vm_handle_fault. Safe without vm_lock because the faulting CPU pins `as`
 * and CAS validates bit 0 (present) before every update. */
int arm_mmu_handle_fast_fault(struct addr_space *as, uint64_t va,
                              uint32_t dfsc, int write) {
  if (!as || !as->root_phys)
    return 0;
  if (dfsc == 0x0B) {
    uint64_t *pte = arm_v2_walk_alloc(as, va, 0);
    if (!pte)
      return 0;
    uint64_t old = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
    for (;;) {
      if (!(old & 1ULL))
        return 0;
      int promote_wr = write && (old & ARM_LEAF_SW_WRITE) &&
                       !(old & ARM_LEAF_SHARED);
      if ((old & ARM_AF) && !promote_wr) {
        __asm__ volatile("dsb ish\nisb" ::: "memory");
        return 1;
      }
      uint64_t nw = old | ARM_AF;
      if (promote_wr) {
        nw = ((nw & ~(3ULL << 6)) | ARM_AP_RW | ARM_LEAF_DIRTY) &
             ~ARM_LEAF_SW_WRITE;
      }
      if (__atomic_compare_exchange_n(pte, &old, nw, 0, __ATOMIC_ACQ_REL,
                                      __ATOMIC_ACQUIRE)) {
        if (promote_wr)
          arm_v2_flush_va(as->asid, va);
        else
          __asm__ volatile("dsb ishst\nisb" ::: "memory");
        return 1;
      }
    }
  }
  if (dfsc == 0x0F && write) {
    uint64_t *pte = arm_v2_walk_alloc(as, va, 0);
    if (!pte)
      return 0;
    uint64_t old = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
    for (;;) {
      if (!(old & 1ULL))
        return 0;
      if (!(old & ARM_LEAF_SW_WRITE) || (old & ARM_LEAF_SHARED))
        return 0;
      uint64_t nw = ((old & ~(3ULL << 6)) | ARM_AP_RW | ARM_AF | ARM_LEAF_DIRTY) &
                    ~ARM_LEAF_SW_WRITE;
      if (__atomic_compare_exchange_n(pte, &old, nw, 0, __ATOMIC_ACQ_REL,
                                      __ATOMIC_ACQUIRE)) {
        arm_v2_flush_va(as->asid, va);
        return 1;
      }
    }
  }
  return 0;
}

/* GB-245: the x64 pre-flight's ARM counterpart is a no-op for now; the
   poison vehicle and the identity-map bound are x64-specific (GB-100). */
int vm_arch_resume_va_ok(struct addr_space *as, uint64_t va, uint64_t cs) {
  (void)as; (void)va; (void)cs;
  return 1;
}

/* P5 (D5.7) / S4 (fork clone): OA bits of a leaf returned by vm_arch_walk
 * -- physical address for cross-context writes (vm_kwrite) and the v2
 * fork clone. */
uint64_t vm_arch_leaf_phys(uint64_t leaf) { return leaf & ARM_OA_MASK; }
int vm_arch_leaf_writable(uint64_t leaf) {
  return (leaf & 1ULL) && (leaf & (3ULL << 6)) == ARM_AP_RW;
}
int vm_arch_leaf_is_writable(uint64_t leaf) {
  return vm_arch_leaf_writable(leaf);
}
int vm_arch_leaf_is_shared(uint64_t leaf) {
  return (leaf & 1ULL) && (leaf & ARM_LEAF_SHARED) != 0;
}
int vm_arch_leaf_accessed(uint64_t leaf) {
  return (leaf & 1ULL) && (leaf & ARM_AF) != 0;
}
int vm_arch_leaf_dirty(uint64_t leaf) {
  return (leaf & 1ULL) && (leaf & ARM_LEAF_DIRTY) != 0;
}

void vm_arch_flush_va(struct addr_space *as, uint64_t va) {
  arm_v2_flush_va(as->asid, va);
}

/* M6/L59: the x64 retry path reloads CR3 for a complete local flush.  On ARM
 * the VA+ASID invalidation above is already complete; keep the symbol so the
 * arch-independent fault path links on both targets. */
void vm_arch_reload_cr3(struct addr_space *as) {
  (void)as;
}

void vm_arch_tlb_poll(void) {} /* ARM: broadcast TLBI, nothing owed */

void vm_arch_shootdown(struct addr_space *as) {
  (void)as; /* ARM invalidations are already broadcast per VA/ASID */
}

void vm_arch_switch(struct addr_space *as) {
  uint32_t cpu = get_cpuid();
  uint16_t hw = arm_hw_asid(as->asid);
  v2_active_root[cpu] = as->root_phys;
  __asm__ volatile("dsb sy" ::: "memory");
  /* ARMv8-A (DDI 0487): ASID sits in TTBR0_EL1[63:48] (bits [55:48] when
     TCR_EL1.AS=0, bits [63:48] when TCR_EL1.AS=1) — always << 48. */
  __asm__ volatile("msr ttbr0_el1, %0" ::"r"(as->root_phys |
                                             ((uint64_t)hw << 48)));
  uint32_t cur_gen = (as->asid < MAX_PROCESSES)
                         ? __atomic_load_n(&arm_asid_gen[as->asid], __ATOMIC_ACQUIRE)
                         : 0;
  int need_asid_flush = 0;
  if (as->asid < MAX_PROCESSES && arm_asid_seen[cpu][as->asid] != cur_gen)
    need_asid_flush = 1;
  if (!arm_asid_16bit && hw < 256 && arm_hw_asid_root[cpu][hw] != as->root_phys)
    need_asid_flush = 1;
  if (!v2_live[cpu]) {
    /* v1 -> v2 mode change: the v1 overlay leaves are global and may be
       cached; full local flush.  v2 -> v2 is TTBR0 + isb only. */
    __asm__ volatile("dsb sy\n"
                     "tlbi vmalle1\n"
                     "dsb sy\n"
                     "isb" ::: "memory");
  } else if (need_asid_flush) {
    /* H8-root / 8-bit ASID alias: flush this hw ASID locally first. */
    __asm__ volatile("dsb ishst\n"
                     "tlbi aside1, %0\n"
                     "dsb nsh\n"
                     "isb" ::"r"((uint64_t)hw << 48)
                     : "memory");
  } else {
    __asm__ volatile("isb" ::: "memory");
  }
  if (as->asid < MAX_PROCESSES)
    arm_asid_seen[cpu][as->asid] = cur_gen;
  if (!arm_asid_16bit && hw < 256)
    arm_hw_asid_root[cpu][hw] = as->root_phys;
  v2_live[cpu] = 1;
  __atomic_store_n(&arm_ttbr_pub[cpu].ttbr, as->root_phys, __ATOMIC_SEQ_CST);
}

/* L85: which CPU still has `root_phys` loaded as its user translation (see
   vm.h).  Same contract and same unlocked-read argument as the x64 copy. */
int vm_arch_root_cpu(uint64_t root_phys) {
  if (!root_phys)
    return -1;
  for (uint32_t c = 0; c < MAX_CPUS; c++)
    if (v2_active_root[c] == root_phys)
      return (int)c;
  return -1;
}

/* P2.2 (S2): hand this CPU back to the kernel table.  Cheap no-op when
   already there.  Required (a) when a CPU stops running a v2 AS (v1
   switch, idle entry) and (b) before an AS's table frames are freed --
   continuing to run on a freed root is instant corruption. */

void vm_arch_restore_kernel(void) {
  uint32_t cpu = get_cpuid();
  if (!v2_live[cpu] && !v2_active_root[cpu])
    return;
  v2_live[cpu] = 0;
  v2_active_root[cpu] = 0;
  __asm__ volatile("dsb sy" ::: "memory");
  __asm__ volatile("msr ttbr0_el1, %0" ::"r"((uint64_t)&l0_table[cpu]));
  __asm__ volatile("dsb sy\n"
                   "tlbi vmalle1\n"
                   "dsb sy\n"
                   "isb" ::: "memory");
  /* H8-root: the next v2 switch is a v1 -> v2 one, with a full flush, so
     arm_asid_seen needs no reset here. */
  __atomic_store_n(&arm_ttbr_pub[cpu].ttbr, 0, __ATOMIC_SEQ_CST);
}

/* Free every table frame this AS owns plus its private leaf frames, then
   the root.  Runs after the group is claim-drained (no CPU is executing
   in this AS), under proc_lock (design section 5.3). */
/* H8-root: teardowns, and how many found another CPU on the root being
   freed (the x64 [ROOTFREE] row's arm counterpart). */
static volatile uint64_t arm_rf_td, arm_rf_onroot, arm_rf_deferred, arm_rf_drained, arm_rf_leaked,
    arm_rf_unsafe;

static int arm_cpu_may_be_on(uint32_t c, uint64_t root) {
  return __atomic_load_n(&v2_active_root[c], __ATOMIC_SEQ_CST) == root ||
         __atomic_load_n(&arm_ttbr_pub[c].ttbr, __ATOMIC_SEQ_CST) == root;
}
static uint32_t arm_root_users(uint64_t root) {
  uint32_t m = 0;
  __asm__ volatile("dmb ish" ::: "memory");
  for (uint32_t c = 0; c < MAX_CPUS; c++)
    if (arm_cpu_may_be_on(c, root))
      m |= 1u << c;
  return m;
}

void vm_arch_teardown_site(const void *pc) { (void)pc; }
void vm_arch_root_report(void) {
  extern void uart_puts(const char *s);
  extern void print_int(int v);
  uart_puts("[ROOTFREE] final td=");
  print_int((int)arm_rf_td);
  uart_puts(" onroot=");
  print_int((int)arm_rf_onroot);
  uart_puts(" unsafe=");
  print_int((int)arm_rf_unsafe);
  uart_puts(" deferred=");
  print_int((int)arm_rf_deferred);
  uart_puts(" drained=");
  print_int((int)arm_rf_drained);
  uart_puts(" leaked=");
  print_int((int)arm_rf_leaked);
  uart_puts("\n");
}

/* Free every table frame a dead root owns plus its private leaf frames,
   then the root.  No CPU is on it (the callers checked); the ASID is
   invalidated everywhere FIRST, so no TLB or walk-cache entry built from
   these frames survives their reuse (it used to run after the L2/L3 frames
   were already back in the pool). */
static void arm_free_tables(uint64_t root_phys, uint16_t asid) {
  if (arm_root_users(root_phys))
    arm_rf_unsafe++; /* assertion: must stay 0 */
  uint16_t hw = arm_hw_asid(asid);
  __asm__ volatile("dsb ishst\n"
                   "tlbi aside1is, %0\n"
                   "dsb ish\n"
                   "isb" ::"r"((uint64_t)hw << 48)
                   : "memory");
  uint64_t *l0 = (uint64_t *)root_phys;
  for (uint64_t l0i = 0; l0i < 256; l0i++) {
    uint64_t l1d = l0[l0i];
    if (!(l1d & 1))
      continue;
    uint64_t l1p = l1d & ARM_OA_MASK;
    uint64_t *l1 = (uint64_t *)l1p;
    /* L0[0] L1[0..17] are the shared static kernel identity tables (0..18 GiB),
       EXCEPT when a low-VA compat process cloned L1[0] into a private L2 for
       [0x10000, 0x08000000) (L2[0..63]); free those user L3s + private L2 too.
       Everything at L0[0] L1[18..511] and L0[1..255] is per-AS user memory. */
    if (l0i == 0) {
      uint64_t l2d0 = l1[0];
      if ((l2d0 & 1) && (l2d0 & ARM_OA_MASK) != (uint64_t)&l2_table_0) {
        uint64_t l2p0 = l2d0 & ARM_OA_MASK;
        uint64_t *l20 = (uint64_t *)l2p0;
        for (int i = 0; i < 64; i++) {
          uint64_t l3d = l20[i];
          if ((l3d & 3) != 3)
            continue;
          uint64_t l3p = l3d & ARM_OA_MASK;
          uint64_t *l3 = (uint64_t *)l3p;
          for (int j = 0; j < 512; j++) {
            uint64_t leaf = l3[j];
            if (mmu_pte_is_swap(leaf)) {
              arm_notify_swap_free(leaf);
              continue;
            }
            if (!(leaf & 1))
              continue;
            if (!(leaf & ARM_LEAF_SHARED))
              frame_free(leaf & ARM_OA_MASK);
          }
          frame_free(l3p);
        }
        frame_free(l2p0);
      }
    }
    uint64_t l1_start = (l0i == 0) ? 18 : 0;
    for (uint64_t c = l1_start; c < 512; c++) {
      uint64_t l2d = l1[c];
      if (!(l2d & 1))
        continue;
      uint64_t l2p = l2d & ARM_OA_MASK;
      uint64_t *l2 = (uint64_t *)l2p;
      for (int i = 0; i < 512; i++) {
        uint64_t l3d = l2[i];
        if (!(l3d & 1))
          continue;
        uint64_t l3p = l3d & ARM_OA_MASK;
        uint64_t *l3 = (uint64_t *)l3p;
        for (int j = 0; j < 512; j++) {
          uint64_t leaf = l3[j];
          if (mmu_pte_is_swap(leaf)) {
            arm_notify_swap_free(leaf);
            continue;
          }
          if (!(leaf & 1))
            continue;
          if (!(leaf & ARM_LEAF_SHARED))
            frame_free(leaf & ARM_OA_MASK);
        }
        frame_free(l3p);
      }
      frame_free(l2p);
    }
    frame_free(l1p);
  }
  frame_free(root_phys);
}

/* H8-root: roots parked because another CPU may still be on them (the x64
   design, docs/cp-root.md): 0 free, 1 busy, 2 parked; never waited on. */
#define ARM_DYING_MAX 32
static struct {
  volatile uint64_t root;
  volatile uint32_t state;
  uint16_t asid;
} arm_dying[ARM_DYING_MAX];
static volatile uint32_t arm_dying_n;

void vm_arch_reap_roots(void) {
  if (!__atomic_load_n(&arm_dying_n, __ATOMIC_ACQUIRE))
    return;
  for (int i = 0; i < ARM_DYING_MAX; i++) {
    if (__atomic_load_n(&arm_dying[i].state, __ATOMIC_ACQUIRE) != 2)
      continue;
    uint64_t root = arm_dying[i].root;
    if (arm_root_users(root))
      continue;
    uint32_t exp = 2;
    if (!__atomic_compare_exchange_n(&arm_dying[i].state, &exp, 1, 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE))
      continue;
    uint16_t asid = arm_dying[i].asid;
    arm_dying[i].root = 0;
    __atomic_sub_fetch(&arm_dying_n, 1, __ATOMIC_ACQ_REL);
    arm_free_tables(root, asid);
    arm_rf_drained++;
    __atomic_store_n(&arm_dying[i].state, 0, __ATOMIC_RELEASE);
  }
}

/* Free an AS's tables once no CPU can use them (design section 5.3; H8-root:
   the claim drain does not guarantee that no other CPU still has the root in
   TTBR0 -- see the x64 copy for the cases).  A root another CPU may be on is
   parked and freed by the next teardown or idle loop after that CPU's next
   TTBR0 change.  Never waits. */
void vm_arch_teardown(uint64_t root_phys, uint16_t asid) {
  if (!root_phys)
    return;
  arm_rf_td++;
  uint32_t me = get_cpuid();
  /* P2.2 (S2): if THIS cpu is translating through the AS being freed,
     leave v2 mode first. */
  if (me < MAX_CPUS && arm_cpu_may_be_on(me, root_phys))
    vm_arch_restore_kernel();
  vm_arch_reap_roots();
  uint32_t found = arm_root_users(root_phys) & ~(me < MAX_CPUS ? 1u << me : 0);
  if (!found) {
    arm_free_tables(root_phys, asid);
    return;
  }
  arm_rf_onroot++;
  for (int i = 0; i < ARM_DYING_MAX; i++) {
    uint32_t exp = 0;
    if (!__atomic_compare_exchange_n(&arm_dying[i].state, &exp, 1, 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE))
      continue;
    arm_dying[i].root = root_phys;
    arm_dying[i].asid = asid;
    __atomic_add_fetch(&arm_dying_n, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&arm_dying[i].state, 2, __ATOMIC_RELEASE);
    arm_rf_deferred++;
    return;
  }
  arm_rf_leaked++; /* the park is full: never free what may be in use */
}

/* 48-bit ARM64 compat layout: L0 root already isolates the kernel identity map
   in L0[0] L1[0..17] (0..18 GiB), so enabling [ARM_COMPAT_VA_LO, CP_VA_HI)
   requires no root surgery. */
int vm_arch_set_compat(struct addr_space *as) {
  return (as && as->root_phys) ? 0 : -1;
}

uint64_t vm_arch_skip_absent(struct addr_space *as, uint64_t va) {
  if (!as || !as->root_phys || !arm_v2_va_allowed(as, va))
    return va;
  uint64_t *l0 = (uint64_t *)as->root_phys;
  uint64_t l0i = (va >> 39) & 0x1FF;
  uint64_t l1d = l0[l0i];
  if (!(l1d & 1))
    return (va & ~((1ULL << 39) - 1)) + (1ULL << 39);
  uint64_t *l1 = (uint64_t *)(l1d & ARM_OA_MASK);
  uint64_t l1i = (va >> 30) & 0x1FF;
  uint64_t l2d = l1[l1i];
  if (!(l2d & 1))
    return (va & ~((1ULL << 30) - 1)) + (1ULL << 30);
  if (l0i == 0 && l1i == 0 && (l2d & ARM_OA_MASK) == (uint64_t)&l2_table_0)
    return ARM_COMPAT_LOW_HI;
  uint64_t *l2 = (uint64_t *)(l2d & ARM_OA_MASK);
  uint64_t l3d = l2[(va >> 21) & 0x1FF];
  if (!(l3d & 1) || (l3d & 3) != 3)
    return (va & ~((1ULL << 21) - 1)) + (1ULL << 21);
  return va;
}
