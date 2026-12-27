/*
 * nv_bar.c - BAR2 kernel VRAM mapping and BAR1 WC user mapping (Ada AD102
 *            and Blackwell GB202).
 *
 * - BAR2 (PCI BAR2/3, 32 MiB WC PAT4, halved to 16 MiB for driver use):
 *   Provides direct WC kernel CPU access to VRAM objects (instmem, page
 *   tables, etc.). When GSP-RM supplies `bar2_pde_base`, we wrap its
 *   pre-allocated PD3 (VER2) / PD4 (VER3) tree directly instead of allocating
 *   a fresh PDB and overwriting `UPDATE_BAR_PDE`, because GSP-RM already
 *   populated the upper half for its own internal BAR2 accesses. Bootstraps
 *   and updates VRAM page tables via PRAMIN.
 *
 * - BAR1 (PCI BAR1, up to 32 GiB ReBAR managed in 64 KiB chunks, WC PAT4):
 *   Allocates contiguous 64 KiB aperture chunks from a flat bitmap (chunk 0
 *   reserved for selftest/flush readback). Small-BAR GPUs (<= 256 MiB, e.g.
 *   RTX 6000 Ada) map 4 KiB SPT entries bottom-up with `kind = 6`. ReBAR GPUs
 *   (> 256 MiB, e.g. 32 GiB on RTX 4090 / RTX 5090) allocate 2 MiB-aligned and
 *   2 MiB-sized BOs top-down using 2 MiB PD0 leaf PTEs (matching OpenRM's
 *   `bBar1Force64KBMapping = FALSE` for `bar1SizeMB > 256`) while keeping
 *   small (< 2 MiB) BOs bottom-up in 4 KiB SPTs. `nv_bar1_managed_bytes()`
 *   reports the managed aperture size to DRM `GETPARAM_VRAM_BAR_SIZE`.
 */

#ifdef __x86_64__

#include "nv_core.h"
#include "errno.h"
#include "process.h"
#include "vm.h"
#include "lock.h"
#include "frame.h"
#include "kmem.h"

extern void uart_puts(const char *s);
extern void uart_print_hex(uint64_t v);
extern void print_int(int v);

/* ---- Shared page / bitmap constants -------------------------------------- */
static constexpr uint32_t NV_PAGE_4K_SHIFT  = 12U;
static constexpr uint64_t NV_PAGE_4K_MASK   = NV_PAGE_4K - 1ULL;
static constexpr uint32_t NV_PAGE_4K_QWORDS =
    (uint32_t)(NV_PAGE_4K / sizeof(uint64_t));

static constexpr uint32_t NV_PAGE_64K_SHIFT = 16U;
static constexpr uint64_t NV_PAGE_64K_MASK  = NV_PAGE_64K - 1ULL;

static constexpr uint32_t NV_U64_BITS      = 64U;
static constexpr uint32_t NV_U64_BIT_SHIFT = 6U;
static constexpr uint32_t NV_U64_BIT_MASK  = NV_U64_BITS - 1U;

/* ---- BAR2 Kernel Mapper (16 MiB = 4096 x 4 KiB slots) -------------------- */
static constexpr uint64_t NV_BAR2_MAX_BYTES = (16ULL << 20);
static constexpr uint32_t NV_BAR2_SLOTS     =
    (uint32_t)(NV_BAR2_MAX_BYTES >> NV_PAGE_4K_SHIFT);
static constexpr uint32_t NV_BAR2_WORDS     = NV_BAR2_SLOTS / NV_U64_BITS;

/* ---- BAR1 User Aperture (up to 32 GiB ReBAR managed in 64 KiB chunks) ---- */
static constexpr uint64_t NV_BAR1_DEFAULT_BYTES     = (256ULL << 20);
static constexpr uint64_t NV_BAR1_SMALL_BAR_BYTES   = (256ULL << 20);
static constexpr uint64_t NV_BAR1_MAX_MANAGED_BYTES = (32ULL << 30);
static constexpr uint32_t NV_BAR1_MAX_CHUNKS        =
    (uint32_t)(NV_BAR1_MAX_MANAGED_BYTES >> NV_PAGE_64K_SHIFT);
static constexpr uint32_t NV_BAR1_WORDS             =
    NV_BAR1_MAX_CHUNKS / NV_U64_BITS;
static constexpr uint32_t NV_BAR1_CHUNKS_PER_2M     =
    (uint32_t)(NV_PAGE_2M >> NV_PAGE_64K_SHIFT); /* 32 chunks = half a u64 word */
static constexpr uint64_t NV_BAR1_HALF_WORD_MASK    = 0xFFFFFFFFULL;
static constexpr uint64_t NV_PAGE_2M_MASK           = NV_PAGE_2M - 1ULL;
static constexpr uint32_t NV_BAR1_MIB_SHIFT         = 20U;
static constexpr uint32_t NV_BAR1_ERR_LOG_LIMIT     = 16U;

static constexpr uint64_t NV_BAR_SLOT0_MASK = 1ULL;

/* ---- MMU walk & encoding constants (VER2 5-level & VER3 6-level) --------- */
static constexpr uint32_t NV_MMU_PD4_SHIFT      = 56U;
static constexpr uint32_t NV_MMU_PD4_MASK       = 0x1U;
static constexpr uint32_t NV_MMU_PD3_SHIFT      = 47U;
static constexpr uint32_t NV_MMU_PD3_MASK       = 0x3U;
static constexpr uint32_t NV_MMU_VER3_PD3_MASK  = 0x1FFU;
static constexpr uint32_t NV_MMU_PD2_SHIFT      = 38U;
static constexpr uint32_t NV_MMU_PD2_MASK       = 0x1FFU;
static constexpr uint32_t NV_MMU_PD1_SHIFT      = 29U;
static constexpr uint32_t NV_MMU_PD1_MASK       = 0x1FFU;
static constexpr uint32_t NV_MMU_PD0_SHIFT      = 21U;
static constexpr uint32_t NV_MMU_PD0_MASK       = 0xFFU;
static constexpr uint32_t NV_MMU_LPT_SHIFT      = 16U;
static constexpr uint32_t NV_MMU_LPT_MASK       = 0x1FU;
static constexpr uint32_t NV_MMU_SPT_SHIFT      = 12U;
static constexpr uint32_t NV_MMU_SPT_MASK       = 0x1FFU;

static constexpr uint32_t NV_MMU_ENTRY_SIZE     = 8U;
static constexpr uint32_t NV_MMU_PD0_ENTRY_SIZE = 16U;
static constexpr uint32_t NV_MMU_PD0_LPT_OFF    = 0U;
static constexpr uint32_t NV_MMU_PD0_SPT_OFF    = 8U;

static constexpr uint64_t NV_MMU_PDE_APERTURE_MASK       = 0x6ULL; /* bits [2:1] */
static constexpr uint32_t NV_MMU_PDE_APERTURE_SHIFT      = 1U;
static constexpr uint64_t NV_MMU_PDE_APERTURE_FIELD_MASK = 0x3ULL;
static constexpr uint64_t NV_MMU_PDE_APERTURE_VRAM       = 1ULL;
static constexpr uint64_t NV_MMU_PDE_ADDR_MASK           = 0x000FFFFFFFFFFFF0ULL;
static constexpr uint32_t NV_MMU_PDE_ADDR_SHIFT          = 4U;

