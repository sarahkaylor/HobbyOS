/*
 * nv_mmu.c - NVIDIA GPU MMU supporting both:
 *   - MMU VER2 (5-level 49-bit VA, Turing/Ampere/Ada TU102/AD102):
 *       PD3 (48:47, 2b =   4 entries x  8 B)  -- Page Directory Base (PDB)
 *       PD2 (46:38, 9b = 512 entries x  8 B)
 *       PD1 (37:29, 9b = 512 entries x  8 B)
 *       PD0 (28:21, 8b = 256 entries x 16 B)  -- dual-word: w0=LPT/2M, w1=SPT
 *       LPT (20:16, 5b =  32 entries x  8 B)  -- 64 KiB large pages (256 B table)
 *       SPT (20:12, 9b = 512 entries x  8 B)  --  4 KiB small pages (4 KiB table)
 *       Descriptor addresses stored as (phys >> 4), KIND in [63:56].
 *
 *   - MMU VER3 (6-level 57-bit VA, Hopper/Blackwell GH100/GB202, vmmgh100.c):
 *       PD4 (56:56, 1b =   2 entries x  8 B)  -- Page Directory Base (PDB)
 *       PD3 (55:47, 9b = 512 entries x  8 B)
 *       PD2 (46:38, 9b = 512 entries x  8 B)
 *       PD1 (37:29, 9b = 512 entries x  8 B)
 *       PD0 (28:21, 8b = 256 entries x 16 B)  -- dual-word: w0=LPT/2M, w1=SPT
 *       LPT (20:16, 5b =  32 entries x  8 B)  -- 64 KiB large pages (256 B table)
 *       SPT (20:12, 9b = 512 entries x  8 B)  --  4 KiB small pages (4 KiB table)
 *       Descriptor addresses stored UNSHIFTED in [51:12] ([51:8] for LPT PDE),
 *       PCF in [5:3] (PDE) / [7:3] (PTE), KIND in [11:8].
 *
 *   - Hardware TLB invalidation via VFN registers 0xb830a0/a4/b0 (tu102_vmm_flush,
 *     reused by gh100_vmm) ordered after PBUS/FB write flush 0x070000.
 */

#if defined(__x86_64__) || defined(NV_HOST_TEST)

#include "nv_core.h"
#include "errno.h"

#ifdef NV_HOST_TEST
extern uint64_t nv_host_frame_alloc_zeroed(void);
extern void nv_host_frame_free(uint64_t phys);
extern void *nv_host_phys_to_virt(uint64_t phys);
#define frame_alloc_zeroed() nv_host_frame_alloc_zeroed()
#define frame_free(p) nv_host_frame_free(p)
#define phys_to_virt(p) nv_host_phys_to_virt(p)
#else
#include "frame.h"
#include "kmem.h"
#include "lock.h"
#endif

/* ---- VA Layout & Table Geometry (VER2 5-level 49b & VER3 6-level 57b) ---- */
static constexpr uint32_t NV_MMU_PD4_SHIFT       = 56U; /* VER3 VA[56:56]: 2 x 8 B */
static constexpr uint32_t NV_MMU_PD4_MASK        = 0x1U;
static constexpr uint32_t NV_MMU_PD4_ENTRIES     = 2U;

static constexpr uint32_t NV_MMU_PD3_SHIFT       = 47U;
static constexpr uint32_t NV_MMU_VER2_PD3_MASK   = 0x3U;   /* VER2 VA[48:47]: 4 x 8 B */
static constexpr uint32_t NV_MMU_VER2_PD3_ENTRIES = 4U;
static constexpr uint32_t NV_MMU_VER3_PD3_MASK   = 0x1FFU; /* VER3 VA[55:47]: 512 x 8 B */

static constexpr uint32_t NV_MMU_PD2_SHIFT       = 38U; /* VA[46:38]: 512 x 8 B */
static constexpr uint32_t NV_MMU_PD2_MASK        = 0x1FFU;

static constexpr uint32_t NV_MMU_PD1_SHIFT       = 29U; /* VA[37:29]: 512 x 8 B */
static constexpr uint32_t NV_MMU_PD1_MASK        = 0x1FFU;

static constexpr uint32_t NV_MMU_PD0_SHIFT       = 21U; /* VA[28:21]: 256 x 16 B */
static constexpr uint32_t NV_MMU_PD0_MASK        = 0xFFU;
static constexpr uint32_t NV_MMU_PD0_ENTRIES     = 256U;
static constexpr uint32_t NV_MMU_PD0_ENTRY_BYTES = 16U;
static constexpr uint32_t NV_MMU_PD0_WORD0_OFF   = 0U;  /* LPT PDE or 2 MiB leaf PTE */
static constexpr uint32_t NV_MMU_PD0_WORD1_OFF   = 8U;  /* SPT PDE */

static constexpr uint32_t NV_MMU_LPT_SHIFT       = 16U; /* VA[20:16]: 32 x 8 B (64 KiB) */
static constexpr uint32_t NV_MMU_LPT_MASK        = 0x1FU;
static constexpr uint32_t NV_MMU_LPT_ENTRIES     = 32U;
static constexpr uint32_t NV_MMU_SPT_PER_LPT     = 16U; /* 16 x 4 KiB pages per 64 KiB slot */

static constexpr uint32_t NV_MMU_SPT_SHIFT       = 12U; /* VA[20:12]: 512 x 8 B (4 KiB) */
static constexpr uint32_t NV_MMU_SPT_MASK        = 0x1FFU;
static constexpr uint32_t NV_MMU_PAGE_4K_SHIFT   = 12U;

static constexpr uint32_t NV_MMU_PT_ENTRIES      = 512U; /* 4 KiB page / 8 B entry */
static constexpr uint32_t NV_MMU_ENTRY_BYTES     = 8U;
static constexpr uint64_t NV_MMU_VA_TAG_INVALID  = ~0ULL;
static constexpr uint32_t NV_MMU_LPTI_INVALID    = ~0U;
static constexpr uint32_t NV_MMU_TLB_POLL_MASK   = 63U; /* service remote shootdowns every 64 iters */
static constexpr uint32_t NV_MMU_BATCH_PTES      = 64U; /* 512 B stack buffer for batched SPT writes */
static constexpr uint32_t NV_MMU_BATCH_TLB_POLL_MIN = 16U;

static inline void mmu_tlb_poll(void) {
#ifndef NV_HOST_TEST
  extern void vm_arch_tlb_poll(void);
  vm_arch_tlb_poll();
#endif
}

/* Tree levels walked by mmu_free_level(): PD4=5 -> PD3=4 -> PD2=3 -> PD1=2 -> PD0=1. */
static constexpr int      NV_MMU_LVL_PD0           = 1;
static constexpr int      NV_MMU_LVL_PD3           = 4;
static constexpr int      NV_MMU_LVL_PD4           = 5;
static constexpr uint32_t NV_MMU_VER2_UPPER_LEVELS = 3U; /* PD3, PD2, PD1 above PD0 */
static constexpr uint32_t NV_MMU_VER3_UPPER_LEVELS = 4U; /* PD4, PD3, PD2, PD1 above PD0 */
static constexpr uint32_t NV_MMU_MAX_UPPER_LEVELS  = NV_MMU_VER3_UPPER_LEVELS;

/* ---- PDE / PTE Descriptor Encoding --------------------------------------- */
static constexpr uint32_t NV_MMU_ADDR_SHIFT      = 4U;
static constexpr uint32_t NV_MMU_APER_SHIFT      = 1U;
static constexpr uint64_t NV_MMU_APER_FIELD_MASK = 0x3ULL;
static constexpr uint64_t NV_MMU_APER_MASK       = (NV_MMU_APER_FIELD_MASK << NV_MMU_APER_SHIFT);
static constexpr uint64_t NV_MMU_PDE_APER_VRAM   = 1ULL; /* PDE aperture: 0=invalid, 1=VRAM, 2=sysmem */
static constexpr uint64_t NV_MMU_PTE_APER_VRAM   = 0ULL; /* PTE aperture: 0=VRAM, 2=sysmem */
static constexpr uint32_t NV_MMU_PTE_KIND_SHIFT  = 56U;
/*
 * VER2 PDE child address mask preserves bits [51:4] (physical bits [55:8], i.e.
 * 256-byte alignment) because 32-entry 64 KiB LPT tables are only 256 B
 * (0x100) and RM-owned BAR tables may place LPTs on 256 B boundaries.
 */
static constexpr uint64_t NV_MMU_PDE_ADDR_MASK   = 0x000FFFFFFFFFFFF0ULL;
/* VER2 PTE frame address mask preserves bits [55:8] (physical bits [59:12], 4 KiB aligned). */
static constexpr uint64_t NV_MMU_PTE_ADDR_MASK   = 0x00FFFFFFFFFFFF00ULL;

static int mmu_default_ver(void) {
#ifndef NV_HOST_TEST
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (hw) {
    if (hw->mmu_ver == NV_MMU_VER_3)
      return NV_MMU_VER3;
    if (hw->mmu_ver == NV_MMU_VER_2)
      return NV_MMU_VER2;
    if (nv_arch_is_hopper_plus(hw->arch))
      return NV_MMU_VER3;
  }
#endif
  return NV_MMU_VER2;
}

/* ---- Default PT ops (coherent sysmem via DMAP, VRAM via PRAMIN) ---------- */
static uint64_t sys_alloc_pt(void *ctx, int *is_sysmem) {
  (void)ctx;
  uint64_t p = frame_alloc_zeroed();
  if (is_sysmem) *is_sysmem = 1;
  return p;
}

static void sys_free_pt(void *ctx, uint64_t phys, int is_sysmem) {
  (void)ctx;
  if (!phys) return;
#ifndef NV_HOST_TEST
  if (!is_sysmem) {
    nv_vram_free(phys, NV_PAGE_4K);
    return;
  }
#else
  (void)is_sysmem;
#endif
  frame_free(phys);
}

static void sys_write64(void *ctx, uint64_t pt_phys, int is_sysmem,
                        uint32_t off, uint64_t val) {
  (void)ctx;
#ifndef NV_HOST_TEST
  if (!is_sysmem) {
    /*
     * PRAMIN writes traverse BAR0 as posted PCIe writes; read back immediately
     * so updated VRAM PDEs (e.g. VER3 root PD4) reach FB before TLB flush.
     */
    uint64_t rb = 0;
    nv_pramin_write(pt_phys + off, &val, (uint32_t)sizeof(val));
    nv_pramin_read(pt_phys + off, &rb, (uint32_t)sizeof(rb));
    return;
  }
#else
  (void)is_sysmem;
#endif
  /*
   * All sysmem page tables use PCIe coherent snooped memory (SYS_COH), so
   * x86_64 GPU table walks observe CPU caches directly without per-PTE
   * clflush; nv_mmu_hw_flush_pdb() issues sfence prior to TLB invalidation.
   */
  volatile uint64_t *p = (volatile uint64_t *)((uint8_t *)phys_to_virt(pt_phys) + off);
  *p = val;
}

static uint64_t sys_read64(void *ctx, uint64_t pt_phys, int is_sysmem,
                           uint32_t off) {
  (void)ctx;
#ifndef NV_HOST_TEST
  if (!is_sysmem) {
    uint64_t val = 0;
    nv_pramin_read(pt_phys + off, &val, (uint32_t)sizeof(val));
    return val;
  }
#else
  (void)is_sysmem;
#endif
  volatile uint64_t *p = (volatile uint64_t *)((uint8_t *)phys_to_virt(pt_phys) + off);
  return *p;
}

static void sys_zero_pt(void *ctx, uint64_t pt_phys, int is_sysmem) {
  (void)ctx;
#ifndef NV_HOST_TEST
  if (!is_sysmem) {
    uint32_t rb = 0;
    nv_pramin_zero(pt_phys, NV_PAGE_4K);
    nv_pramin_read(pt_phys, &rb, (uint32_t)sizeof(rb));
    return;
  }
#else
  (void)is_sysmem;
#endif
  volatile uint64_t *p = (volatile uint64_t *)phys_to_virt(pt_phys);
  for (uint32_t i = 0; i < NV_MMU_PT_ENTRIES; i++) p[i] = 0;
}