/* PTE memory kind 6 = NV_MMU_PTE_KIND_GENERIC_MEMORY (linear/pitch VRAM on TU102..GB202). */
static constexpr uint8_t  NV_MMU_KIND_GENERIC_VRAM = 6U;
static constexpr int      NV_MMU_PD3_LEVEL_SHIFT   = 47;
static constexpr int      NV_MMU_PD4_LEVEL_SHIFT   = 56;
static constexpr uint32_t NV_BAR_IDX_1             = 1U;
static constexpr uint32_t NV_BAR_IDX_2             = 2U;

/* ---- VFN / PBUS / MMU diagnostic registers & instmem offsets ------------- */
static constexpr uint32_t NV_UFLUSH_FB_FLUSH         = 0x070000U;
static constexpr uint32_t NV_VFN_BUS_BAR1_BLOCK      = 0xB80F40U; /* Ada / pre-Hopper */
static constexpr uint32_t NV_VFN_BUS_BAR2_BLOCK      = 0xB80F48U; /* Ada / pre-Hopper */
static constexpr uint32_t NV_VFN_BUS_BIND_STATUS     = 0xB80F50U; /* Ada / pre-Hopper */
static constexpr uint32_t NV_VFN_BUS_BAR1_BLOCK_LO   = 0xB80F60U; /* Hopper/Blackwell */
static constexpr uint32_t NV_VFN_BUS_BAR1_BLOCK_HI   = 0xB80F64U; /* Hopper/Blackwell */
static constexpr uint32_t NV_VFN_BUS_BAR2_BLOCK_LO   = 0xB80F70U; /* Hopper/Blackwell */
static constexpr uint32_t NV_VFN_BUS_BAR2_BLOCK_HI   = 0xB80F74U; /* Hopper/Blackwell */
static constexpr uint32_t NV_VFN_MMU_FAULT_ADDR_LO   = 0xB83080U;
static constexpr uint32_t NV_VFN_MMU_FAULT_INFO      = 0xB83090U;
static constexpr uint32_t NV_VFN_MMU_FAULT_STATUS    = 0xB83094U;
static constexpr uint32_t NV_VFN_MMU_INVALIDATE      = 0xB830B0U;
static constexpr uint32_t NV_BUS_BAR_BLOCK_PTR_MASK  = 0x0FFFFFFFU;
static constexpr uint64_t NV_BUS_BAR_BLOCK_LO_MASK   = ~NV_PAGE_4K_MASK;
static constexpr uint32_t NV_BUS_BAR_BLOCK_HI_SHIFT  = 32U;

static constexpr uint64_t NV_INST_PDB_OFF    = 0x200ULL;
static constexpr uint64_t NV_INST_LIMIT_OFF  = 0x208ULL;
static constexpr uint64_t NV_INST_SUBCTX_OFF = 0x2A0ULL;

/* ---- BAR1/BAR2 bring-up selftest patterns & compat mmap window ----------- */
static constexpr uint32_t NV_BAR2_SELFTEST_MAGIC  = 0xCAFEBABEU;
static constexpr uint32_t NV_BAR1_SELFTEST_MAGIC0 = 0x1BADB002U;
static constexpr uint32_t NV_BAR1_SELFTEST_MAGIC1 = 0xDEADBEEFU;
static constexpr uint64_t NV_BAR1_SELFTEST_OFF1   = 0x100ULL;
static constexpr uint32_t NV_BAR1_SELFTEST_DWORD1 =
    (uint32_t)(NV_BAR1_SELFTEST_OFF1 / sizeof(uint32_t));

/* High user-VA band for Linux-compat processes mapping BAR1 VRAM apertures. */
static constexpr uint64_t NV_BAR1_COMPAT_MMAP_LO = 0x700000000000ULL;
static constexpr uint64_t NV_BAR1_COMPAT_MMAP_HI = 0x7F0000000000ULL;

/* ---- PRAMIN-backed PT ops for BAR1/BAR2 VMMs (page tables live in VRAM) -- */
static uint64_t bar_vram_alloc_pt(void *ctx, int *is_sysmem) {
  (void)ctx;
  uint64_t phys = 0;
  if (nv_vram_alloc(NV_PAGE_4K, NV_PAGE_4K, &phys) != 0)
    return 0;
  if (is_sysmem) *is_sysmem = 0;
  return phys;
}

static void bar_vram_free_pt(void *ctx, uint64_t phys, int is_sysmem) {
  (void)ctx;
  (void)is_sysmem;
  if (phys)
    nv_vram_free(phys, NV_PAGE_4K);
}

static void bar_vram_write64(void *ctx, uint64_t pt_phys, int is_sysmem,
                             uint32_t off, uint64_t val) {
  (void)ctx;
  if (is_sysmem) {
    *(volatile uint64_t *)((uint8_t *)phys_to_virt(pt_phys) + off) = val;
  } else {
    /*
     * PRAMIN writes traverse BAR0 as posted PCIe memory writes. Perform an
     * immediate readback before returning so the updated PTE/PDE is guaranteed
     * to have reached FB/XBAR prior to the subsequent MMU TLB invalidation.
     */
    uint64_t rb = 0;
    nv_pramin_write(pt_phys + off, &val, sizeof(val));
    nv_pramin_read(pt_phys + off, &rb, sizeof(rb));
  }
}

static void bar_vram_write64_batch(void *ctx, uint64_t pt_phys, int is_sysmem,
                                   uint32_t off, const uint64_t *vals,
                                   uint32_t count) {
  (void)ctx;
  if (!vals || count == 0U)
    return;
  if (is_sysmem) {
    volatile uint64_t *dst =
        (volatile uint64_t *)((uint8_t *)phys_to_virt(pt_phys) + off);
    for (uint32_t i = 0; i < count; i++)
      dst[i] = vals[i];
  } else {
    /*
     * Write the entire contiguous PTE run in one PRAMIN window transaction,
     * followed by a single tail readback so all posted BAR0 writes reach
     * FB/XBAR before subsequent MMU TLB invalidation.
     */
    uint64_t rb = 0;
    uint32_t bytes = count * (uint32_t)sizeof(uint64_t);
    nv_pramin_write(pt_phys + off, vals, bytes);
    nv_pramin_read(pt_phys + off + bytes - (uint32_t)sizeof(uint64_t),
                   &rb, (uint32_t)sizeof(rb));
  }
}

static uint64_t bar_vram_read64(void *ctx, uint64_t pt_phys, int is_sysmem,
                                uint32_t off) {
  (void)ctx;
  if (is_sysmem)
    return *(volatile uint64_t *)((uint8_t *)phys_to_virt(pt_phys) + off);
  uint64_t val = 0;
  nv_pramin_read(pt_phys + off, &val, sizeof(val));
  return val;
}

static void bar_vram_zero_pt(void *ctx, uint64_t pt_phys, int is_sysmem) {
  (void)ctx;
  if (is_sysmem) {
    volatile uint64_t *p = (volatile uint64_t *)phys_to_virt(pt_phys);
    for (uint32_t i = 0; i < NV_PAGE_4K_QWORDS; i++) p[i] = 0;
  } else {
    uint32_t rb = 0;
    nv_pramin_zero(pt_phys, NV_PAGE_4K);
    nv_pramin_read(pt_phys, &rb, (uint32_t)sizeof(rb));
  }
}

static void bar_flush_tlb(void *ctx, uint64_t pdb_phys, int is_sysmem, int is_bar) {
  (void)ctx;
  nv_mmu_hw_flush_pdb(pdb_phys, is_sysmem, is_bar);
}

static const struct nv_vmm_pt_ops g_bar_vram_ops = {
  .alloc_pt = bar_vram_alloc_pt,
  .free_pt = bar_vram_free_pt,
  .write64 = bar_vram_write64,
  .write64_batch = bar_vram_write64_batch,
  .read64 = bar_vram_read64,
  .zero_pt = bar_vram_zero_pt,
  .flush_tlb = bar_flush_tlb,
};

static struct {
  spinlock_t lock;
  int initialized;
  struct nv_vmm bar2_vmm;
  uint64_t bar2_limit;
  uint64_t bar2_bmp[NV_BAR2_WORDS];

  struct nv_vmm bar1_vmm;
  uint64_t bar1_limit;
  uint32_t bar1_used_chunks;
  uint64_t bar1_bmp[NV_BAR1_WORDS];
} g_bar;

static void bmp_set_run(uint64_t *bmp, uint32_t start, uint32_t count) {
  uint32_t i = start;
  uint32_t end = start + count;
  while (i < end) {
    uint32_t w = i >> NV_U64_BIT_SHIFT;
    uint32_t b = i & NV_U64_BIT_MASK;
    uint32_t avail = NV_U64_BITS - b;
    uint32_t take = (end - i < avail) ? (end - i) : avail;
    uint64_t mask = (take == NV_U64_BITS) ? ~0ULL : (((1ULL << take) - 1ULL) << b);
    bmp[w] |= mask;
    i += take;
  }
}

static int bmp_alloc_run(uint64_t *bmp, uint32_t total_bits, uint32_t count,
                         uint32_t *start_out) {
  if (count == 0 || count > total_bits)
    return -ENOSPC;
  uint32_t run = 0, run_start = 0;
  uint32_t i = 0;
  while (i < total_bits) {
    uint32_t w = i >> NV_U64_BIT_SHIFT;
    uint32_t b = i & NV_U64_BIT_MASK;
    uint64_t word = bmp[w];
    if (b == 0 && word == ~0ULL) {
      run = 0;
      i += NV_U64_BITS;
      continue;
    }
    if (b == 0 && word == 0ULL && i + NV_U64_BITS <= total_bits) {
      if (run == 0) run_start = i;
      uint32_t need = count - run;
      if (need <= NV_U64_BITS) {
        bmp_set_run(bmp, run_start, count);
        *start_out = run_start;
        return 0;
      }
      run += NV_U64_BITS;
      i += NV_U64_BITS;
      continue;
    }
    if ((word & (1ULL << b)) == 0ULL) {
      if (run == 0) run_start = i;
      run++;
      if (run == count) {
        bmp_set_run(bmp, run_start, count);
        *start_out = run_start;
        return 0;
      }
    } else {
      run = 0;
    }
    i++;
  }
  return -ENOSPC;
}

/*
 * Top-down 2 MiB-aligned run allocator over `[2 MiB, alloc_chunks * 64 KiB)`.
 * Because 2 MiB = 32 x 64 KiB chunks = exactly half of a 64-bit bitmap word,
 * each 2 MiB slot is checked in one 32-bit mask test. Isolating large 2 MiB
 * BAR1 BOs at the top keeps them cleanly separated from bottom-up 4 KiB SPT
 * BOs, preventing PD0 leaf-vs-SPT collisions and VRAM SPT page leaks.
 */
static int bmp_alloc_run_2m_topdown(uint64_t *bmp, uint32_t alloc_chunks,
                                    uint32_t count_chunks,
                                    uint32_t *start_out) {
  uint32_t need_slots = count_chunks / NV_BAR1_CHUNKS_PER_2M;
  uint32_t total_slots = alloc_chunks / NV_BAR1_CHUNKS_PER_2M;
  /* Reserve slot 0 [0, 2 MiB) for selftest chunk 0 and small SPT BOs. */
  if (need_slots == 0 || total_slots <= 1U || need_slots > total_slots - 1U)
    return -ENOSPC;

  uint32_t run = 0;
  for (uint32_t s = total_slots; s-- > 1U; ) {
    uint32_t w = s >> 1;
    uint32_t shift = (s & 1U) * NV_BAR1_CHUNKS_PER_2M;
    uint64_t half = (bmp[w] >> shift) & NV_BAR1_HALF_WORD_MASK;
    if (half == 0ULL) {
      run++;
      if (run == need_slots) {
        uint32_t start_chunk = s * NV_BAR1_CHUNKS_PER_2M;
        bmp_set_run(bmp, start_chunk, count_chunks);
        *start_out = start_chunk;
        return 0;
      }
    } else {
      run = 0;
    }
  }
  return -ENOSPC;
}

static uint32_t bmp_free_run(uint64_t *bmp, uint32_t total_bits, uint32_t start,
                             uint32_t count) {
  if (start >= total_bits || count == 0)
    return 0;
  if (count > total_bits - start)
    count = total_bits - start;
  uint32_t cleared = 0;
  uint32_t i = start;
  uint32_t end = start + count;
  while (i < end) {
    uint32_t w = i >> NV_U64_BIT_SHIFT;
    uint32_t b = i & NV_U64_BIT_MASK;
    uint32_t avail = NV_U64_BITS - b;
    uint32_t take = (end - i < avail) ? (end - i) : avail;
    uint64_t mask = (take == NV_U64_BITS) ? ~0ULL : (((1ULL << take) - 1ULL) << b);
    cleared += (uint32_t)__builtin_popcountll(bmp[w] & mask);
    bmp[w] &= ~mask;
    i += take;
  }
  return cleared;
}

static uint64_t bar_walk_read(uint64_t pt_phys, int is_sysmem, uint32_t off) {
  if (g_bar.bar2_vmm.used && g_bar.bar2_vmm.ops.read64)
    return g_bar.bar2_vmm.ops.read64(g_bar.bar2_vmm.ops_ctx, pt_phys, is_sysmem, off);
  return bar_vram_read64(0, pt_phys, is_sysmem, off);
}

static inline uint64_t bar_pde_addr(uint64_t pde, int mmu_ver, int is_big) {
  if (mmu_ver == NV_MMU_VER3)
    return pde & (is_big ? NV_MMU_VER3_ADDR_BIG_MASK : NV_MMU_VER3_ADDR_MASK);
  return (pde & NV_MMU_PDE_ADDR_MASK) << NV_MMU_PDE_ADDR_SHIFT;
}