static void default_flush_tlb(void *ctx, uint64_t pdb_phys, int is_sysmem, int is_bar) {
  (void)ctx;
  nv_mmu_hw_flush_pdb(pdb_phys, is_sysmem, is_bar);
}

/* ---- PDE / PTE Encoders & Decoders --------------------------------------- */
uint64_t nv_mmu_encode_pde_ver(int mmu_ver, uint64_t pt_phys, int is_sysmem) {
  if (!pt_phys) return 0;
  if (mmu_ver == NV_MMU_VER3) {
    /*
     * VER3 PDEs store physical addresses unshifted in [51:12] ([51:8] for LPT)
     * alongside aperture [2:1] and PCF [5:3] (cached VRAM / uncached coherent
     * sysmem, matching Linux gh100_vmm_pde()).
     */
    uint64_t v = pt_phys & NV_MMU_VER3_ADDR_BIG_MASK;
    return v | (is_sysmem ? NV_MMU_VER3_PDE_SYS_COH : NV_MMU_VER3_PDE_VRAM);
  }
  uint64_t v = (pt_phys >> NV_MMU_ADDR_SHIFT);
  if (is_sysmem)
    v |= NV_MMU_PDE_SYS_COH;
  else
    v |= NV_MMU_PDE_VRAM;
  return v;
}

uint64_t nv_mmu_encode_pte_ver(int mmu_ver, uint64_t phys, int target,
                               uint8_t kind, int ro, int priv) {
  if (mmu_ver == NV_MMU_VER3) {
    /*
     * VER3 PTEs store unshifted 4 KiB-aligned addresses in [51:12], 5-bit PCF
     * in [7:3] (ACD=1 atomic encodings 0x10..0x17, matching gh100_vmm_valid()),
     * and 4-bit memory KIND in [11:8].
     */
    int vol = (target == NV_MEM_TARGET_SYSMEM || target == NV_MEM_TARGET_SYSMEM_CACHED);
    uint64_t pcf = NV_MMU_VER3_PTE_PCF_ACD;
    if (ro)   pcf |= NV_MMU_VER3_PTE_PCF_RO;
    if (priv) pcf |= NV_MMU_VER3_PTE_PCF_PRIV;
    if (vol)  pcf |= NV_MMU_VER3_PTE_PCF_UNCACHED;

    uint64_t v = (phys & NV_MMU_VER3_ADDR_MASK) | NV_MMU_PTE_VALID;
    v |= vol ? NV_MMU_PTE_SYS_COH : NV_MMU_PTE_VRAM;
    v |= (pcf << NV_MMU_VER3_PTE_PCF_SHIFT);
    v |= (((uint64_t)kind & NV_MMU_VER3_PTE_KIND_MASK) << NV_MMU_VER3_PTE_KIND_SHIFT);
    return v;
  }
  uint64_t v = (phys >> NV_MMU_ADDR_SHIFT) | NV_MMU_PTE_VALID;
  if (target == NV_MEM_TARGET_SYSMEM)
    v |= NV_MMU_PTE_SYS_COH | NV_MMU_PTE_VOL;
  else if (target == NV_MEM_TARGET_SYSMEM_CACHED)
    v |= NV_MMU_PTE_SYS_COH;
  else
    v |= NV_MMU_PTE_VRAM;
  if (ro)
    v |= NV_MMU_PTE_RO;
  if (priv)
    v |= NV_MMU_PTE_PRIV;
  v |= ((uint64_t)kind << NV_MMU_PTE_KIND_SHIFT);
  return v;
}

uint64_t nv_mmu_encode_pde(uint64_t pt_phys, int is_sysmem) {
  return nv_mmu_encode_pde_ver(NV_MMU_VER2, pt_phys, is_sysmem);
}

uint64_t nv_mmu_encode_pte(uint64_t phys, int target, uint8_t kind, int ro, int priv) {
  return nv_mmu_encode_pte_ver(NV_MMU_VER2, phys, target, kind, ro, priv);
}

/* A valid directory pointer has VALID=0 (bit 0 distinguishes leaf PTEs) and aperture!=0. */
static inline int pde_is_valid_dir(uint64_t entry) {
  return !(entry & NV_MMU_PTE_VALID) && ((entry & NV_MMU_APER_MASK) != 0ULL);
}

/*
 * Decode child table physical address from a PDE. Preserves 256-byte alignment
 * on LPT PDEs (VER2 [51:4] << 4, VER3 unshifted [51:8]) so 256 B LPT tables in
 * RM-owned BAR hierarchies are not truncated to 4 KiB boundaries.
 */
static inline uint64_t pde_to_phys_ver(uint64_t pde, int mmu_ver, int is_big) {
  if ((pde & NV_MMU_APER_MASK) == 0ULL) return 0;
  if (mmu_ver == NV_MMU_VER3)
    return pde & (is_big ? NV_MMU_VER3_ADDR_BIG_MASK : NV_MMU_VER3_ADDR_MASK);
  return (pde & NV_MMU_PDE_ADDR_MASK) << NV_MMU_ADDR_SHIFT;
}

static inline uint64_t pte_to_phys_ver(uint64_t pte, int mmu_ver) {
  if (mmu_ver == NV_MMU_VER3)
    return pte & NV_MMU_VER3_ADDR_MASK;
  return (pte & NV_MMU_PTE_ADDR_MASK) << NV_MMU_ADDR_SHIFT;
}

static inline uint64_t mmu_pte_with_phys(int mmu_ver, uint64_t pte,
                                         uint64_t new_phys) {
  if (mmu_ver == NV_MMU_VER3)
    return (pte & ~NV_MMU_VER3_ADDR_MASK) | (new_phys & NV_MMU_VER3_ADDR_MASK);
  return (pte & ~NV_MMU_PTE_ADDR_MASK) |
         ((new_phys >> NV_MMU_ADDR_SHIFT) & NV_MMU_PTE_ADDR_MASK);
}

static inline void mmu_sfence(void) {
#ifndef NV_HOST_TEST
  __asm__ volatile("sfence" ::: "memory");
#endif
}

static inline uint64_t mmu_sparse_pd0_entry(int mmu_ver) {
  return (mmu_ver == NV_MMU_VER3) ? NV_MMU_VER3_PDE_PCF_SPARSE : NV_MMU_PTE_VOL;
}

static inline uint64_t mmu_sparse_pte_entry(int mmu_ver) {
  return (mmu_ver == NV_MMU_VER3) ? NV_MMU_VER3_PTE_PCF_SPARSE : NV_MMU_PTE_VOL;
}

static inline int pde_is_sysmem(uint64_t pde) {
  return ((pde >> NV_MMU_APER_SHIFT) & NV_MMU_APER_FIELD_MASK) != NV_MMU_PDE_APER_VRAM;
}

/* ---- Hardware TLB Invalidation (tu102_vmm_flush + g84_bar_flush) --------- */
#ifndef NV_HOST_TEST
/*
 * Ordering between g84_bar_flush and tu102_vmm_flush:
 *   1. Drain CPU/PBUS/PRAMIN/XBAR posted writes through L2/FB (NV_PBUS_FB_FLUSH
 *      for VRAM/BAR page tables, or sfence for coherent sysmem) so the GPU MMU
 *      page walker cannot fetch stale PDEs/PTEs.
 *   2. Program target PDB (phys >> 8, bit 1 = SYS_MEM_COHERENT) into VFN
 *      MMU_INVALIDATE_PDB_LO/HI and trigger MMU_INVALIDATE; poll bit 31 until
 *      the hub/GPC TLBs acknowledge completion.
 *   3. For BAR VMMs, wait for VFN_BAR_BIND_STATUS busy bits [3:2] to clear so
 *      subsequent BAR1/BAR2 CPU accesses use the invalidated mappings.
 */
static constexpr uint32_t NV_PBUS_FB_FLUSH              = 0x070000U;
static constexpr uint32_t NV_PBUS_FB_FLUSH_PENDING      = 0x00000001U;
static constexpr uint32_t NV_PBUS_FB_FLUSH_OUTSTANDING  = 0x00000002U;

static constexpr uint32_t NV_PRI_POISON_MASK            = 0xFFF00000U;
static constexpr uint32_t NV_PRI_POISON_PREFIX          = 0xBAD00000U;

static constexpr uint32_t NV_VFN_MMU_INVALIDATE_PDB_LO  = 0xB830A0U;
static constexpr uint32_t NV_VFN_MMU_INVALIDATE_PDB_HI  = 0xB830A4U;
static constexpr uint32_t NV_VFN_MMU_INVALIDATE         = 0xB830B0U;
static constexpr uint32_t NV_VFN_MMU_INV_TRIGGER        = 0x80000000U;
static constexpr uint32_t NV_VFN_MMU_INV_ALL_VA         = 0x00000001U; /* bit 0: ALL_VA */
static constexpr uint32_t NV_VFN_MMU_INV_ALL_PDB        = 0x00000002U; /* bit 1: ALL_PDB */
static constexpr uint32_t NV_VFN_MMU_INV_HUB_ONLY       = 0x00000004U; /* bit 2: HUBTLB_ONLY */
static constexpr uint32_t NV_VFN_MMU_INV_SYS_MEMBAR     = 0x00000040U; /* bit 6: SYS_MEMBAR */
static constexpr uint32_t NV_VFN_MMU_INV_ACK_GLOBALLY   = 0x00000080U; /* bits 8:7 = 1: ACK_GLOBALLY */
static constexpr uint32_t NV_VFN_MMU_INV_PDB_SHIFT      = 8U;
static constexpr uint64_t NV_VFN_MMU_INV_PDB_SYS_COH    = 2ULL;
static constexpr uint64_t NV_VFN_MMU_INV_PDB_LO32_MASK  = 0xFFFFFFFFULL;
static constexpr uint32_t NV_VFN_MMU_INV_PDB_HI32_SHIFT = 32U;

static constexpr uint32_t NV_VFN_BAR_BIND_STATUS        = 0xB80F50U;
static constexpr uint32_t NV_VFN_BAR_BIND_BUSY_MASK     = 0x0000000CU;

static constexpr uint32_t NV_MMU_FLUSH_POLL_LIMIT       = 2000000U;
static constexpr uint32_t NV_VFN_BAR_BIND_POLL_LIMIT    = 200000U;

static void nv_fb_flush_wait(void) {
  if (mmu_default_ver() == NV_MMU_VER3) {
    /*
     * NV_PBUS_FB_FLUSH (0x070000) is PRI-poisoned (0xBADF1100) on Hopper and
     * Blackwell; upstream r535_bar_flush() flushes posted VRAM/BAR writes via
     * a BAR2 readback once BAR2 is initialized (PRAMIN writes already read back).
     */
    nv_bar2_flush();
    return;
  }
  /* g84_bar_flush: flush PBUS/PRAMIN/XBAR writes through L2/FB before MMU walk. */
  nv_wr32(NV_PBUS_FB_FLUSH, NV_PBUS_FB_FLUSH_PENDING);
  for (uint32_t i = 0; i < NV_MMU_FLUSH_POLL_LIMIT; i++) {
    uint32_t v = nv_rd32(NV_PBUS_FB_FLUSH);
    if ((v & NV_PBUS_FB_FLUSH_OUTSTANDING) == 0U ||
        (v & NV_PRI_POISON_MASK) == NV_PRI_POISON_PREFIX)
      break;
    __asm__ volatile("pause");
  }
}

/* Leaf lock serializing BAR0 MMU PDB flush/invalidation sequences. */
static spinlock_t g_mmu_flush_lock;