static inline int bar_pde_is_dir(uint64_t entry) {
  return !(entry & NV_MMU_PTE_VALID) && (entry & NV_MMU_PDE_APERTURE_MASK) != 0ULL;
}

static inline int bar_pde_is_sysmem(uint64_t entry) {
  return ((entry >> NV_MMU_PDE_APERTURE_SHIFT) &
          NV_MMU_PDE_APERTURE_FIELD_MASK) != NV_MMU_PDE_APERTURE_VRAM;
}

static void bar_dump_vmm_walk(const char *tag, const struct nv_vmm *vmm,
                              uint64_t gpu_va) {
  int ver = (vmm && vmm->mmu_ver == NV_MMU_VER3) ? NV_MMU_VER3 : NV_MMU_VER2;
  uint32_t i4 = (uint32_t)((gpu_va >> NV_MMU_PD4_SHIFT) & NV_MMU_PD4_MASK);
  uint32_t i3 = (uint32_t)((gpu_va >> NV_MMU_PD3_SHIFT) &
                           (ver == NV_MMU_VER3 ? NV_MMU_VER3_PD3_MASK : NV_MMU_PD3_MASK));
  uint32_t i2 = (uint32_t)((gpu_va >> NV_MMU_PD2_SHIFT) & NV_MMU_PD2_MASK);
  uint32_t i1 = (uint32_t)((gpu_va >> NV_MMU_PD1_SHIFT) & NV_MMU_PD1_MASK);
  uint32_t i0 = (uint32_t)((gpu_va >> NV_MMU_PD0_SHIFT) & NV_MMU_PD0_MASK);
  uint32_t lpti = (uint32_t)((gpu_va >> NV_MMU_LPT_SHIFT) & NV_MMU_LPT_MASK);
  uint32_t spti = (uint32_t)((gpu_va >> NV_MMU_SPT_SHIFT) & NV_MMU_SPT_MASK);
  uint64_t pd4_e = 0, pd3_e = 0, pd2_e = 0, pd1_e = 0, pd0_w0 = 0, pd0_w1 = 0;
  uint64_t lpt_e = 0, spt_e = 0;

  if (vmm && vmm->used && vmm->pdb_phys) {
    uint64_t pd3_p = vmm->pdb_phys;
    int pd3_sm = vmm->pdb_sysmem;
    int have_pd3 = 1;
    if (ver == NV_MMU_VER3) {
      pd4_e = bar_walk_read(vmm->pdb_phys, vmm->pdb_sysmem, i4 * NV_MMU_ENTRY_SIZE);
      if (bar_pde_is_dir(pd4_e)) {
        pd3_p = bar_pde_addr(pd4_e, ver, 0);
        pd3_sm = bar_pde_is_sysmem(pd4_e);
      } else {
        have_pd3 = 0;
      }
    }
    if (have_pd3 && pd3_p) {
      pd3_e = bar_walk_read(pd3_p, pd3_sm, i3 * NV_MMU_ENTRY_SIZE);
      if (bar_pde_is_dir(pd3_e)) {
        uint64_t p2 = bar_pde_addr(pd3_e, ver, 0);
        int sm2 = bar_pde_is_sysmem(pd3_e);
        pd2_e = bar_walk_read(p2, sm2, i2 * NV_MMU_ENTRY_SIZE);
        if (bar_pde_is_dir(pd2_e)) {
          uint64_t p1 = bar_pde_addr(pd2_e, ver, 0);
          int sm1 = bar_pde_is_sysmem(pd2_e);
          pd1_e = bar_walk_read(p1, sm1, i1 * NV_MMU_ENTRY_SIZE);
          if (bar_pde_is_dir(pd1_e)) {
            uint64_t p0 = bar_pde_addr(pd1_e, ver, 0);
            int sm0 = bar_pde_is_sysmem(pd1_e);
            pd0_w0 = bar_walk_read(p0, sm0, i0 * NV_MMU_PD0_ENTRY_SIZE + NV_MMU_PD0_LPT_OFF);
            pd0_w1 = bar_walk_read(p0, sm0, i0 * NV_MMU_PD0_ENTRY_SIZE + NV_MMU_PD0_SPT_OFF);
            if (bar_pde_is_dir(pd0_w0)) {
              uint64_t lpt = bar_pde_addr(pd0_w0, ver, 1);
              lpt_e = bar_walk_read(lpt, bar_pde_is_sysmem(pd0_w0),
                                    lpti * NV_MMU_ENTRY_SIZE);
            }
            if (bar_pde_is_dir(pd0_w1)) {
              uint64_t spt = bar_pde_addr(pd0_w1, ver, 0);
              spt_e = bar_walk_read(spt, bar_pde_is_sysmem(pd0_w1),
                                    spti * NV_MMU_ENTRY_SIZE);
            }
          }
        }
      }
    }
  }
  uart_puts(tag);
  uart_puts(" v"); print_int(ver);
  uart_puts(" pdb=0x"); uart_print_hex(vmm ? vmm->pdb_phys : 0);
  if (ver == NV_MMU_VER3) {
    uart_puts(" pd4=0x"); uart_print_hex(pd4_e);
  }
  uart_puts(" pd3=0x"); uart_print_hex(pd3_e);
  uart_puts(" pd2=0x"); uart_print_hex(pd2_e);
  uart_puts(" pd1=0x"); uart_print_hex(pd1_e);
  uart_puts(" pd0_w0=0x"); uart_print_hex(pd0_w0);
  uart_puts(" pd0_w1=0x"); uart_print_hex(pd0_w1);
  uart_puts(" lpt=0x"); uart_print_hex(lpt_e);
  uart_puts(" spt=0x"); uart_print_hex(spt_e);
  uart_puts("\n");
}

void nv_bar2_dump_debug(uint64_t gpu_va) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  int is_ver3 = (g_bar.bar2_vmm.mmu_ver == NV_MMU_VER3);
  uint32_t b2blk = 0, b2lo = 0, b2hi = 0;
  uint64_t inst_pa = 0;
  if (is_ver3) {
    b2lo = nv_rd32(NV_VFN_BUS_BAR2_BLOCK_LO);
    b2hi = nv_rd32(NV_VFN_BUS_BAR2_BLOCK_HI);
    inst_pa = ((uint64_t)b2hi << NV_BUS_BAR_BLOCK_HI_SHIFT) |
              ((uint64_t)b2lo & NV_BUS_BAR_BLOCK_LO_MASK);
  } else {
    b2blk = nv_rd32(NV_VFN_BUS_BAR2_BLOCK);
    inst_pa = (uint64_t)(b2blk & NV_BUS_BAR_BLOCK_PTR_MASK) << NV_PAGE_4K_SHIFT;
  }
  uint64_t inst_pdb = 0, inst_lim = 0, inst_2a0 = 0, b2_slot0 = 0;
  if (inst_pa) {
    nv_pramin_read(inst_pa + NV_INST_PDB_OFF, &inst_pdb,
                   (uint32_t)sizeof(inst_pdb));
    nv_pramin_read(inst_pa + NV_INST_LIMIT_OFF, &inst_lim,
                   (uint32_t)sizeof(inst_lim));
    nv_pramin_read(inst_pa + NV_INST_SUBCTX_OFF, &inst_2a0,
                   (uint32_t)sizeof(inst_2a0));
  }
  if (hw && hw->bar2_pde_base)
    nv_pramin_read(hw->bar2_pde_base, &b2_slot0, (uint32_t)sizeof(b2_slot0));

  uart_puts("[NV BAR2] va=0x"); uart_print_hex(gpu_va);
  uart_puts(" bar1_pde=0x"); uart_print_hex(hw ? hw->bar1_pde_base : 0);
  uart_puts(" bar2_pde=0x"); uart_print_hex(hw ? hw->bar2_pde_base : 0);
  uart_puts(" b2_slot0=0x"); uart_print_hex(b2_slot0);
  uart_puts(" our_pdb=0x"); uart_print_hex(g_bar.bar2_vmm.pdb_phys);
  if (is_ver3) {
    uart_puts("\n[NV BAR2] 0xb80f70=0x"); uart_print_hex(b2lo);
    uart_puts(" 0xb80f74=0x"); uart_print_hex(b2hi);
  } else {
    uart_puts("\n[NV BAR2] 0xb80f48=0x"); uart_print_hex(b2blk);
  }
  uart_puts(" inst_pdb=0x"); uart_print_hex(inst_pdb);
  uart_puts(" inst_208=0x"); uart_print_hex(inst_lim);
  uart_puts(" inst_2a0=0x"); uart_print_hex(inst_2a0);
  if (is_ver3) {
    uart_puts("\n[NV BAR2] rb830b0=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_INVALIDATE));
    uart_puts(" r8a1d58=0x");
    uart_print_hex(nv_rd32(NV_PFB_FBHUB0_PCIE_FLUSH_SYSMEM_ADDR_LO));
    uart_puts(" r8a1d5c=0x");
    uart_print_hex(nv_rd32(NV_PFB_FBHUB0_PCIE_FLUSH_SYSMEM_ADDR_HI));
  } else {
    uart_puts("\n[NV BAR2] r070000=0x"); uart_print_hex(nv_rd32(NV_UFLUSH_FB_FLUSH));
    uart_puts(" rb830b0=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_INVALIDATE));
    uart_puts(" rb80f50=0x"); uart_print_hex(nv_rd32(NV_VFN_BUS_BIND_STATUS));
    uart_puts(" r100c80=0x"); uart_print_hex(nv_rd32(NV_PFB_FBHUB_PCIE_FLUSH_SYSMEM));
  }
  uart_puts("\n");
  bar_dump_vmm_walk("[NV BAR2] walk", &g_bar.bar2_vmm, gpu_va);
}

static int bar1_selftest_slot0(const struct nv_hw_info *hw, uint64_t b1_pa) {
  nv_pramin_zero(b1_pa, NV_PAGE_64K);
  if (nv_mmu_map_range(&g_bar.bar1_vmm, 0, NV_PAGE_64K, NV_PAGE_4K,
                       NV_MEM_TARGET_VRAM, b1_pa, 0, 0,
                       NV_MMU_KIND_GENERIC_VRAM, 0, 0) != 0)
    return -EIO;
  nv_mmu_hw_flush_pdb(g_bar.bar1_vmm.pdb_phys, 0, 1);

  if (!hw->bar1)
    return 0;

  volatile uint32_t *b1p = (volatile uint32_t *)hw->bar1;
  b1p[0] = NV_BAR1_SELFTEST_MAGIC0;
  b1p[NV_BAR1_SELFTEST_DWORD1] = NV_BAR1_SELFTEST_MAGIC1;
  __asm__ volatile("sfence" ::: "memory");
  uint32_t rd_b1 = b1p[0];
  uint32_t rd_pram = 0, rd_pram2 = 0;
  nv_pramin_read(b1_pa, &rd_pram, (uint32_t)sizeof(rd_pram));
  nv_pramin_read(b1_pa + NV_BAR1_SELFTEST_OFF1, &rd_pram2,
                 (uint32_t)sizeof(rd_pram2));
  uint32_t flt_st = nv_rd32(NV_VFN_MMU_FAULT_STATUS);

  if (rd_pram == NV_BAR1_SELFTEST_MAGIC0 &&
      rd_pram2 == NV_BAR1_SELFTEST_MAGIC1 && flt_st == 0) {
    uart_puts("[NV BAR] BAR1 ok wr=0x1BADB002 rd_b1=0x");
    uart_print_hex(rd_b1);
    uart_puts(" rd_pram=0x");
    uart_print_hex(rd_pram);
    uart_puts(" flt_st=0x0 lim=");
    print_int((int)(g_bar.bar1_limit >> NV_BAR1_MIB_SHIFT));
    uart_puts("M\n");
    return 0;
  }

  uart_puts("[NV BAR1] FAIL wr=0x1BADB002 rd_b1=0x"); uart_print_hex(rd_b1);
  uart_puts(" rd_pram=0x"); uart_print_hex(rd_pram);
  uart_puts(" rd_pram2=0x"); uart_print_hex(rd_pram2);
  uart_puts(" pa=0x"); uart_print_hex(b1_pa);
  if (g_bar.bar1_vmm.mmu_ver == NV_MMU_VER3) {
    uart_puts(" r0xb80f60=0x"); uart_print_hex(nv_rd32(NV_VFN_BUS_BAR1_BLOCK_LO));
    uart_puts(" r0xb80f64=0x"); uart_print_hex(nv_rd32(NV_VFN_BUS_BAR1_BLOCK_HI));
  } else {
    uart_puts(" r0xb80f40=0x"); uart_print_hex(nv_rd32(NV_VFN_BUS_BAR1_BLOCK));
    uart_puts(" r0xb80f50=0x"); uart_print_hex(nv_rd32(NV_VFN_BUS_BIND_STATUS));
  }
  uart_puts(" flt_st=0x"); uart_print_hex(flt_st);
  uart_puts(" flt_lo=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_FAULT_ADDR_LO));
  uart_puts(" flt_info=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_FAULT_INFO));
  uart_puts("\n");
  bar_dump_vmm_walk("[NV BAR1] walk", &g_bar.bar1_vmm, 0);
  return -EIO;
}

int nv_bar_init(void) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->ready)
    return -ENODEV;

  spinlock_init(&g_bar.lock);

  /* BAR2 setup (halve 32 MiB to 16 MiB for driver, matching r535_bar_new_) */
  uint64_t b2_lim = hw->bar2_size ? (hw->bar2_size >> 1) : NV_BAR2_MAX_BYTES;
  if (b2_lim > NV_BAR2_MAX_BYTES) b2_lim = NV_BAR2_MAX_BYTES;
  g_bar.bar2_limit = b2_lim;

  if (hw->gsp_ready && nv_vram_total_bytes() > 0) {
    /*
     * Wrap GSP-RM's pre-allocated `bar2_pde_base` directly instead of
     * replacing it: RM already built PD3/PD2/PD1/PD0 + 16 SPTs covering
     * 0..32 MiB and relies on `pd3[1]` / the upper half for its own BAR2
     * accesses. Overwriting PD3 with a fresh PDB would break GSP-RM.
     */
    int b2_ok = hw->bar2_pde_base
                    ? (nv_mmu_create_vmm_with_pdb(&g_bar.bar2_vmm, hw->bar2_pde_base,
                                                  0, 1, 0, &g_bar_vram_ops, 0) == 0)
                    : (nv_mmu_create_vmm(&g_bar.bar2_vmm, 1, 0, &g_bar_vram_ops, 0) == 0);
    if (b2_ok) {
      uint64_t test_pa = 0;
      if (nv_vram_alloc(NV_PAGE_4K, NV_PAGE_4K, &test_pa) == 0) {
        uint32_t magic = NV_BAR2_SELFTEST_MAGIC, magic_rb = 0;
        nv_pramin_write(test_pa, &magic, sizeof(magic));
        nv_pramin_read(test_pa, &magic_rb, sizeof(magic_rb));
        /* Map slot 0 to a real usable VRAM page with kind=6 (generic VRAM), priv=0. */
        if (nv_mmu_map_range(&g_bar.bar2_vmm, 0, NV_PAGE_4K, NV_PAGE_4K,
                             NV_MEM_TARGET_VRAM, test_pa, 0, 0,
                             NV_MMU_KIND_GENERIC_VRAM, 0, 0) == 0) {
          uint64_t pdb = hw->bar2_pde_base ? hw->bar2_pde_base : g_bar.bar2_vmm.pdb_phys;
          if (!hw->bar2_pde_base) {
            uint64_t pdbe = bar_walk_read(g_bar.bar2_vmm.pdb_phys, 0, 0);
            int pde_shift = (g_bar.bar2_vmm.mmu_ver == NV_MMU_VER3)
                                ? NV_MMU_PD4_LEVEL_SHIFT
                                : NV_MMU_PD3_LEVEL_SHIFT;
            nv_mmu_hw_flush_pdb(g_bar.bar2_vmm.pdb_phys, 0, 1);
            (void)nv_gsp_update_bar_pde(NV_BAR_IDX_2, pdbe, pde_shift);
          }
          nv_mmu_hw_flush_pdb(pdb, 0, 1);
          g_bar.initialized = 1;

          if (hw->bar2) {
            uint32_t bar2_rd0 = *(volatile uint32_t *)hw->bar2;
            uint32_t flt_st = nv_rd32(NV_VFN_MMU_FAULT_STATUS);
            if (bar2_rd0 == magic_rb && flt_st == 0) {
              uart_puts("[NV BAR] BAR2 ok rd0=0x");
              uart_print_hex(bar2_rd0);
              uart_puts(" flt_st=0x0\n");
            } else {
              nv_bar2_dump_debug(0);
              uart_puts("[NV BAR2] magic_rb=0x"); uart_print_hex(magic_rb);
              uart_puts(" test_pa=0x"); uart_print_hex(test_pa);
              uart_puts(" rd0=0x"); uart_print_hex(bar2_rd0);
              uart_puts(" flt_st=0x"); uart_print_hex(flt_st);
              uart_puts(" flt_lo=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_FAULT_ADDR_LO));
              uart_puts(" flt_info=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_FAULT_INFO));
              uart_puts("\n");
            }
          }
        }
      }
    }

    /*
     * BAR1 setup: manage the full PCI BAR1 aperture (up to 32 GiB on ReBAR
     * RTX 4090 / RTX 5090, or 256 MiB on small-BAR RTX 6000 Ada). Userspace
     * mmap() maps hw->bar1_phys + bar1_off directly into process page tables,
     * so BAR1 is NOT bounded by the kernel's 256 MiB ioremap_wc window
     * (hw->bar1_mapped_size is used only by kernel selftest slot 0 at VA 0).
     */
    uint64_t b1_lim = hw->bar1_size ? hw->bar1_size : NV_BAR1_DEFAULT_BYTES;
    if (b1_lim > NV_BAR1_MAX_MANAGED_BYTES) b1_lim = NV_BAR1_MAX_MANAGED_BYTES;
    b1_lim &= ~NV_PAGE_64K_MASK;
    g_bar.bar1_limit = b1_lim;

    int b1_ok = hw->bar1_pde_base
                    ? (nv_mmu_create_vmm_with_pdb(&g_bar.bar1_vmm, hw->bar1_pde_base, 0, 1, 0,
                                                  &g_bar_vram_ops, 0) == 0)
                    : (nv_mmu_create_vmm(&g_bar.bar1_vmm, 1, 0, &g_bar_vram_ops, 0) == 0);
    if (b1_ok) {
      g_bar.bar1_bmp[0] |= NV_BAR_SLOT0_MASK; /* reserve chunk 0 [0, 64 KiB) for BAR1 selftest */
      g_bar.bar1_used_chunks = 1U;
      uint64_t b1_test_pa = 0;
      if (nv_vram_alloc(NV_PAGE_64K, NV_PAGE_64K, &b1_test_pa) == 0) {
        if (!hw->bar1_pde_base) {
          /* Map slot 0 first so root PDB[0] is non-zero before UPDATE_BAR_PDE(1). */
          (void)nv_mmu_map_range(&g_bar.bar1_vmm, 0, NV_PAGE_64K, NV_PAGE_4K,
                                 NV_MEM_TARGET_VRAM, b1_test_pa, 0, 0,
                                 NV_MMU_KIND_GENERIC_VRAM, 0, 0);
          uint64_t pdbe = bar_walk_read(g_bar.bar1_vmm.pdb_phys, 0, 0);
          int pde_shift = (g_bar.bar1_vmm.mmu_ver == NV_MMU_VER3)
                              ? NV_MMU_PD4_LEVEL_SHIFT
                              : NV_MMU_PD3_LEVEL_SHIFT;
          nv_mmu_hw_flush_pdb(g_bar.bar1_vmm.pdb_phys, 0, 1);
          (void)nv_gsp_update_bar_pde(NV_BAR_IDX_1, pdbe, pde_shift);
        }
        (void)bar1_selftest_slot0(hw, b1_test_pa);
      }
    }
  }

  g_bar.initialized = 1;
  return 0;
}

volatile void *nv_bar2_map(uint64_t vram_phys, uint64_t size,
                           uint64_t *bar2_off_out) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->bar2 || size == 0)
    return 0;

  uint64_t aligned_off = vram_phys & NV_PAGE_4K_MASK;
  uint64_t pa_base = vram_phys - aligned_off;
  uint64_t total_sz = (size + aligned_off + NV_PAGE_4K_MASK) & ~NV_PAGE_4K_MASK;
  uint32_t npages = (uint32_t)(total_sz >> NV_PAGE_4K_SHIFT);

  uint64_t fl = spinlock_acquire_irqsave(&g_bar.lock);
  if (!g_bar.initialized || !g_bar.bar2_vmm.used) {
    spinlock_release_irqrestore(&g_bar.lock, fl);
    return 0;
  }

  uint32_t max_slots = (uint32_t)(g_bar.bar2_limit >> NV_PAGE_4K_SHIFT);
  uint32_t slot = 0;
  /* Reserve slot 0 for flush readback */
  if (g_bar.bar2_bmp[0] == 0) g_bar.bar2_bmp[0] |= NV_BAR_SLOT0_MASK;
  if (bmp_alloc_run(g_bar.bar2_bmp, max_slots, npages, &slot) != 0) {
    spinlock_release_irqrestore(&g_bar.lock, fl);
    return 0;
  }

  uint64_t gpu_va = (uint64_t)slot << NV_PAGE_4K_SHIFT;
  int rc = nv_mmu_map_range(&g_bar.bar2_vmm, gpu_va, total_sz, NV_PAGE_4K,
                            NV_MEM_TARGET_VRAM, pa_base, 0, 0,
                            NV_MMU_KIND_GENERIC_VRAM, 0, 0);
  if (rc != 0) {
    bmp_free_run(g_bar.bar2_bmp, max_slots, slot, npages);
    spinlock_release_irqrestore(&g_bar.lock, fl);
    return 0;
  }
  uint64_t pdb = hw->bar2_pde_base ? hw->bar2_pde_base : g_bar.bar2_vmm.pdb_phys;
  nv_mmu_hw_flush_pdb(pdb, 0, 1);
  spinlock_release_irqrestore(&g_bar.lock, fl);

  if (bar2_off_out) *bar2_off_out = gpu_va;
  return (volatile void *)((volatile uint8_t *)hw->bar2 + gpu_va + aligned_off);
}

void nv_bar2_unmap(uint64_t bar2_off, uint64_t size) {
  if (size == 0) return;
  const struct nv_hw_info *hw = nv_get_hw_info();
  uint64_t total_sz = (size + NV_PAGE_4K_MASK) & ~NV_PAGE_4K_MASK;
  uint32_t slot = (uint32_t)(bar2_off >> NV_PAGE_4K_SHIFT);
  uint32_t npages = (uint32_t)(total_sz >> NV_PAGE_4K_SHIFT);

  uint64_t fl = spinlock_acquire_irqsave(&g_bar.lock);
  if (g_bar.initialized && g_bar.bar2_vmm.used && slot > 0) {
    nv_mmu_unmap_range(&g_bar.bar2_vmm, (uint64_t)slot << NV_PAGE_4K_SHIFT, total_sz);
    uint64_t pdb = (hw && hw->bar2_pde_base) ? hw->bar2_pde_base : g_bar.bar2_vmm.pdb_phys;
    nv_mmu_hw_flush_pdb(pdb, 0, 1);
    bmp_free_run(g_bar.bar2_bmp, (uint32_t)(g_bar.bar2_limit >> NV_PAGE_4K_SHIFT),
                 slot, npages);
  }
  spinlock_release_irqrestore(&g_bar.lock, fl);
}

/*
 * Flush posted Write-Combining BAR2 stores all the way to GPU VRAM: `sfence`
 * drains CPU write-combining buffers onto PCIe, and the readback from reserved
 * slot 0 forces PCIe posted-write ordering before any GPU engine reads the data.
 */
void nv_bar2_flush(void) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!g_bar.initialized || !hw || !hw->bar2) return;
  __asm__ volatile("sfence" ::: "memory");
  (void)*(volatile const uint32_t *)hw->bar2;
}