void nv_mmu_hw_flush_pdb(uint64_t pdb_phys, int is_sysmem, int is_bar) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->ready || !hw->bar0 || !pdb_phys)
    return;

  /*
   * Always order coherent-sysmem PT writes (including VER3 PD3..SPT under VRAM
   * PD4). For non-BAR user VMMs on VER3, VRAM PD4 writes already perform an
   * immediate PRAMIN readback in sys_write64(), so only BAR VMMs require an
   * extra FB/BAR2 flush round-trip before TLB invalidation.
   */
  __asm__ volatile("sfence" ::: "memory");
  uint64_t fl = spinlock_acquire_irqsave(&g_mmu_flush_lock);
  if (is_bar)
    nv_fb_flush_wait();

  uint32_t type = NV_VFN_MMU_INV_ALL_VA;
  if (is_bar) {
    type |= NV_VFN_MMU_INV_ALL_PDB | NV_VFN_MMU_INV_HUB_ONLY;
  } else {
    /*
     * OpenRM kgmmuSetTlbInvalidateMembarWarParameters_TU102 (TU102..GB202):
     * user VMM TLB invalidations must set SYS_MEMBAR + ACK_GLOBALLY so TRIGGER
     * stays asserted until every GPC/TPC TLB acknowledges invalidation and
     * in-flight memory accesses drain.
     */
    type |= NV_VFN_MMU_INV_SYS_MEMBAR | NV_VFN_MMU_INV_ACK_GLOBALLY;
  }

  uint64_t pdb_lo = (pdb_phys >> NV_VFN_MMU_INV_PDB_SHIFT);
  if (is_sysmem)
    pdb_lo |= NV_VFN_MMU_INV_PDB_SYS_COH;

  nv_wr32(NV_VFN_MMU_INVALIDATE_PDB_LO,
          (uint32_t)(pdb_lo & NV_VFN_MMU_INV_PDB_LO32_MASK));
  nv_wr32(NV_VFN_MMU_INVALIDATE_PDB_HI,
          (uint32_t)(pdb_lo >> NV_VFN_MMU_INV_PDB_HI32_SHIFT));
  nv_wr32(NV_VFN_MMU_INVALIDATE, NV_VFN_MMU_INV_TRIGGER | type);

  for (uint32_t i = 0; i < NV_MMU_FLUSH_POLL_LIMIT; i++) {
    if (!(nv_rd32(NV_VFN_MMU_INVALIDATE) & NV_VFN_MMU_INV_TRIGGER))
      break;
    if ((i & NV_MMU_TLB_POLL_MASK) == 0U)
      mmu_tlb_poll();
    __asm__ volatile("pause");
  }

  /*
   * Legacy Turing/Ampere/Ada VFN_BAR_BIND_STATUS (0xB80F50) was replaced on
   * Hopper/Blackwell (MMU VER3) by split BAR1/BAR2_BLOCK_LOW_ADDR registers,
   * and GSP-RM manages BAR bindings directly (r535_bar wait is a no-op).
   */
  if (is_bar && mmu_default_ver() == NV_MMU_VER2) {
    for (uint32_t i = 0; i < NV_VFN_BAR_BIND_POLL_LIMIT; i++) {
      uint32_t bstat = nv_rd32(NV_VFN_BAR_BIND_STATUS);
      if ((bstat & NV_VFN_BAR_BIND_BUSY_MASK) == 0U ||
          (bstat & NV_PRI_POISON_MASK) == NV_PRI_POISON_PREFIX)
        break;
      __asm__ volatile("pause");
    }
  }
  spinlock_release_irqrestore(&g_mmu_flush_lock, fl);
}
#endif

static inline void vmm_pt_lock(struct nv_vmm *vmm) {
#ifndef NV_HOST_TEST
  if (vmm && !vmm->is_bar)
    spinlock_acquire(&vmm->lock);
#else
  (void)vmm;
#endif
}

static inline void vmm_pt_unlock(struct nv_vmm *vmm) {
#ifndef NV_HOST_TEST
  if (vmm && !vmm->is_bar)
    spinlock_release(&vmm->lock);
#else
  (void)vmm;
#endif
}

void nv_mmu_flush_tlb(struct nv_vmm *vmm) {
  if (!vmm || !vmm->used || !vmm->ops.flush_tlb)
    return;
  vmm->ops.flush_tlb(vmm->ops_ctx, vmm->pdb_phys, vmm->pdb_sysmem, vmm->is_bar);
}

/* ---- VMM Lifecycle ------------------------------------------------------- */
static void mmu_fill_default_ops(struct nv_vmm_pt_ops *dst,
                                 const struct nv_vmm_pt_ops *src) {
  if (src) {
    *dst = *src;
  } else {
    dst->alloc_pt = sys_alloc_pt;
    dst->free_pt = sys_free_pt;
    dst->write64 = sys_write64;
    dst->write64_batch = 0;
    dst->read64 = sys_read64;
    dst->zero_pt = sys_zero_pt;
    dst->flush_tlb = default_flush_tlb;
  }
}

int nv_mmu_create_vmm_ver(struct nv_vmm *vmm, uint64_t external_pdb_phys,
                          int pdb_sysmem, int is_bar, int sysmem_pts,
                          int mmu_ver, const struct nv_vmm_pt_ops *ops,
                          void *ops_ctx) {
  if (!vmm || (mmu_ver != NV_MMU_VER2 && mmu_ver != NV_MMU_VER3))
    return -EINVAL;
#ifndef NV_HOST_TEST
  spinlock_init(&vmm->lock);
#endif
  vmm->used = 1;
  vmm->is_bar = is_bar;
  vmm->sysmem_pts = sysmem_pts;
  vmm->mmu_ver = mmu_ver;
  vmm->pd4_cache[0] = 0;
  vmm->pd4_cache[1] = 0;
  vmm->pd4_cache_en = 0;
  vmm->has_l2_sysmem = 0;
  vmm->rm_vaspace_handle = 0;
  vmm->rm_client = 0;
  vmm->rm_device = 0;
  vmm->rm_subdevice = 0;
  vmm->kernel_managed_addr = 0;
  vmm->kernel_managed_size = 0;
  vmm->gr_va_next = 0;
  vmm->ops_ctx = ops_ctx;
  vmm->root_node = 0;
  vmm->sparse_dir_phys = 0;
  vmm->sparse_cnt = 0;
  vmm->sparse_pages = 0;
  mmu_fill_default_ops(&vmm->ops, ops);

  if (external_pdb_phys) {
    vmm->pdb_phys = external_pdb_phys;
    vmm->pdb_sysmem = pdb_sysmem;
  } else {
#ifndef NV_HOST_TEST
    /*
     * On Hopper/Blackwell (MMU VER3), allocate the 2-entry root PD4 table in
     * VRAM so NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY binds APERTURE_VIDMEM
     * (matching Linux r535_mmu_vaspace_new()), while keeping child PD3..SPT
     * tables in fast coherent sysmem. Cache the 2 PD4 entries in RAM so hot
     * walks never incur repeated BAR0 PRAMIN reads.
     */
    const struct nv_hw_info *hw = nv_get_hw_info();
    if (!ops && !is_bar && mmu_ver == NV_MMU_VER3 &&
        hw && hw->ready && hw->bar0 && nv_vram_total_bytes() > 0) {
      uint64_t pdb = 0;
      if (nv_vram_alloc(NV_PAGE_4K, NV_PAGE_4K, &pdb) == 0 && pdb != 0) {
        vmm->ops.zero_pt(vmm->ops_ctx, pdb, 0);
        vmm->pdb_phys = pdb;
        vmm->pdb_sysmem = 0;
        vmm->pd4_cache_en = 1;
        return 0;
      }
    }
#endif
    int sm = pdb_sysmem;
    uint64_t pdb = vmm->ops.alloc_pt(vmm->ops_ctx, &sm);
    if (!pdb) {
      vmm->used = 0;
      return -ENOMEM;
    }
    vmm->ops.zero_pt(vmm->ops_ctx, pdb, sm);
    vmm->pdb_phys = pdb;
    vmm->pdb_sysmem = sm;
    if (!is_bar && mmu_ver == NV_MMU_VER3 && !sm)
      vmm->pd4_cache_en = 1;
  }
  return 0;
}

int nv_mmu_create_vmm_with_pdb(struct nv_vmm *vmm, uint64_t external_pdb_phys,
                                int pdb_sysmem, int is_bar, int sysmem_pts,
                                const struct nv_vmm_pt_ops *ops, void *ops_ctx) {
  return nv_mmu_create_vmm_ver(vmm, external_pdb_phys, pdb_sysmem, is_bar,
                               sysmem_pts, mmu_default_ver(), ops, ops_ctx);
}

int nv_mmu_create_vmm(struct nv_vmm *vmm, int is_bar, int sysmem_pts,
                      const struct nv_vmm_pt_ops *ops, void *ops_ctx) {
  return nv_mmu_create_vmm_with_pdb(vmm, 0, sysmem_pts, is_bar, sysmem_pts,
                                    ops, ops_ctx);
}

static void mmu_free_pd0_subtables(struct nv_vmm *vmm, uint64_t pd0_phys, int pd0_sm) {
  for (uint32_t i = 0; i < NV_MMU_PD0_ENTRIES; i++) {
    uint32_t off = i * NV_MMU_PD0_ENTRY_BYTES;
    uint64_t w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                  off + NV_MMU_PD0_WORD0_OFF);
    uint64_t w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                  off + NV_MMU_PD0_WORD1_OFF);
    /* w0 is LPT PDE if VALID==0 and aperture!=0; w1 is SPT PDE. */
    if (pde_is_valid_dir(w0)) {
      uint64_t lpt = pde_to_phys_ver(w0, vmm->mmu_ver, 1);
      if (lpt) vmm->ops.free_pt(vmm->ops_ctx, lpt, pde_is_sysmem(w0));
    }
    if (pde_is_valid_dir(w1)) {
      uint64_t spt = pde_to_phys_ver(w1, vmm->mmu_ver, 0);
      if (spt) vmm->ops.free_pt(vmm->ops_ctx, spt, pde_is_sysmem(w1));
    }
  }
}

static void mmu_free_level(struct nv_vmm *vmm, uint64_t pt_phys, int pt_sm, int level) {
  if (!pt_phys) return;
  if (level == NV_MMU_LVL_PD0) {
    mmu_free_pd0_subtables(vmm, pt_phys, pt_sm);
    vmm->ops.free_pt(vmm->ops_ctx, pt_phys, pt_sm);
    return;
  }
  /*
   * Root entry counts differ by MMU version: VER3 PD4 has 2 entries and PD3
   * has 512 entries, whereas VER2 PD3 is the root with only 4 entries.
   */
  uint32_t n = NV_MMU_PT_ENTRIES;
  if (level == NV_MMU_LVL_PD4)
    n = NV_MMU_PD4_ENTRIES;
  else if (level == NV_MMU_LVL_PD3 && vmm->mmu_ver == NV_MMU_VER2)
    n = NV_MMU_VER2_PD3_ENTRIES;
  for (uint32_t i = 0; i < n; i++) {
    uint64_t pde = vmm->ops.read64(vmm->ops_ctx, pt_phys, pt_sm, i * NV_MMU_ENTRY_BYTES);
    if (pde_is_valid_dir(pde)) {
      uint64_t child = pde_to_phys_ver(pde, vmm->mmu_ver, 0);
      if (child) mmu_free_level(vmm, child, pde_is_sysmem(pde), level - 1);
    }
  }
  vmm->ops.free_pt(vmm->ops_ctx, pt_phys, pt_sm);
}

static void mmu_sparse_free_all(struct nv_vmm *vmm) {
  if (vmm->sparse_dir_phys) {
    uint64_t *dir = (uint64_t *)phys_to_virt(vmm->sparse_dir_phys);
    for (uint32_t i = 0; i < vmm->sparse_pages; i++) {
      if (dir[i]) {
        frame_free(dir[i]);
        dir[i] = 0;
      }
    }
    frame_free(vmm->sparse_dir_phys);
    vmm->sparse_dir_phys = 0;
  }
  vmm->sparse_cnt = 0;
  vmm->sparse_pages = 0;
}

void nv_mmu_destroy_vmm(struct nv_vmm *vmm) {
  if (!vmm)
    return;
  vmm_pt_lock(vmm);
  if (!vmm->used) {
    vmm_pt_unlock(vmm);
    return;
  }
  mmu_sparse_free_all(vmm);
  if (vmm->pdb_phys) {
    int root_lvl = (vmm->mmu_ver == NV_MMU_VER3) ? NV_MMU_LVL_PD4 : NV_MMU_LVL_PD3;
    mmu_free_level(vmm, vmm->pdb_phys, vmm->pdb_sysmem, root_lvl);
  }
  vmm->pdb_phys = 0;
  vmm->pd4_cache[0] = 0;
  vmm->pd4_cache[1] = 0;
  vmm->pd4_cache_en = 0;
  vmm->used = 0;
  vmm_pt_unlock(vmm);
}

/* ---- Page Table Walk & Allocation ---------------------------------------- */
static int mmu_ensure_child(struct nv_vmm *vmm, uint64_t parent_phys, int parent_sm,
                            uint32_t off, int is_big,
                            uint64_t *child_phys, int *child_sm) {
  uint64_t entry = vmm->ops.read64(vmm->ops_ctx, parent_phys, parent_sm, off);
  if (pde_is_valid_dir(entry)) {
    *child_phys = pde_to_phys_ver(entry, vmm->mmu_ver, is_big);
    *child_sm = pde_is_sysmem(entry);
    return 0;
  }
  int sm = vmm->sysmem_pts;
  uint64_t pt = vmm->ops.alloc_pt(vmm->ops_ctx, &sm);
  if (!pt)
    return -ENOMEM;
  vmm->ops.zero_pt(vmm->ops_ctx, pt, sm);
  vmm->ops.write64(vmm->ops_ctx, parent_phys, parent_sm, off,
                   nv_mmu_encode_pde_ver(vmm->mmu_ver, pt, sm));
  *child_phys = pt;
  *child_sm = sm;
  return 0;
}

/*
 * Walk upper directories down to the PD0 table:
 *   VER2: PD3 [48:47] -> PD2 [46:38] -> PD1 [37:29]
 *   VER3: PD4 [56:56] -> PD3 [55:47] -> PD2 [46:38] -> PD1 [37:29]
 */
static int mmu_walk_to_pd0(struct nv_vmm *vmm, uint64_t va, int create,
                           uint64_t *pd0_phys, int *pd0_sm) {
  uint32_t idxs[NV_MMU_MAX_UPPER_LEVELS];
  uint32_t depth;

  if (vmm->mmu_ver == NV_MMU_VER3) {
    idxs[0] = (uint32_t)((va >> NV_MMU_PD4_SHIFT) & NV_MMU_PD4_MASK);
    idxs[1] = (uint32_t)((va >> NV_MMU_PD3_SHIFT) & NV_MMU_VER3_PD3_MASK);
    idxs[2] = (uint32_t)((va >> NV_MMU_PD2_SHIFT) & NV_MMU_PD2_MASK);
    idxs[3] = (uint32_t)((va >> NV_MMU_PD1_SHIFT) & NV_MMU_PD1_MASK);
    depth = NV_MMU_VER3_UPPER_LEVELS;
  } else {
    idxs[0] = (uint32_t)((va >> NV_MMU_PD3_SHIFT) & NV_MMU_VER2_PD3_MASK);
    idxs[1] = (uint32_t)((va >> NV_MMU_PD2_SHIFT) & NV_MMU_PD2_MASK);
    idxs[2] = (uint32_t)((va >> NV_MMU_PD1_SHIFT) & NV_MMU_PD1_MASK);
    depth = NV_MMU_VER2_UPPER_LEVELS;
  }

  uint64_t cur_p = vmm->pdb_phys;
  int cur_sm = vmm->pdb_sysmem;

  for (uint32_t lvl = 0; lvl < depth; lvl++) {
    uint32_t off = idxs[lvl] * NV_MMU_ENTRY_BYTES;
    if (lvl == 0U && vmm->pd4_cache_en && vmm->mmu_ver == NV_MMU_VER3) {
      uint64_t cached = vmm->pd4_cache[idxs[0]];
      if (pde_is_valid_dir(cached)) {
        cur_p = pde_to_phys_ver(cached, vmm->mmu_ver, 0);
        cur_sm = pde_is_sysmem(cached);
        if (!cur_p) return -ENOENT;
        continue;
      }
      if (!create)
        return -ENOENT;
      if (mmu_ensure_child(vmm, cur_p, cur_sm, off, 0, &cur_p, &cur_sm) != 0)
        return -ENOMEM;
      vmm->pd4_cache[idxs[0]] = nv_mmu_encode_pde_ver(vmm->mmu_ver, cur_p, cur_sm);
      continue;
    }
    if (create) {
      if (mmu_ensure_child(vmm, cur_p, cur_sm, off, 0, &cur_p, &cur_sm) != 0)
        return -ENOMEM;
    } else {
      uint64_t e = vmm->ops.read64(vmm->ops_ctx, cur_p, cur_sm, off);
      if (!pde_is_valid_dir(e))
        return -ENOENT;
      cur_p = pde_to_phys_ver(e, vmm->mmu_ver, 0);
      cur_sm = pde_is_sysmem(e);
      if (!cur_p) return -ENOENT;
    }
  }
  *pd0_phys = cur_p;
  *pd0_sm = cur_sm;
  return 0;
}

/*
 * Flush GPU TLBs and free any LPT/SPT subtables displaced when replacing an
 * entire 2 MiB PD0 entry (2M leaf map, 2M sparse map, or 2M unmap). Skip for
 * BAR VMMs because GSP-RM owns the pre-existing BAR page-table hierarchy.
 */
static void mmu_free_replaced_pd0(struct nv_vmm *vmm, uint64_t old0,
                                  uint64_t old1) {
  if (vmm->is_bar)
    return;
  int free0 = pde_is_valid_dir(old0);
  int free1 = pde_is_valid_dir(old1);
  if (!free0 && !free1)
    return;
  mmu_sfence();
  nv_mmu_flush_tlb(vmm);
  if (free0) {
    uint64_t t = pde_to_phys_ver(old0, vmm->mmu_ver, 1);
    if (t) vmm->ops.free_pt(vmm->ops_ctx, t, pde_is_sysmem(old0));
  }
  if (free1) {
    uint64_t t = pde_to_phys_ver(old1, vmm->mmu_ver, 0);
    if (t) vmm->ops.free_pt(vmm->ops_ctx, t, pde_is_sysmem(old1));
  }
}

/*
 * Ensure PD0 word0 points to a 64 KiB LPT directory, splitting any existing
 * 2 MiB sparse PDE or 2 MiB valid leaf PTE into 32 identical 64 KiB LPT
 * entries so untouched sibling 64 KiB slots preserve their exact translation
 * (or sparse semantics) without any transient fault window.
 */
static int mmu_split_pd0_to_lpt(struct nv_vmm *vmm, uint64_t pd0_phys,
                                int pd0_sm, uint32_t pd0_off,
                                uint64_t *lpt_phys_out, int *lpt_sm_out) {
  uint64_t sparse_pd0 = mmu_sparse_pd0_entry(vmm->mmu_ver);
  uint64_t sparse_pte = mmu_sparse_pte_entry(vmm->mmu_ver);
  uint64_t w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                pd0_off + NV_MMU_PD0_WORD0_OFF);
  if (w0 != sparse_pd0 && !(w0 & NV_MMU_PTE_VALID))
    return mmu_ensure_child(vmm, pd0_phys, pd0_sm,
                            pd0_off + NV_MMU_PD0_WORD0_OFF,
                            1, lpt_phys_out, lpt_sm_out);

  int sm = vmm->sysmem_pts;
  uint64_t lpt = vmm->ops.alloc_pt(vmm->ops_ctx, &sm);
  if (!lpt)
    return -ENOMEM;
  vmm->ops.zero_pt(vmm->ops_ctx, lpt, sm);
  if (w0 == sparse_pd0) {
    for (uint32_t i = 0; i < NV_MMU_LPT_ENTRIES; i++)
      vmm->ops.write64(vmm->ops_ctx, lpt, sm, i * NV_MMU_ENTRY_BYTES, sparse_pte);
  } else {
    uint64_t base_pa = pte_to_phys_ver(w0, vmm->mmu_ver) & ~(NV_PAGE_2M - 1ULL);
    for (uint32_t i = 0; i < NV_MMU_LPT_ENTRIES; i++) {
      uint64_t e = mmu_pte_with_phys(vmm->mmu_ver, w0,
                                     base_pa + ((uint64_t)i << NV_MMU_LPT_SHIFT));
      vmm->ops.write64(vmm->ops_ctx, lpt, sm, i * NV_MMU_ENTRY_BYTES, e);
    }
  }
  mmu_sfence();
  vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm,
                   pd0_off + NV_MMU_PD0_WORD0_OFF,
                   nv_mmu_encode_pde_ver(vmm->mmu_ver, lpt, sm));
  *lpt_phys_out = lpt;
  *lpt_sm_out = sm;
  return 0;
}

/*
 * Ensure PD0 word1 points to a 4 KiB SPT directory, splitting any existing
 * 2 MiB sparse PDE or 2 MiB valid leaf PTE in PD0 word0 into 512 identical
 * 4 KiB SPT entries and publishing word1 before clearing word0.
 */
static int mmu_split_pd0_to_spt(struct nv_vmm *vmm, uint64_t pd0_phys,
                                int pd0_sm, uint32_t pd0_off,
                                uint64_t *spt_phys_out, int *spt_sm_out) {
  uint64_t sparse_pd0 = mmu_sparse_pd0_entry(vmm->mmu_ver);
  uint64_t sparse_pte = mmu_sparse_pte_entry(vmm->mmu_ver);
  uint64_t w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                pd0_off + NV_MMU_PD0_WORD0_OFF);
  if (w0 != sparse_pd0 && !(w0 & NV_MMU_PTE_VALID))
    return mmu_ensure_child(vmm, pd0_phys, pd0_sm,
                            pd0_off + NV_MMU_PD0_WORD1_OFF,
                            0, spt_phys_out, spt_sm_out);

  uint64_t w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                pd0_off + NV_MMU_PD0_WORD1_OFF);
  uint64_t spt = 0;
  int sm = 0;
  int is_new = 0;
  if (pde_is_valid_dir(w1)) {
    spt = pde_to_phys_ver(w1, vmm->mmu_ver, 0);
    sm = pde_is_sysmem(w1);
  } else {
    sm = vmm->sysmem_pts;
    spt = vmm->ops.alloc_pt(vmm->ops_ctx, &sm);
    if (!spt)
      return -ENOMEM;
    vmm->ops.zero_pt(vmm->ops_ctx, spt, sm);
    is_new = 1;
  }

  if (w0 == sparse_pd0) {
    if (is_new) {
      if (vmm->ops.write64_batch) {
        uint64_t buf[NV_MMU_BATCH_PTES];
        for (uint32_t b = 0; b < NV_MMU_BATCH_PTES; b++) buf[b] = sparse_pte;
        for (uint32_t i = 0; i < NV_MMU_PT_ENTRIES; i += NV_MMU_BATCH_PTES)
          vmm->ops.write64_batch(vmm->ops_ctx, spt, sm,
                                 i * NV_MMU_ENTRY_BYTES, buf, NV_MMU_BATCH_PTES);
      } else {
        for (uint32_t i = 0; i < NV_MMU_PT_ENTRIES; i++)
          vmm->ops.write64(vmm->ops_ctx, spt, sm,
                           i * NV_MMU_ENTRY_BYTES, sparse_pte);
      }
    } else {
      for (uint32_t i = 0; i < NV_MMU_PT_ENTRIES; i++) {
        uint32_t off = i * NV_MMU_ENTRY_BYTES;
        if (vmm->ops.read64(vmm->ops_ctx, spt, sm, off) == 0ULL)
          vmm->ops.write64(vmm->ops_ctx, spt, sm, off, sparse_pte);
      }
    }
  } else {
    uint64_t base_pa = pte_to_phys_ver(w0, vmm->mmu_ver) & ~(NV_PAGE_2M - 1ULL);
    if (vmm->ops.write64_batch) {
      uint64_t buf[NV_MMU_BATCH_PTES];
      for (uint32_t i = 0; i < NV_MMU_PT_ENTRIES; i += NV_MMU_BATCH_PTES) {
        for (uint32_t b = 0; b < NV_MMU_BATCH_PTES; b++) {
          buf[b] = mmu_pte_with_phys(
              vmm->mmu_ver, w0,
              base_pa + ((uint64_t)(i + b) << NV_MMU_PAGE_4K_SHIFT));
        }
        vmm->ops.write64_batch(vmm->ops_ctx, spt, sm,
                               i * NV_MMU_ENTRY_BYTES, buf, NV_MMU_BATCH_PTES);
      }
    } else {
      for (uint32_t i = 0; i < NV_MMU_PT_ENTRIES; i++) {
        uint64_t e = mmu_pte_with_phys(
            vmm->mmu_ver, w0, base_pa + ((uint64_t)i << NV_MMU_PAGE_4K_SHIFT));
        vmm->ops.write64(vmm->ops_ctx, spt, sm, i * NV_MMU_ENTRY_BYTES, e);
      }
    }
  }

  mmu_sfence();
  if (is_new) {
    vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm,
                     pd0_off + NV_MMU_PD0_WORD1_OFF,
                     nv_mmu_encode_pde_ver(vmm->mmu_ver, spt, sm));
    mmu_sfence();
  }
  vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm,
                   pd0_off + NV_MMU_PD0_WORD0_OFF, 0ULL);
  *spt_phys_out = spt;
  *spt_sm_out = sm;
  return 0;
}