int nv_bar1_alloc_map(uint64_t vram_phys, uint64_t size,
                      uint64_t *bar1_off_out, uint64_t *cpu_phys_out) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->ready || !hw->bar1_phys || size == 0)
    return -ENODEV;
  if (size > NV_BAR1_MAX_MANAGED_BYTES)
    return -ENOSPC;

  uint64_t aligned_off = vram_phys & NV_PAGE_64K_MASK;
  uint64_t pa_base = vram_phys - aligned_off;
  uint64_t total_sz = (size + aligned_off + NV_PAGE_64K_MASK) & ~NV_PAGE_64K_MASK;
  uint32_t nchunks = (uint32_t)(total_sz >> NV_PAGE_64K_SHIFT);

  uint64_t fl = spinlock_acquire_irqsave(&g_bar.lock);
  if (!g_bar.initialized || !g_bar.bar1_vmm.used) {
    spinlock_release_irqrestore(&g_bar.lock, fl);
    return -ENODEV;
  }

  /* Reserve chunk 0 [0, 64 KiB) for BAR1 selftest/flush readback. */
  if (g_bar.bar1_bmp[0] == 0) {
    g_bar.bar1_bmp[0] |= NV_BAR_SLOT0_MASK;
    if (g_bar.bar1_used_chunks == 0U)
      g_bar.bar1_used_chunks = 1U;
  }

  uint32_t max_chunks = (uint32_t)(g_bar.bar1_limit >> NV_PAGE_64K_SHIFT);
  int is_rebar = (g_bar.bar1_limit > NV_BAR1_SMALL_BAR_BYTES);
  /*
   * On ReBAR GPUs (> 256 MiB BAR1), hold back the final 2 MiB slot to avoid
   * host PCIe overfetch at the exact end of BAR1 (OpenRM Bug 529932/525381
   * WAR), and place 2 MiB-aligned/sized BOs top-down with 2 MiB PD0 leaf PTEs
   * (512x fewer PRAMIN writes and 0 SPT VRAM pages vs 4 KiB). Small-BAR GPUs
   * (<= 256 MiB, e.g. RTX 6000 Ada) keep the proven bottom-up 4 KiB SPT path.
   */
  uint32_t alloc_chunks = (is_rebar && max_chunks > NV_BAR1_CHUNKS_PER_2M)
                              ? (max_chunks - NV_BAR1_CHUNKS_PER_2M)
                              : max_chunks;
  int use_2m = is_rebar &&
               ((pa_base & NV_PAGE_2M_MASK) == 0ULL) &&
               (total_sz >= NV_PAGE_2M) &&
               ((total_sz & NV_PAGE_2M_MASK) == 0ULL);

  uint32_t start_chunk = 0;
  int alloc_rc = -ENOSPC;
  if (use_2m) {
    alloc_rc = bmp_alloc_run_2m_topdown(g_bar.bar1_bmp, alloc_chunks,
                                        nchunks, &start_chunk);
    if (alloc_rc != 0)
      use_2m = 0;
  }
  if (alloc_rc != 0)
    alloc_rc = bmp_alloc_run(g_bar.bar1_bmp, alloc_chunks, nchunks, &start_chunk);
  if (alloc_rc != 0) {
    uint32_t used_c = g_bar.bar1_used_chunks;
    uint64_t lim = g_bar.bar1_limit;
    spinlock_release_irqrestore(&g_bar.lock, fl);
    static uint32_t enospc_log = 0;
    if (enospc_log++ < NV_BAR1_ERR_LOG_LIMIT) {
      uart_puts("[NV BAR1] ENOSPC req=0x"); uart_print_hex(total_sz);
      uart_puts(" used_mb=");
      print_int((int)(((uint64_t)used_c << NV_PAGE_64K_SHIFT) >> NV_BAR1_MIB_SHIFT));
      uart_puts(" lim_mb=");
      print_int((int)(lim >> NV_BAR1_MIB_SHIFT));
      uart_puts("\n");
    }
    return -ENOSPC;
  }
  g_bar.bar1_used_chunks += nchunks;

  uint64_t bar1_off = (uint64_t)start_chunk << NV_PAGE_64K_SHIFT;
  uint32_t map_pg = use_2m ? (uint32_t)NV_PAGE_2M : (uint32_t)NV_PAGE_4K;
  int rc = nv_mmu_map_range(&g_bar.bar1_vmm, bar1_off, total_sz, map_pg,
                            NV_MEM_TARGET_VRAM, pa_base, 0, 0,
                            NV_MMU_KIND_GENERIC_VRAM, 0, 0);
  if (rc != 0) {
    uint32_t freed = bmp_free_run(g_bar.bar1_bmp, max_chunks, start_chunk, nchunks);
    g_bar.bar1_used_chunks = (g_bar.bar1_used_chunks >= freed)
                                 ? (g_bar.bar1_used_chunks - freed) : 0U;
    spinlock_release_irqrestore(&g_bar.lock, fl);
    return rc;
  }
  nv_mmu_hw_flush_pdb(g_bar.bar1_vmm.pdb_phys, 0, 1);
  spinlock_release_irqrestore(&g_bar.lock, fl);

  if (bar1_off_out) *bar1_off_out = bar1_off;
  if (cpu_phys_out) *cpu_phys_out = hw->bar1_phys + bar1_off + aligned_off;
  return 0;
}

/*
 * Return the BAR1 aperture size managed by `g_bar.bar1_bmp` (up to 32 GiB on
 * ReBAR GPUs like RTX 4090 / RTX 5090, or 256 MiB on small-BAR GPUs like
 * RTX 6000 Ada), reported to Mesa NVK via GETPARAM_VRAM_BAR_SIZE.
 */
uint64_t nv_bar1_managed_bytes(void) {
  if (g_bar.initialized && g_bar.bar1_limit)
    return g_bar.bar1_limit;
  const struct nv_hw_info *hw = nv_get_hw_info();
  uint64_t lim = NV_BAR1_DEFAULT_BYTES;
  if (hw && hw->bar1_size)
    lim = hw->bar1_size;
  if (lim > NV_BAR1_MAX_MANAGED_BYTES)
    lim = NV_BAR1_MAX_MANAGED_BYTES;
  return lim & ~NV_PAGE_64K_MASK;
}

void nv_bar1_free_unmap(uint64_t bar1_off, uint64_t size) {
  if (size == 0 || size > NV_BAR1_MAX_MANAGED_BYTES) return;
  uint64_t total_sz = (size + NV_PAGE_64K_MASK) & ~NV_PAGE_64K_MASK;
  uint32_t start_chunk = (uint32_t)(bar1_off >> NV_PAGE_64K_SHIFT);
  uint32_t nchunks = (uint32_t)(total_sz >> NV_PAGE_64K_SHIFT);

  uint64_t fl = spinlock_acquire_irqsave(&g_bar.lock);
  if (g_bar.initialized && g_bar.bar1_vmm.used && start_chunk > 0) {
    nv_mmu_unmap_range(&g_bar.bar1_vmm,
                       (uint64_t)start_chunk << NV_PAGE_64K_SHIFT, total_sz);
    nv_mmu_hw_flush_pdb(g_bar.bar1_vmm.pdb_phys, 0, 1);
    uint32_t freed = bmp_free_run(g_bar.bar1_bmp,
                                  (uint32_t)(g_bar.bar1_limit >> NV_PAGE_64K_SHIFT),
                                  start_chunk, nchunks);
    g_bar.bar1_used_chunks = (g_bar.bar1_used_chunks >= freed)
                                 ? (g_bar.bar1_used_chunks - freed) : 0U;
  }
  spinlock_release_irqrestore(&g_bar.lock, fl);
}