/*
 * Split a single non-zero 64 KiB LPT entry (either a valid 64 KiB PTE or a
 * 64 KiB sparse PTE) down into its 16 corresponding 4 KiB SPT slots before
 * clearing the LPT entry. Guarantees that subsequent 4 KiB maps, sparse maps,
 * or partial unmaps inside that 64 KiB span never destroy untouched sibling
 * 4 KiB translations or downgrade sparse siblings into faulting zero PTEs.
 */
static void mmu_split_lpt_slot_to_spt(struct nv_vmm *vmm, uint64_t lpt_phys,
                                      int lpt_sm, uint32_t lpti,
                                      uint64_t spt_phys, int spt_sm) {
  uint32_t loff = lpti * NV_MMU_ENTRY_BYTES;
  uint64_t old_lpt = vmm->ops.read64(vmm->ops_ctx, lpt_phys, lpt_sm, loff);
  if (old_lpt == 0ULL)
    return;

  uint64_t sparse_pte = mmu_sparse_pte_entry(vmm->mmu_ver);
  uint32_t spti0 = lpti * NV_MMU_SPT_PER_LPT;
  uint64_t fill[NV_MMU_SPT_PER_LPT];
  if (old_lpt == sparse_pte) {
    for (uint32_t s = 0; s < NV_MMU_SPT_PER_LPT; s++)
      fill[s] = sparse_pte;
  } else if (old_lpt & NV_MMU_PTE_VALID) {
    uint64_t base_pa = pte_to_phys_ver(old_lpt, vmm->mmu_ver) & ~(NV_PAGE_64K - 1ULL);
    for (uint32_t s = 0; s < NV_MMU_SPT_PER_LPT; s++)
      fill[s] = mmu_pte_with_phys(vmm->mmu_ver, old_lpt,
                                  base_pa + ((uint64_t)s << NV_MMU_PAGE_4K_SHIFT));
  } else {
    vmm->ops.write64(vmm->ops_ctx, lpt_phys, lpt_sm, loff, 0ULL);
    return;
  }

  if (vmm->ops.write64_batch) {
    vmm->ops.write64_batch(vmm->ops_ctx, spt_phys, spt_sm,
                           spti0 * NV_MMU_ENTRY_BYTES, fill, NV_MMU_SPT_PER_LPT);
  } else {
    for (uint32_t s = 0; s < NV_MMU_SPT_PER_LPT; s++)
      vmm->ops.write64(vmm->ops_ctx, spt_phys, spt_sm,
                       (spti0 + s) * NV_MMU_ENTRY_BYTES, fill[s]);
  }
  mmu_sfence();
  vmm->ops.write64(vmm->ops_ctx, lpt_phys, lpt_sm, loff, 0ULL);
}

/* ---- Mapping ------------------------------------------------------------- */
static int nv_mmu_map_range_locked(struct nv_vmm *vmm, uint64_t gpu_va,
                                   uint64_t size, uint32_t page_size,
                                   int target, uint64_t phys_contig,
                                   const struct nv_gart_bo *gart_bo,
                                   uint64_t bo_offset, uint8_t kind, int ro,
                                   int priv) {
  if (!vmm || !vmm->used || size == 0)
    return -EINVAL;
  if (page_size != NV_PAGE_4K && page_size != NV_PAGE_64K && page_size != NV_PAGE_2M)
    return -EINVAL;
  if ((gpu_va & (page_size - 1ULL)) || (size & (page_size - 1ULL)))
    return -EINVAL;
  if (gpu_va + size < gpu_va)
    return -EINVAL;
  if (gart_bo &&
      ((bo_offset & (NV_PAGE_4K - 1ULL)) || bo_offset > gart_bo->size ||
       size > gart_bo->size - bo_offset))
    return -EINVAL;
  if ((target == NV_MEM_TARGET_SYSMEM || target == NV_MEM_TARGET_SYSMEM_CACHED) &&
      !gart_bo && !phys_contig)
    return -EINVAL;
  if (target == NV_MEM_TARGET_SYSMEM_CACHED && !vmm->has_l2_sysmem)
    __atomic_store_n(&vmm->has_l2_sysmem, 1U, __ATOMIC_RELEASE);

  uint64_t cached_pd0_va = NV_MMU_VA_TAG_INVALID;
  uint64_t pd0_phys = 0;
  int pd0_sm = 0;
  uint64_t cached_spt_va = NV_MMU_VA_TAG_INVALID;
  uint64_t cached_spt_phys = 0;
  int cached_spt_sm = 0;
  uint64_t cached_lpt_phys = 0;
  int cached_lpt_sm = 0;
  uint32_t cached_lpti = NV_MMU_LPTI_INVALID;

  uint64_t off = 0;
  uint32_t iters = 0;
  while (off < size) {
    if ((++iters & NV_MMU_TLB_POLL_MASK) == 0U)
      mmu_tlb_poll();
    uint64_t va = gpu_va + off;
    uint64_t pd0_tag = va & ~(NV_PAGE_2M - 1ULL);
    if (pd0_tag != cached_pd0_va) {
      if (mmu_walk_to_pd0(vmm, va, 1, &pd0_phys, &pd0_sm) != 0)
        return -ENOMEM;
      cached_pd0_va = pd0_tag;
      cached_spt_va = NV_MMU_VA_TAG_INVALID;
    }

    uint32_t i0 = (uint32_t)((va >> NV_MMU_PD0_SHIFT) & NV_MMU_PD0_MASK);
    uint32_t pd0_off = i0 * NV_MMU_PD0_ENTRY_BYTES;

    uint64_t pa = 0;
    if (gart_bo) {
      /* If page_size > 4K on a scatter-gather GART BO, check contiguity or fall back to 4K */
      uint64_t p0 = nv_gart_page_phys(gart_bo, (bo_offset + off) >> NV_MMU_PAGE_4K_SHIFT);
      if (!p0) return -EINVAL;
      pa = p0;
      if (page_size > NV_PAGE_4K && !gart_bo->contig) {
        uint64_t sub_pages = page_size >> NV_MMU_PAGE_4K_SHIFT;
        int is_contig = 1;
        for (uint64_t s = 1; s < sub_pages; s++) {
          if (nv_gart_page_phys(gart_bo, ((bo_offset + off) >> NV_MMU_PAGE_4K_SHIFT) + s) !=
              p0 + (s << NV_MMU_PAGE_4K_SHIFT)) {
            is_contig = 0;
            break;
          }
        }
        if (!is_contig) {
          /* Map this chunk as 4K pages */
          int rc = nv_mmu_map_range_locked(vmm, va, page_size, NV_PAGE_4K, target, 0,
                                           gart_bo, bo_offset + off, kind, ro, priv);
          if (rc != 0) return rc;
          cached_spt_va = NV_MMU_VA_TAG_INVALID;
          off += page_size;
          continue;
        }
      }
    } else {
      pa = phys_contig + bo_offset + off;
    }

    if (page_size == NV_PAGE_2M) {
      if (pa & (NV_PAGE_2M - 1ULL)) {
        int rc = nv_mmu_map_range_locked(vmm, va, NV_PAGE_2M, NV_PAGE_4K, target,
                                         phys_contig, gart_bo, bo_offset + off,
                                         kind, ro, priv);
        if (rc != 0) return rc;
        cached_spt_va = NV_MMU_VA_TAG_INVALID;
        off += NV_PAGE_2M;
        continue;
      }
      uint64_t pte = nv_mmu_encode_pte_ver(vmm->mmu_ver, pa, target, kind, ro, priv);
      uint64_t old0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                      pd0_off + NV_MMU_PD0_WORD0_OFF);
      uint64_t old1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                      pd0_off + NV_MMU_PD0_WORD1_OFF);
      vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm,
                       pd0_off + NV_MMU_PD0_WORD0_OFF, pte);
      vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm,
                       pd0_off + NV_MMU_PD0_WORD1_OFF, 0ULL);
      mmu_free_replaced_pd0(vmm, old0, old1);
      off += NV_PAGE_2M;
      continue;
    }

    if (page_size == NV_PAGE_64K) {
      if (pa & (NV_PAGE_64K - 1ULL)) {
        int rc = nv_mmu_map_range_locked(vmm, va, NV_PAGE_64K, NV_PAGE_4K, target,
                                         phys_contig, gart_bo, bo_offset + off,
                                         kind, ro, priv);
        if (rc != 0) return rc;
        cached_spt_va = NV_MMU_VA_TAG_INVALID;
        off += NV_PAGE_64K;
        continue;
      }
      uint64_t lpt_phys = 0;
      int lpt_sm = 0;
      if (mmu_split_pd0_to_lpt(vmm, pd0_phys, pd0_sm, pd0_off,
                               &lpt_phys, &lpt_sm) != 0)
        return -ENOMEM;
      uint32_t lpti = (uint32_t)((va >> NV_MMU_LPT_SHIFT) & NV_MMU_LPT_MASK);
      uint64_t pte = nv_mmu_encode_pte_ver(vmm->mmu_ver, pa, target, kind, ro, priv);
      vmm->ops.write64(vmm->ops_ctx, lpt_phys, lpt_sm, lpti * NV_MMU_ENTRY_BYTES, pte);
      /* Clear overlapping 4K SPT slots so pre-existing SPTs do not shadow LPT. */
      uint64_t w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                    pd0_off + NV_MMU_PD0_WORD1_OFF);
      if (pde_is_valid_dir(w1)) {
        uint64_t spt_phys = pde_to_phys_ver(w1, vmm->mmu_ver, 0);
        int spt_sm = pde_is_sysmem(w1);
        uint32_t spti0 = lpti * NV_MMU_SPT_PER_LPT;
        for (uint32_t s = 0; s < NV_MMU_SPT_PER_LPT; s++) {
          uint32_t soff = (spti0 + s) * NV_MMU_ENTRY_BYTES;
          if (vmm->ops.read64(vmm->ops_ctx, spt_phys, spt_sm, soff) != 0ULL)
            vmm->ops.write64(vmm->ops_ctx, spt_phys, spt_sm, soff, 0ULL);
        }
      }
      off += NV_PAGE_64K;
      continue;
    }

    /* NV_PAGE_4K (SPT): reuse cached SPT/LPT handles across the same 2 MiB span. */
    if (pd0_tag != cached_spt_va) {
      if (mmu_split_pd0_to_spt(vmm, pd0_phys, pd0_sm, pd0_off,
                               &cached_spt_phys, &cached_spt_sm) != 0)
        return -ENOMEM;
      /*
       * On VER2/VER3 dual-table PD0, hardware checks LPT (word0) before SPT
       * (word1). Cache any valid LPT pointer for per-64K splitting below; any
       * 2 MiB leaf or 2 MiB sparse PDE in word0 was already split into SPT and
       * cleared by mmu_split_pd0_to_spt().
       */
      uint64_t w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                    pd0_off + NV_MMU_PD0_WORD0_OFF);
      if (pde_is_valid_dir(w0)) {
        cached_lpt_phys = pde_to_phys_ver(w0, vmm->mmu_ver, 1);
        cached_lpt_sm = pde_is_sysmem(w0);
      } else {
        cached_lpt_phys = 0;
        cached_lpt_sm = 0;
        if (w0 != 0ULL)
          vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm,
                           pd0_off + NV_MMU_PD0_WORD0_OFF, 0ULL);
      }
      cached_spt_va = pd0_tag;
      cached_lpti = NV_MMU_LPTI_INVALID;
    }
    if (vmm->ops.write64_batch) {
      uint32_t spti = (uint32_t)((va >> NV_MMU_SPT_SHIFT) & NV_MMU_SPT_MASK);
      uint64_t rem_pages = (size - off) >> NV_MMU_PAGE_4K_SHIFT;
      uint32_t spt_avail = NV_MMU_PT_ENTRIES - spti;
      uint32_t batch = (uint32_t)(rem_pages < spt_avail ? rem_pages : spt_avail);
      if (batch > NV_MMU_BATCH_PTES) batch = NV_MMU_BATCH_PTES;

      uint64_t ptes[NV_MMU_BATCH_PTES];
      ptes[0] = nv_mmu_encode_pte_ver(vmm->mmu_ver, pa, target, kind, ro, priv);
      for (uint32_t b = 1; b < batch; b++) {
        uint64_t bpa = 0;
        if (gart_bo) {
          bpa = nv_gart_page_phys(
              gart_bo,
              (bo_offset + off + ((uint64_t)b << NV_MMU_PAGE_4K_SHIFT)) >>
                  NV_MMU_PAGE_4K_SHIFT);
          if (!bpa) return -EINVAL;
        } else {
          bpa = pa + ((uint64_t)b << NV_MMU_PAGE_4K_SHIFT);
        }
        ptes[b] = nv_mmu_encode_pte_ver(vmm->mmu_ver, bpa, target, kind, ro, priv);
      }
      if (cached_lpt_phys) {
        uint32_t lpti_first = (uint32_t)((va >> NV_MMU_LPT_SHIFT) & NV_MMU_LPT_MASK);
        uint32_t lpti_last =
            (uint32_t)(((va + (((uint64_t)batch - 1ULL) << NV_MMU_PAGE_4K_SHIFT)) >>
                        NV_MMU_LPT_SHIFT) &
                       NV_MMU_LPT_MASK);
        for (uint32_t lpti = lpti_first; lpti <= lpti_last; lpti++) {
          if (lpti != cached_lpti) {
            mmu_split_lpt_slot_to_spt(vmm, cached_lpt_phys, cached_lpt_sm,
                                      lpti, cached_spt_phys, cached_spt_sm);
            cached_lpti = lpti;
          }
        }
      }
      vmm->ops.write64_batch(vmm->ops_ctx, cached_spt_phys, cached_spt_sm,
                             spti * NV_MMU_ENTRY_BYTES, ptes, batch);
      off += (uint64_t)batch << NV_MMU_PAGE_4K_SHIFT;
      if (batch >= NV_MMU_BATCH_TLB_POLL_MIN)
        mmu_tlb_poll();
      continue;
    }

    if (cached_lpt_phys) {
      uint32_t lpti = (uint32_t)((va >> NV_MMU_LPT_SHIFT) & NV_MMU_LPT_MASK);
      if (lpti != cached_lpti) {
        mmu_split_lpt_slot_to_spt(vmm, cached_lpt_phys, cached_lpt_sm,
                                  lpti, cached_spt_phys, cached_spt_sm);
        cached_lpti = lpti;
      }
    }
    uint32_t spti = (uint32_t)((va >> NV_MMU_SPT_SHIFT) & NV_MMU_SPT_MASK);
    uint64_t pte = nv_mmu_encode_pte_ver(vmm->mmu_ver, pa, target, kind, ro, priv);
    vmm->ops.write64(vmm->ops_ctx, cached_spt_phys, cached_spt_sm,
                     spti * NV_MMU_ENTRY_BYTES, pte);
    off += NV_PAGE_4K;
  }

  return 0;
}