/*
 * Map a BAR1 CPU physical window into a user process's v2 address space
 * (selecting the high compat VA band for Linux-ABI processes) and apply the
 * requested PAT cache mode (typically PAT4 Write-Combining for VRAM access).
 */
int nv_bar1_user_map(struct process *grp, uint64_t cpu_phys, uint64_t size,
                     int cache_mode, uint64_t hint_va, uint32_t map_flags,
                     uint64_t *va_out) {
  if (!grp || !grp->as || grp->as->ver != AS_V2 || !va_out || size == 0)
    return -EINVAL;

  struct addr_space *as = grp->as;
  uint64_t rlen = (size + NV_PAGE_4K_MASK) & ~NV_PAGE_4K_MASK;
  if (rlen < size)
    return -EINVAL;
  int ia32 = ((grp->abi_flags & PROC_FLAG_LINUX_IA32) != 0) ||
             (as->layout == VM_LAYOUT_COMPAT && as->va_hi &&
              as->va_hi <= 0x100000000ULL);
  uint64_t base = 0;

  if (map_flags & VM_MAP_FIXED) {
    if (!hint_va || (hint_va & NV_PAGE_4K_MASK) || hint_va + rlen < hint_va ||
        !vm_range_is_user(as, hint_va, rlen) ||
        (ia32 && hint_va + rlen > 0xFFFF0000ULL))
      return -EINVAL;
    (void)vm_munmap_range(grp, hint_va, rlen);
    if (vm_region_insert(as, hint_va, rlen, VM_PROT_READ | VM_PROT_WRITE,
                         VMK_FB, VM_MAP_SHARED, 0, 0) != 0)
      return -ENOMEM;
    base = hint_va;
  } else {
    if (vm_region_alloc_user_hole(as, ia32, NV_BAR1_COMPAT_MMAP_LO,
                                  NV_BAR1_COMPAT_MMAP_HI, rlen,
                                  VM_PROT_READ | VM_PROT_WRITE, VMK_FB,
                                  VM_MAP_SHARED, 0, 0, &base) != 0)
      return -ENOMEM;
  }

  for (uint64_t off = 0; off < rlen; off += NV_PAGE_4K) {
    if (((off >> NV_PAGE_4K_SHIFT) & NV_U64_BIT_MASK) == 0ULL && off != 0ULL)
      vm_arch_tlb_poll();
    if (vm_map_page(as, base + off, cpu_phys + off,
                    VM_PROT_READ | VM_PROT_WRITE, VMK_FB) != 0 ||
        (cache_mode != 0 && vm_arch_set_cache(as, base + off, cache_mode) != 0)) {
      vm_munmap_range(grp, base, rlen);
      return -ENOMEM;
    }
  }

  *va_out = base;
  return 0;
}

#endif /* __x86_64__ */