int nv_mmu_map_range(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size,
                     uint32_t page_size, int target, uint64_t phys_contig,
                     const struct nv_gart_bo *gart_bo, uint64_t bo_offset,
                     uint8_t kind, int ro, int priv) {
  if (!vmm || size == 0)
    return -EINVAL;
  vmm_pt_lock(vmm);
  int rc = nv_mmu_map_range_locked(vmm, gpu_va, size, page_size, target,
                                   phys_contig, gart_bo, bo_offset, kind, ro,
                                   priv);
  vmm_pt_unlock(vmm);
  return rc;
}

static int nv_mmu_map_sparse_locked(struct nv_vmm *vmm, uint64_t gpu_va,
                                    uint64_t size) {
  if (!vmm || !vmm->used || size == 0)
    return -EINVAL;
  if ((gpu_va & (NV_PAGE_4K - 1ULL)) || (size & (NV_PAGE_4K - 1ULL)))
    return -EINVAL;
  if (gpu_va + size < gpu_va)
    return -EINVAL;

  uint64_t sparse_pd0 = mmu_sparse_pd0_entry(vmm->mmu_ver);
  uint64_t sparse_pte = mmu_sparse_pte_entry(vmm->mmu_ver);

  uint64_t cached_pd0_va = NV_MMU_VA_TAG_INVALID;
  uint64_t pd0_phys = 0;
  int pd0_sm = 0;
  uint32_t pd0_off = 0;
  uint64_t cached_spt_va = NV_MMU_VA_TAG_INVALID;
  uint64_t cached_spt_phys = 0;
  int cached_spt_sm = 0;
  uint64_t cached_lpt_phys = 0;
  int cached_lpt_sm = 0;
  uint32_t cached_lpti = NV_MMU_LPTI_INVALID;

  uint64_t off = 0;
  uint32_t iters = 0;
  while (off < size) {
    if ((++iters & NV_MMU_TLB_POLL_MASK) == 0U)
      mmu_tlb_poll();
    uint64_t va = gpu_va + off;
    uint64_t rem = size - off;
    uint64_t pd0_tag = va & ~(NV_PAGE_2M - 1ULL);
    if (pd0_tag != cached_pd0_va) {
      if (mmu_walk_to_pd0(vmm, va, 1, &pd0_phys, &pd0_sm) != 0)
        return -ENOMEM;
      uint32_t i0 = (uint32_t)((va >> NV_MMU_PD0_SHIFT) & NV_MMU_PD0_MASK);
      pd0_off = i0 * NV_MMU_PD0_ENTRY_BYTES;
      cached_pd0_va = pd0_tag;
      cached_spt_va = NV_MMU_VA_TAG_INVALID;
    }

    /* Full 2 MiB sparse PD0 entry replaces any existing leaf or subtables. */
    if ((va & (NV_PAGE_2M - 1ULL)) == 0 && rem >= NV_PAGE_2M) {
      uint64_t old0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                      pd0_off + NV_MMU_PD0_WORD0_OFF);
      uint64_t old1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                      pd0_off + NV_MMU_PD0_WORD1_OFF);
      if (old0 != sparse_pd0 || old1 != 0ULL) {
        vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm,
                         pd0_off + NV_MMU_PD0_WORD0_OFF, sparse_pd0);
        vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm,
                         pd0_off + NV_MMU_PD0_WORD1_OFF, 0ULL);
        mmu_free_replaced_pd0(vmm, old0, old1);
      }
      cached_spt_va = NV_MMU_VA_TAG_INVALID;
      off += NV_PAGE_2M;
      continue;
    }

    if (pd0_tag != cached_spt_va) {
      uint64_t w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                    pd0_off + NV_MMU_PD0_WORD0_OFF);
      uint64_t w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                    pd0_off + NV_MMU_PD0_WORD1_OFF);
      /* Already covered by a clean 2 MiB sparse PD0: skip to next 2 MiB. */
      if (w0 == sparse_pd0 && w1 == 0ULL) {
        uint64_t step = NV_PAGE_2M - (va & (NV_PAGE_2M - 1ULL));
        off += (step < rem) ? step : rem;
        continue;
      }
      if (mmu_split_pd0_to_spt(vmm, pd0_phys, pd0_sm, pd0_off,
                               &cached_spt_phys, &cached_spt_sm) != 0)
        return -ENOMEM;
      w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                           pd0_off + NV_MMU_PD0_WORD0_OFF);
      if (pde_is_valid_dir(w0)) {
        cached_lpt_phys = pde_to_phys_ver(w0, vmm->mmu_ver, 1);
        cached_lpt_sm = pde_is_sysmem(w0);
      } else {
        cached_lpt_phys = 0;
        cached_lpt_sm = 0;
      }
      cached_spt_va = pd0_tag;
      cached_lpti = NV_MMU_LPTI_INVALID;
    }

    if (cached_lpt_phys) {
      uint32_t lpti = (uint32_t)((va >> NV_MMU_LPT_SHIFT) & NV_MMU_LPT_MASK);
      if (lpti != cached_lpti) {
        mmu_split_lpt_slot_to_spt(vmm, cached_lpt_phys, cached_lpt_sm,
                                  lpti, cached_spt_phys, cached_spt_sm);
        cached_lpti = lpti;
      }
    }
    uint32_t spti = (uint32_t)((va >> NV_MMU_SPT_SHIFT) & NV_MMU_SPT_MASK);
    vmm->ops.write64(vmm->ops_ctx, cached_spt_phys, cached_spt_sm,
                     spti * NV_MMU_ENTRY_BYTES, sparse_pte);
    off += NV_PAGE_4K;
  }
  return 0;
}

int nv_mmu_map_sparse(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size) {
  if (!vmm || size == 0)
    return -EINVAL;
  vmm_pt_lock(vmm);
  int rc = nv_mmu_map_sparse_locked(vmm, gpu_va, size);
  vmm_pt_unlock(vmm);
  return rc;
}

static int nv_mmu_unmap_range_locked(struct nv_vmm *vmm, uint64_t gpu_va,
                                     uint64_t size) {
  if (!vmm || !vmm->used || size == 0)
    return -EINVAL;
  if ((gpu_va & (NV_PAGE_4K - 1ULL)) || (size & (NV_PAGE_4K - 1ULL)))
    return -EINVAL;
  if (gpu_va + size < gpu_va)
    return -EINVAL;

  uint64_t sparse_pd0 = mmu_sparse_pd0_entry(vmm->mmu_ver);

  uint64_t cached_pd0_va = NV_MMU_VA_TAG_INVALID;
  uint64_t pd0_phys = 0;
  int pd0_sm = 0;
  uint32_t pd0_off = 0;
  uint64_t w0 = 0, w1 = 0;

  uint64_t off = 0;
  uint32_t iters = 0;
  while (off < size) {
    if ((++iters & NV_MMU_TLB_POLL_MASK) == 0U)
      mmu_tlb_poll();
    uint64_t va = gpu_va + off;
    uint64_t rem = size - off;
    uint64_t pd0_tag = va & ~(NV_PAGE_2M - 1ULL);
    if (pd0_tag != cached_pd0_va) {
      if (mmu_walk_to_pd0(vmm, va, 0, &pd0_phys, &pd0_sm) != 0) {
        uint64_t step = NV_PAGE_2M - (va & (NV_PAGE_2M - 1ULL));
        off += (step < rem) ? step : rem;
        continue;
      }
      uint32_t i0 = (uint32_t)((va >> NV_MMU_PD0_SHIFT) & NV_MMU_PD0_MASK);
      pd0_off = i0 * NV_MMU_PD0_ENTRY_BYTES;
      w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                           pd0_off + NV_MMU_PD0_WORD0_OFF);
      w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                           pd0_off + NV_MMU_PD0_WORD1_OFF);
      cached_pd0_va = pd0_tag;
    }

    /* Nothing mapped under this PDE: skip straight to the next 2 MiB. */
    if (w0 == 0 && w1 == 0) {
      uint64_t step = NV_PAGE_2M - (va & (NV_PAGE_2M - 1ULL));
      off += (step < rem) ? step : rem;
      continue;
    }

    /* Case 1: 2 MiB large PTE or 2 MiB sparse PDE */
    if ((w0 & NV_MMU_PTE_VALID) || (w0 == sparse_pd0)) {
      if ((va & (NV_PAGE_2M - 1ULL)) == 0 && rem >= NV_PAGE_2M) {
        uint64_t old1 = w1;
        vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm,
                         pd0_off + NV_MMU_PD0_WORD0_OFF, 0ULL);
        vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm,
                         pd0_off + NV_MMU_PD0_WORD1_OFF, 0ULL);
        mmu_free_replaced_pd0(vmm, 0ULL, old1);
        cached_pd0_va = NV_MMU_VA_TAG_INVALID;
        off += NV_PAGE_2M;
        continue;
      }
      /* Partial unmap of a 2 MiB entry: split down to LPT (64K) or SPT (4K). */
      uint64_t pt = 0;
      int pt_sm = 0;
      int rc = ((va & (NV_PAGE_64K - 1ULL)) == 0 && rem >= NV_PAGE_64K)
                   ? mmu_split_pd0_to_lpt(vmm, pd0_phys, pd0_sm, pd0_off,
                                          &pt, &pt_sm)
                   : mmu_split_pd0_to_spt(vmm, pd0_phys, pd0_sm, pd0_off,
                                          &pt, &pt_sm);
      if (rc != 0)
        return rc;
      w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                           pd0_off + NV_MMU_PD0_WORD0_OFF);
      w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                           pd0_off + NV_MMU_PD0_WORD1_OFF);
    }

    int has_lpt = pde_is_valid_dir(w0);
    int has_spt = pde_is_valid_dir(w1);

    /* Case 2: LPT (64 KiB) */
    if (has_lpt) {
      uint64_t lpt_phys = pde_to_phys_ver(w0, vmm->mmu_ver, 1);
      int lpt_sm = pde_is_sysmem(w0);
      uint32_t lpti = (uint32_t)((va >> NV_MMU_LPT_SHIFT) & NV_MMU_LPT_MASK);
      if ((va & (NV_PAGE_64K - 1ULL)) == 0 && rem >= NV_PAGE_64K) {
        vmm->ops.write64(vmm->ops_ctx, lpt_phys, lpt_sm,
                         lpti * NV_MMU_ENTRY_BYTES, 0ULL);
        if (!has_spt) {
          off += NV_PAGE_64K; /* no SPT behind it: whole 64K slot done */
          continue;
        }
      } else {
        uint64_t old_lpt = vmm->ops.read64(vmm->ops_ctx, lpt_phys, lpt_sm,
                                           lpti * NV_MMU_ENTRY_BYTES);
        if (old_lpt != 0ULL) {
          /* Partial 4 KiB unmap inside a 64 KiB LPT entry: split to SPT first. */
          uint64_t spt_phys = 0;
          int spt_sm = 0;
          if (!has_spt) {
            if (mmu_ensure_child(vmm, pd0_phys, pd0_sm,
                                 pd0_off + NV_MMU_PD0_WORD1_OFF, 0,
                                 &spt_phys, &spt_sm) != 0)
              return -ENOMEM;
            w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                 pd0_off + NV_MMU_PD0_WORD1_OFF);
            has_spt = 1;
          } else {
            spt_phys = pde_to_phys_ver(w1, vmm->mmu_ver, 0);
            spt_sm = pde_is_sysmem(w1);
          }
          mmu_split_lpt_slot_to_spt(vmm, lpt_phys, lpt_sm, lpti,
                                    spt_phys, spt_sm);
        }
      }
    }

    /* Case 3: SPT (4 KiB) */
    if (has_spt) {
      uint64_t spt_phys = pde_to_phys_ver(w1, vmm->mmu_ver, 0);
      int spt_sm = pde_is_sysmem(w1);
      uint32_t spti = (uint32_t)((va >> NV_MMU_SPT_SHIFT) & NV_MMU_SPT_MASK);
      if (vmm->ops.write64_batch) {
        uint64_t rem_pages = rem >> NV_MMU_PAGE_4K_SHIFT;
        uint32_t spt_avail = NV_MMU_PT_ENTRIES - spti;
        if (has_lpt) {
          /* Stop at the next 64 KiB boundary so Case 2 still clears/splits each LPT slot. */
          uint32_t to_64k = NV_MMU_SPT_PER_LPT - (spti & (NV_MMU_SPT_PER_LPT - 1U));
          if (to_64k < spt_avail) spt_avail = to_64k;
        }
        uint32_t batch = (uint32_t)(rem_pages < spt_avail ? rem_pages : spt_avail);
        if (batch > NV_MMU_BATCH_PTES) batch = NV_MMU_BATCH_PTES;
        static const uint64_t k_zero_ptes[NV_MMU_BATCH_PTES] = {0};
        vmm->ops.write64_batch(vmm->ops_ctx, spt_phys, spt_sm,
                               spti * NV_MMU_ENTRY_BYTES, k_zero_ptes, batch);
        off += (uint64_t)batch << NV_MMU_PAGE_4K_SHIFT;
        if (batch >= NV_MMU_BATCH_TLB_POLL_MIN)
          mmu_tlb_poll();
        continue;
      }
      vmm->ops.write64(vmm->ops_ctx, spt_phys, spt_sm,
                       spti * NV_MMU_ENTRY_BYTES, 0ULL);
    }

    off += NV_PAGE_4K;
  }

  return 0;
}

int nv_mmu_unmap_range(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size) {
  if (!vmm || size == 0)
    return -EINVAL;
  vmm_pt_lock(vmm);
  int rc = nv_mmu_unmap_range_locked(vmm, gpu_va, size);
  vmm_pt_unlock(vmm);
  return rc;
}

/* ---- Sparse VA Region Interval Table (Linux nouveau_uvmm.c semantics) ---- */

struct nv_sparse_range {
  uint64_t start;
  uint64_t end;
};
_Static_assert(sizeof(struct nv_sparse_range) == 16U,
               "nv_sparse_range must be 16 bytes (256 entries per 4 KiB page)");

static constexpr uint32_t NV_MMU_SPARSE_DIR_MAX   = 512U; /* 512 leaf pages/dir */
static constexpr uint32_t NV_MMU_SPARSE_PER_PAGE  = 256U; /* 4096 / 16 */
static constexpr uint32_t NV_MMU_SPARSE_PAGE_SHIFT = 8U;
static constexpr uint32_t NV_MMU_SPARSE_PAGE_MASK  = NV_MMU_SPARSE_PER_PAGE - 1U;

static inline struct nv_sparse_range *sparse_at(const struct nv_vmm *vmm,
                                                uint32_t idx) {
  const uint64_t *dir = (const uint64_t *)phys_to_virt(vmm->sparse_dir_phys);
  struct nv_sparse_range *leaf =
      (struct nv_sparse_range *)phys_to_virt(dir[idx >> NV_MMU_SPARSE_PAGE_SHIFT]);
  return &leaf[idx & NV_MMU_SPARSE_PAGE_MASK];
}

static void sparse_shrink(struct nv_vmm *vmm) {
  if (!vmm->sparse_dir_phys)
    return;
  uint32_t need_pages =
      (vmm->sparse_cnt + NV_MMU_SPARSE_PER_PAGE - 1U) >> NV_MMU_SPARSE_PAGE_SHIFT;
  uint64_t *dir = (uint64_t *)phys_to_virt(vmm->sparse_dir_phys);
  while (vmm->sparse_pages > need_pages) {
    uint32_t idx = --vmm->sparse_pages;
    if (dir[idx]) {
      frame_free(dir[idx]);
      dir[idx] = 0;
    }
  }
  if (vmm->sparse_cnt == 0U) {
    frame_free(vmm->sparse_dir_phys);
    vmm->sparse_dir_phys = 0;
    vmm->sparse_pages = 0;
  }
}

static int sparse_ensure_cap(struct nv_vmm *vmm, uint32_t cap) {
  uint32_t need_pages =
      (cap + NV_MMU_SPARSE_PER_PAGE - 1U) >> NV_MMU_SPARSE_PAGE_SHIFT;
  if (need_pages == 0U)
    return 0;
  if (need_pages > NV_MMU_SPARSE_DIR_MAX)
    return -ENOSPC;
  if (!vmm->sparse_dir_phys) {
    uint64_t dp = frame_alloc_zeroed();
    if (!dp)
      return -ENOMEM;
    vmm->sparse_dir_phys = dp;
    vmm->sparse_pages = 0;
  }
  uint64_t *dir = (uint64_t *)phys_to_virt(vmm->sparse_dir_phys);
  while (vmm->sparse_pages < need_pages) {
    uint64_t lp = frame_alloc_zeroed();
    if (!lp) {
      sparse_shrink(vmm);
      return -ENOMEM;
    }
    dir[vmm->sparse_pages++] = lp;
  }
  return 0;
}

/* First index whose range.end >= addr (inclusive touch, for insert/coalesce). */
static uint32_t sparse_lower_bound_ge(const struct nv_vmm *vmm, uint64_t addr) {
  uint32_t lo = 0;
  uint32_t hi = vmm->sparse_cnt;
  while (lo < hi) {
    uint32_t mid = lo + ((hi - lo) >> 1);
    if (sparse_at(vmm, mid)->end < addr)
      lo = mid + 1U;
    else
      hi = mid;
  }
  return lo;
}

/* First index whose range.end > addr (strict overlap, for query/subtract). */
static uint32_t sparse_lower_bound_gt(const struct nv_vmm *vmm, uint64_t addr) {
  uint32_t lo = 0;
  uint32_t hi = vmm->sparse_cnt;
  while (lo < hi) {
    uint32_t mid = lo + ((hi - lo) >> 1);
    if (sparse_at(vmm, mid)->end <= addr)
      lo = mid + 1U;
    else
      hi = mid;
  }
  return lo;
}

static int sparse_insert_locked(struct nv_vmm *vmm, uint64_t start, uint64_t end) {
  uint32_t cnt = vmm->sparse_cnt;
  uint32_t lo = sparse_lower_bound_ge(vmm, start);
  uint32_t hi = lo;
  if (lo < cnt && sparse_at(vmm, lo)->start < start)
    start = sparse_at(vmm, lo)->start;
  while (hi < cnt && sparse_at(vmm, hi)->start <= end) {
    if (sparse_at(vmm, hi)->end > end)
      end = sparse_at(vmm, hi)->end;
    hi++;
  }
  if (hi == lo) {
    int rc = sparse_ensure_cap(vmm, cnt + 1U);
    if (rc != 0)
      return rc;
    for (uint32_t i = cnt; i > lo; i--)
      *sparse_at(vmm, i) = *sparse_at(vmm, i - 1U);
    struct nv_sparse_range *dst = sparse_at(vmm, lo);
    dst->start = start;
    dst->end = end;
    vmm->sparse_cnt = cnt + 1U;
    return 0;
  }
  struct nv_sparse_range *dst = sparse_at(vmm, lo);
  dst->start = start;
  dst->end = end;
  uint32_t drop = (hi - lo) - 1U;
  if (drop > 0U) {
    for (uint32_t i = hi; i < cnt; i++)
      *sparse_at(vmm, i - drop) = *sparse_at(vmm, i);
    vmm->sparse_cnt = cnt - drop;
  }
  sparse_shrink(vmm);
  return 0;
}

static int sparse_remove_locked(struct nv_vmm *vmm, uint64_t start, uint64_t end) {
  uint32_t cnt = vmm->sparse_cnt;
  if (cnt == 0U)
    return 0;
  uint32_t lo = sparse_lower_bound_gt(vmm, start);
  if (lo >= cnt || sparse_at(vmm, lo)->start >= end)
    return 0;

  /* Strictly interior removal splits one interval into two. */
  if (sparse_at(vmm, lo)->start < start && sparse_at(vmm, lo)->end > end) {
    int rc = sparse_ensure_cap(vmm, cnt + 1U);
    if (rc != 0)
      return rc;
    for (uint32_t i = cnt; i > lo + 1U; i--)
      *sparse_at(vmm, i) = *sparse_at(vmm, i - 1U);
    uint64_t orig_end = sparse_at(vmm, lo)->end;
    sparse_at(vmm, lo)->end = start;
    struct nv_sparse_range *rhs = sparse_at(vmm, lo + 1U);
    rhs->start = end;
    rhs->end = orig_end;
    vmm->sparse_cnt = cnt + 1U;
    return 0;
  }

  if (sparse_at(vmm, lo)->start < start) {
    sparse_at(vmm, lo)->end = start;
    lo++;
  }
  uint32_t hi = lo;
  while (hi < cnt && sparse_at(vmm, hi)->end <= end)
    hi++;
  if (hi < cnt && sparse_at(vmm, hi)->start < end)
    sparse_at(vmm, hi)->start = end;
  uint32_t drop = hi - lo;
  if (drop > 0U) {
    for (uint32_t i = hi; i < cnt; i++)
      *sparse_at(vmm, i - drop) = *sparse_at(vmm, i);
    vmm->sparse_cnt = cnt - drop;
    sparse_shrink(vmm);
  }
  return 0;
}

int nv_mmu_sparse_region_map(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size) {
  if (!vmm || !vmm->used || size == 0)
    return -EINVAL;
  if ((gpu_va & (NV_PAGE_4K - 1ULL)) || (size & (NV_PAGE_4K - 1ULL)) ||
      gpu_va + size < gpu_va)
    return -EINVAL;
  vmm_pt_lock(vmm);
  int rc = sparse_ensure_cap(vmm, vmm->sparse_cnt + 1U);
  if (rc == 0) {
    rc = nv_mmu_map_sparse_locked(vmm, gpu_va, size);
    if (rc == 0)
      rc = sparse_insert_locked(vmm, gpu_va, gpu_va + size);
    else
      sparse_shrink(vmm);
  }
  vmm_pt_unlock(vmm);
  return rc;
}

int nv_mmu_sparse_region_unmap(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size) {
  if (!vmm || !vmm->used || size == 0)
    return -EINVAL;
  if ((gpu_va & (NV_PAGE_4K - 1ULL)) || (size & (NV_PAGE_4K - 1ULL)) ||
      gpu_va + size < gpu_va)
    return -EINVAL;
  vmm_pt_lock(vmm);
  int rc = sparse_remove_locked(vmm, gpu_va, gpu_va + size);
  if (rc == 0)
    rc = nv_mmu_unmap_range_locked(vmm, gpu_va, size);
  vmm_pt_unlock(vmm);
  return rc;
}

/*
 * Unmap a BO binding while honoring Linux nouveau_uvmm.c sparse-VA semantics:
 * subranges inside an active sparse region restore non-faulting sparse PTEs
 * (VER2 VOL=1/VALID=0; VER3 PCF=SPARSE), while subranges outside any sparse
 * region clear PTEs to 0ULL.
 */
int nv_mmu_unmap_preserve_sparse(struct nv_vmm *vmm, uint64_t gpu_va,
                                 uint64_t size) {
  if (!vmm || !vmm->used || size == 0)
    return -EINVAL;
  if ((gpu_va & (NV_PAGE_4K - 1ULL)) || (size & (NV_PAGE_4K - 1ULL)) ||
      gpu_va + size < gpu_va)
    return -EINVAL;
  vmm_pt_lock(vmm);
  int rc = 0;
  if (vmm->sparse_cnt == 0U) {
    rc = nv_mmu_unmap_range_locked(vmm, gpu_va, size);
  } else {
    uint64_t cur = gpu_va;
    uint64_t end = gpu_va + size;
    uint32_t idx = sparse_lower_bound_gt(vmm, cur);
    while (cur < end && rc == 0) {
      if (idx >= vmm->sparse_cnt) {
        rc = nv_mmu_unmap_range_locked(vmm, cur, end - cur);
        break;
      }
      struct nv_sparse_range r = *sparse_at(vmm, idx);
      if (r.start >= end) {
        rc = nv_mmu_unmap_range_locked(vmm, cur, end - cur);
        break;
      }
      if (cur < r.start) {
        rc = nv_mmu_unmap_range_locked(vmm, cur, r.start - cur);
        if (rc != 0)
          break;
        cur = r.start;
      }
      uint64_t sp_end = (end < r.end) ? end : r.end;
      if (sp_end > cur) {
        rc = nv_mmu_map_sparse_locked(vmm, cur, sp_end - cur);
        cur = sp_end;
      }
      idx++;
    }
  }
  vmm_pt_unlock(vmm);
  return rc;
}

static int nv_mmu_lookup_pte_locked(struct nv_vmm *vmm, uint64_t gpu_va,
                                    uint64_t *pte_out, uint64_t *phys_out,
                                    uint32_t *page_size_out,
                                    int *is_sysmem_out, int *is_sparse_out) {
  if (is_sparse_out) *is_sparse_out = 0;
  if (!vmm || !vmm->used)
    return -EINVAL;

  uint64_t pd0_phys = 0;
  int pd0_sm = 0;
  if (mmu_walk_to_pd0(vmm, gpu_va, 0, &pd0_phys, &pd0_sm) != 0)
    return -ENOENT;

  uint32_t i0 = (uint32_t)((gpu_va >> NV_MMU_PD0_SHIFT) & NV_MMU_PD0_MASK);
  uint32_t pd0_off = i0 * NV_MMU_PD0_ENTRY_BYTES;
  uint64_t w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                pd0_off + NV_MMU_PD0_WORD0_OFF);
  uint64_t w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm,
                                pd0_off + NV_MMU_PD0_WORD1_OFF);

  uint64_t sparse_pd0 = mmu_sparse_pd0_entry(vmm->mmu_ver);
  uint64_t sparse_pte = mmu_sparse_pte_entry(vmm->mmu_ver);
  uint64_t pte = 0;
  uint64_t pg_sz = 0;
  if (w0 & NV_MMU_PTE_VALID) {
    pte = w0;
    pg_sz = NV_PAGE_2M;
  } else if (w0 == sparse_pd0) {
    if (is_sparse_out) *is_sparse_out = 1;
    if (page_size_out) *page_size_out = (uint32_t)NV_PAGE_2M;
    return -ENOENT;
  } else {
    /* Match hardware VER2/VER3 dual-PDE order: check LPT (word0) before SPT (word1). */
    if (pde_is_valid_dir(w0)) {
      uint64_t lpt_phys = pde_to_phys_ver(w0, vmm->mmu_ver, 1);
      int lpt_sm = pde_is_sysmem(w0);
      uint32_t lpti = (uint32_t)((gpu_va >> NV_MMU_LPT_SHIFT) & NV_MMU_LPT_MASK);
      uint64_t lp = vmm->ops.read64(vmm->ops_ctx, lpt_phys, lpt_sm,
                                    lpti * NV_MMU_ENTRY_BYTES);
      if (lp & NV_MMU_PTE_VALID) {
        pte = lp;
        pg_sz = NV_PAGE_64K;
      } else if (lp == sparse_pte) {
        if (is_sparse_out) *is_sparse_out = 1;
        if (page_size_out) *page_size_out = (uint32_t)NV_PAGE_64K;
        return -ENOENT;
      }
    }
    if (!pte && pde_is_valid_dir(w1)) {
      uint64_t spt_phys = pde_to_phys_ver(w1, vmm->mmu_ver, 0);
      int spt_sm = pde_is_sysmem(w1);
      uint32_t spti = (uint32_t)((gpu_va >> NV_MMU_SPT_SHIFT) & NV_MMU_SPT_MASK);
      uint64_t sp = vmm->ops.read64(vmm->ops_ctx, spt_phys, spt_sm,
                                    spti * NV_MMU_ENTRY_BYTES);
      if (sp & NV_MMU_PTE_VALID) {
        pte = sp;
        pg_sz = NV_PAGE_4K;
      } else if (sp == sparse_pte) {
        if (is_sparse_out) *is_sparse_out = 1;
        if (page_size_out) *page_size_out = (uint32_t)NV_PAGE_4K;
        return -ENOENT;
      }
    }
  }
  if (!pte)
    return -ENOENT;

  uint64_t base_pa = pte_to_phys_ver(pte, vmm->mmu_ver);
  if (pte_out) *pte_out = pte;
  if (phys_out) *phys_out = (base_pa & ~(pg_sz - 1ULL)) | (gpu_va & (pg_sz - 1ULL));
  if (page_size_out) *page_size_out = (uint32_t)pg_sz;
  if (is_sysmem_out) {
    *is_sysmem_out = (((pte >> NV_MMU_APER_SHIFT) & NV_MMU_APER_FIELD_MASK) !=
                      NV_MMU_PTE_APER_VRAM) ? 1 : 0;
  }
  return 0;
}

int nv_mmu_inspect_va(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t *pte_out,
                      uint64_t *phys_out, uint32_t *page_size_out,
                      int *is_sysmem_out, int *is_sparse_out) {
  if (!vmm) {
    if (is_sparse_out) *is_sparse_out = 0;
    return -EINVAL;
  }
  vmm_pt_lock(vmm);
  int rc = nv_mmu_lookup_pte_locked(vmm, gpu_va, pte_out, phys_out,
                                    page_size_out, is_sysmem_out, is_sparse_out);
  vmm_pt_unlock(vmm);
  return rc;
}

int nv_mmu_lookup_pte(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t *pte_out,
                      uint64_t *phys_out, uint32_t *page_size_out,
                      int *is_sysmem_out) {
  return nv_mmu_inspect_va(vmm, gpu_va, pte_out, phys_out, page_size_out,
                           is_sysmem_out, 0);
}

/*
 * Snapshot up to `max_out` sorted sparse VA intervals bracketing `fault_va`
 * (centered around the first interval with end > fault_va) plus the total
 * sparse interval count under vmm_pt_lock. Performs no I/O so callers can
 * invoke it safely during MMU fault diagnosis and host/kernel unit tests.
 */
uint32_t nv_mmu_query_sparse_near(struct nv_vmm *vmm, uint64_t fault_va,
                                  uint64_t *starts_out, uint64_t *ends_out,
                                  uint32_t max_out, uint32_t *total_out) {
  if (total_out) *total_out = 0U;
  if (!vmm || !vmm->used)
    return 0U;

  vmm_pt_lock(vmm);
  uint32_t cnt = vmm->sparse_cnt;
  if (total_out) *total_out = cnt;
  uint32_t copied = 0U;
  if (cnt > 0U && max_out > 0U && starts_out && ends_out && vmm->sparse_dir_phys) {
    uint32_t pivot = sparse_lower_bound_gt(vmm, fault_va);
    uint32_t want = (cnt < max_out) ? cnt : max_out;
    uint32_t half = want >> 1;
    uint32_t start_idx = (pivot > half) ? (pivot - half) : 0U;
    if (start_idx + want > cnt)
      start_idx = cnt - want;
    for (uint32_t i = 0; i < want; i++) {
      const struct nv_sparse_range *r = sparse_at(vmm, start_idx + i);
      starts_out[i] = r->start;
      ends_out[i] = r->end;
    }
    copied = want;
  }
  vmm_pt_unlock(vmm);
  return copied;
}

#endif /* __x86_64__ || NV_HOST_TEST */
