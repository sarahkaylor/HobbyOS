/*
 * nv_core_test.c - Host unit tests for HobbyOS NVIDIA (Ada AD102 & Blackwell
 * GB202) VRAM buddy allocator (24/32/48 GiB), GPU MMU (VER2 5-level 49b &
 * VER3 6-level 57b), 64-bit semaphores + DRM syncobj/timeline, and Linux
 * Nouveau DRM UAPI ABI layouts.
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv_core.h"
#include "nv_drm.h"
#include "errno.h"

/* ---- Mock kernel frame/phys/MMIO primitives for NV_HOST_TEST ------------ */

static constexpr uint32_t HOST_MAX_FRAMES = 512U;
static constexpr uint64_t HOST_PAGE_SIZE  = NV_PAGE_4K;
static constexpr uint32_t HOST_PAGE_SHIFT = 12U;

static constexpr uint64_t TEST_KIB = 1ULL << 10;
static constexpr uint64_t TEST_MIB = 1ULL << 20;
static constexpr uint64_t TEST_GIB = 1ULL << 30;

/*
 * Turing/Ada 49-bit 5-level GPU MMU virtual-address splits and PTE/PDE fields:
 *   PD3 [48:47] (2b,   4 x  8B) -> PD2 [46:38] (9b, 512 x  8B)
 *   -> PD1 [37:29] (9b, 512 x  8B) -> PD0 [28:21] (8b, 256 x 16B dual-PDE)
 *   -> LPT [20:16] (5b, 32 x 8B, 64K) on PD0 word 0, or 2M leaf on word 0
 *   -> SPT [20:12] (9b, 512 x 8B, 4K) on PD0 word 1.
 * PTE/PDE stores (phys >> 4), so for 4K-aligned pages with kind == 0,
 * bits [51:8] hold the 4K PFN: phys == (entry >> 8) << 12.
 */
static constexpr uint32_t MMU_PD4_SHIFT         = 56U;
static constexpr uint64_t MMU_PD4_MASK          = 0x1ULL;
static constexpr uint32_t MMU_PD3_SHIFT         = 47U;
static constexpr uint64_t MMU_PD3_MASK          = 0x3ULL;
static constexpr uint64_t MMU_VER3_PD3_MASK     = 0x1FFULL;
static constexpr uint32_t MMU_PD2_SHIFT         = 38U;
static constexpr uint64_t MMU_PD2_MASK          = 0x1FFULL;
static constexpr uint32_t MMU_PD1_SHIFT         = 29U;
static constexpr uint64_t MMU_PD1_MASK          = 0x1FFULL;
static constexpr uint32_t MMU_PD0_SHIFT         = 21U;
static constexpr uint64_t MMU_PD0_MASK          = 0xFFULL;
static constexpr uint32_t MMU_LPT_SHIFT         = 16U;
static constexpr uint64_t MMU_LPT_MASK          = 0x1FULL;
static constexpr uint32_t MMU_SPT_SHIFT         = 12U;
static constexpr uint64_t MMU_SPT_MASK          = 0x1FFULL;
static constexpr uint32_t MMU_PD0_ENTRY_QWORDS  = 2U;
static constexpr uint32_t MMU_PD0_WORD_BIG      = 0U;
static constexpr uint32_t MMU_PD0_WORD_SMALL    = 1U;
static constexpr uint32_t MMU_PTE_ADDR_SHIFT    = 8U;
static constexpr uint64_t MMU_PTE_APERTURE_MASK = 0x6ULL;
static constexpr uint64_t MMU_VER3_PTE_PCF_MASK = 0x1FULL;
static constexpr uint8_t  MMU_KIND_GENERIC_VRAM = 6U;

static alignas(HOST_PAGE_SIZE) uint8_t host_frames[HOST_MAX_FRAMES][HOST_PAGE_SIZE];
static uint8_t host_frame_used[HOST_MAX_FRAMES];
static int host_live_frames = 0;
static int host_tlb_flushes = 0;

/* Frame index 0 is reserved so physical address 0 remains the allocation failure sentinel. */
uint64_t nv_host_frame_alloc_zeroed(void) {
  for (uint32_t i = 1; i < HOST_MAX_FRAMES; i++) {
    if (!host_frame_used[i]) {
      host_frame_used[i] = 1;
      host_live_frames++;
      memset(host_frames[i], 0, HOST_PAGE_SIZE);
      return (uint64_t)i << HOST_PAGE_SHIFT;
    }
  }
  return 0;
}

void nv_host_frame_free(uint64_t phys) {
  uint64_t idx = phys >> HOST_PAGE_SHIFT;
  assert(idx > 0 && idx < HOST_MAX_FRAMES);
  assert(host_frame_used[idx] == 1);
  host_frame_used[idx] = 0;
  host_live_frames--;
}

void *nv_host_phys_to_virt(uint64_t phys) {
  uint64_t idx = phys >> HOST_PAGE_SHIFT;
  assert(idx > 0 && idx < HOST_MAX_FRAMES);
  return host_frames[idx];
}

uint64_t nv_host_frame_alloc_contig(uint32_t npages) {
  uint32_t run = 0, start = 0;
  for (uint32_t i = 1; i < HOST_MAX_FRAMES; i++) {
    if (!host_frame_used[i]) {
      if (run == 0) start = i;
      run++;
      if (run == npages) {
        for (uint32_t k = 0; k < npages; k++) {
          host_frame_used[start + k] = 1;
          host_live_frames++;
          memset(host_frames[start + k], 0, HOST_PAGE_SIZE);
        }
        return (uint64_t)start << HOST_PAGE_SHIFT;
      }
    } else {
      run = 0;
    }
  }
  return 0;
}

uint64_t nv_host_frame_free_bytes(void) {
  return (uint64_t)((int)HOST_MAX_FRAMES - 1 - host_live_frames) * HOST_PAGE_SIZE;
}

void nv_mmu_hw_flush_pdb(uint64_t pdb_phys, int is_sysmem, int is_bar) {
  (void)pdb_phys;
  (void)is_sysmem;
  (void)is_bar;
  host_tlb_flushes++;
}

/*
 * ---- Test 1: 48 GiB VRAM Buddy Allocator & GART Sysmem BOs --------------
 * Covers:
 *   - 48 GiB (RTX 6000 Ada) buddy initialization and byte accounting.
 *   - Natural alignment for 4 KiB, 64 KiB, 2 MiB, and 16 GiB allocations,
 *     plus non-power-of-two exact tail-trim (3 x 64 KiB).
 *   - Full buddy coalescing across scrambled-order frees, verified by
 *     subsequently allocating two concurrent 16 GiB blocks.
 *   - GART scatter-gather (> NV_GART_INLINE_PAGES = 16 pages) zero-leak teardown.
 *   - Base-0 reservation guard (64 KiB carved out so valid phys is never 0).
 *   - Multi-region initialization across disjoint VRAM spans around a carveout.
 */
static void test_vram_buddy_48g(void) {
  constexpr uint64_t BASE               = 0x10000000ULL;
  constexpr uint64_t SIZE               = 48ULL * TEST_GIB; /* 48 GiB RTX 6000 Ada */
  constexpr uint64_t TAIL_TRIM_SIZE     = 3ULL * NV_PAGE_64K;
  constexpr uint64_t BLOCK_16G          = 16ULL * TEST_GIB;
  constexpr uint64_t GART_SG_PAGES      = 20ULL; /* > NV_GART_INLINE_PAGES (16) */
  constexpr uint64_t ZERO_BASE_SPAN     = 1ULL * TEST_MIB;
  constexpr uint64_t ZERO_BASE_GUARD    = 64ULL * TEST_KIB;
  constexpr uint64_t REGION0_BASE       = 0x400000000ULL;
  constexpr uint64_t REGION1_BASE       = 0x800000000ULL;
  constexpr uint32_t REGION_COUNT       = 2U;
  constexpr uint64_t MULTI_REGION_TOTAL = (uint64_t)REGION_COUNT * BLOCK_16G;

  assert(nv_vram_init(BASE, SIZE) == 0);
  assert(nv_vram_total_bytes() == SIZE);
  assert(nv_vram_free_bytes() == SIZE);
  assert(nv_vram_used_bytes() == 0);

  /* Alignment checks: 4K, 64K, 2M, non-power-of-two exact tail trim */
  uint64_t p4k = 0, p64k = 0, p2m = 0, pexact = 0, big = 0;
  assert(nv_vram_alloc(NV_PAGE_4K, NV_PAGE_4K, &p4k) == 0);
  assert((p4k & (NV_PAGE_4K - 1)) == 0);

  assert(nv_vram_alloc(NV_PAGE_64K, NV_PAGE_64K, &p64k) == 0);
  assert((p64k & (NV_PAGE_64K - 1)) == 0);

  assert(nv_vram_alloc(NV_PAGE_2M, NV_PAGE_2M, &p2m) == 0);
  assert((p2m & (NV_PAGE_2M - 1)) == 0);

  /* 3 * 64K is non-power-of-2 chunk count (tests buddy tail-trim); >64K rounds to 64K */
  assert(nv_vram_alloc(TAIL_TRIM_SIZE, NV_PAGE_64K, &pexact) == 0);
  assert((pexact & (NV_PAGE_64K - 1)) == 0);

  /* Allocate 16 GiB block */
  assert(nv_vram_alloc(BLOCK_16G, NV_PAGE_2M, &big) == 0);
  assert((big & (NV_PAGE_2M - 1)) == 0);

  uint64_t expected_used = NV_PAGE_4K + NV_PAGE_64K + NV_PAGE_2M +
                           TAIL_TRIM_SIZE + BLOCK_16G;
  assert(nv_vram_used_bytes() == expected_used);
  assert(nv_vram_free_bytes() == SIZE - expected_used);

  /* Free in scrambled order and verify full coalescing */
  nv_vram_free(p2m, NV_PAGE_2M);
  nv_vram_free(p4k, NV_PAGE_4K);
  nv_vram_free(big, BLOCK_16G);
  nv_vram_free(pexact, TAIL_TRIM_SIZE);
  nv_vram_free(p64k, NV_PAGE_64K);
  assert(nv_vram_free_bytes() == SIZE);
  assert(nv_vram_used_bytes() == 0);

  /* Also verify GART contig & scatter-gather > 16 pages with zero frame leaks */
  int gart_start = host_live_frames;
  struct nv_gart_bo sg;
  assert(nv_gart_alloc(GART_SG_PAGES * NV_PAGE_4K, 0, &sg) == 0);
  assert(sg.npages == GART_SG_PAGES);
  assert(nv_gart_page_phys(&sg, 0) != 0);
  assert(nv_gart_page_phys(&sg, GART_SG_PAGES - 1ULL) != 0);
  nv_gart_free(&sg);
  assert(host_live_frames == gart_start);

  /* Verify coalesced 16 GiB * 2 works simultaneously */
  uint64_t b1 = 0, b2 = 0;
  assert(nv_vram_alloc(BLOCK_16G, NV_PAGE_2M, &b1) == 0);
  assert(nv_vram_alloc(BLOCK_16G, NV_PAGE_2M, &b2) == 0);
  assert(b1 != b2);
  nv_vram_free(b1, BLOCK_16G);
  nv_vram_free(b2, BLOCK_16G);

  /* Ensure offset 0 is never handed out when base==0 (first 64 KiB reserved). */
  assert(nv_vram_init(0ULL, ZERO_BASE_SPAN) == 0);
  assert(nv_vram_total_bytes() == ZERO_BASE_SPAN - ZERO_BASE_GUARD);
  uint64_t nz = 0;
  assert(nv_vram_alloc(NV_PAGE_4K, NV_PAGE_4K, &nz) == 0);
  assert(nz != 0);
  nv_vram_free(nz, NV_PAGE_4K);

  /* Multi-region test (split around carveout) */
  struct nv_fb_region regs[REGION_COUNT] = {
    { REGION0_BASE, BLOCK_16G },
    { REGION1_BASE, BLOCK_16G },
  };
  assert(nv_vram_init_regions(regs, REGION_COUNT) == 0);
  assert(nv_vram_total_bytes() == MULTI_REGION_TOTAL);
  uint64_t ra = 0, rb = 0;
  assert(nv_vram_alloc(BLOCK_16G, NV_PAGE_2M, &ra) == 0);
  assert(nv_vram_alloc(BLOCK_16G, NV_PAGE_2M, &rb) == 0);
  assert(ra != rb);
  nv_vram_free(ra, BLOCK_16G);
  nv_vram_free(rb, BLOCK_16G);
  nv_vram_reset();
  printf("[PASS] test_vram_buddy_48g\n");
}

/*
 * ---- Test 1b: 24 GiB (RTX 4090) & 32 GiB (RTX 5090) VRAM Buddy ----------
 * Verifies exact usable-capacity accounting, multi-region layout matching live
 * RTX 5090 FB regions, and full coalescing across 24 GiB and 32 GiB spans.
 */
static void test_vram_buddy_4090_5090(void) {
  constexpr uint64_t BASE_4090  = 0x10000000ULL;
  constexpr uint64_t SIZE_24G   = 24ULL * TEST_GIB; /* RTX 4090 AD102 */
  constexpr uint64_t BLOCK_8G   = 8ULL * TEST_GIB;
  constexpr uint64_t SIZE_32G   = 32ULL * TEST_GIB; /* RTX 5090 GB202 */
  constexpr uint64_t BLOCK_16G  = 16ULL * TEST_GIB;
  constexpr uint64_t GB202_R0_SZ = 0x7E1930000ULL;  /* live RTX 5090 usable FB region 0 */
  constexpr uint64_t GB202_R0_GUARD = 64ULL * TEST_KIB;

  /* RTX 4090: 24 GiB single span */
  assert(nv_vram_init(BASE_4090, SIZE_24G) == 0);
  assert(nv_vram_total_bytes() == SIZE_24G);
  uint64_t a1 = 0, a2 = 0, a3 = 0;
  assert(nv_vram_alloc(BLOCK_8G, NV_PAGE_2M, &a1) == 0);
  assert(nv_vram_alloc(BLOCK_8G, NV_PAGE_2M, &a2) == 0);
  assert(nv_vram_alloc(NV_PAGE_64K, NV_PAGE_64K, &a3) == 0);
  assert(a1 != a2 && (a1 & (NV_PAGE_2M - 1)) == 0 && (a2 & (NV_PAGE_2M - 1)) == 0);
  nv_vram_free(a2, BLOCK_8G);
  nv_vram_free(a3, NV_PAGE_64K);
  nv_vram_free(a1, BLOCK_8G);
  assert(nv_vram_free_bytes() == SIZE_24G);
  assert(nv_vram_used_bytes() == 0);

  /* RTX 5090: 32 GiB span + live base-0 FB region layout */
  assert(nv_vram_init(BASE_4090, SIZE_32G) == 0);
  assert(nv_vram_total_bytes() == SIZE_32G);
  uint64_t b1 = 0, b2 = 0;
  assert(nv_vram_alloc(BLOCK_16G, NV_PAGE_2M, &b1) == 0);
  assert(nv_vram_alloc(BLOCK_8G, NV_PAGE_2M, &b2) == 0);
  assert(b1 != b2);
  nv_vram_free(b1, BLOCK_16G);
  nv_vram_free(b2, BLOCK_8G);
  assert(nv_vram_used_bytes() == 0);

  struct nv_fb_region gb202_reg = { 0ULL, GB202_R0_SZ };
  assert(nv_vram_init_regions(&gb202_reg, 1U) == 0);
  assert(nv_vram_total_bytes() == GB202_R0_SZ - GB202_R0_GUARD);
  uint64_t c1 = 0, c2 = 0;
  assert(nv_vram_alloc(BLOCK_8G, NV_PAGE_2M, &c1) == 0);
  assert(c1 != 0 && (c1 & (NV_PAGE_2M - 1)) == 0);
  assert(nv_vram_alloc(BLOCK_8G, NV_PAGE_2M, &c2) == 0);
  assert(c2 != c1);
  nv_vram_free(c2, BLOCK_8G);
  nv_vram_free(c1, BLOCK_8G);
  assert(nv_vram_used_bytes() == 0);

  nv_vram_reset();
  printf("[PASS] test_vram_buddy_4090_5090\n");
}

/* ---- Test 2: 5-Level Turing/Ada GPU MMU --------------------------------- */
static uint64_t walk_pte(const struct nv_vmm *vmm, uint64_t gpu_va, uint32_t page_size) {
  uint32_t i3 = (uint32_t)((gpu_va >> MMU_PD3_SHIFT) & MMU_PD3_MASK);
  uint32_t i2 = (uint32_t)((gpu_va >> MMU_PD2_SHIFT) & MMU_PD2_MASK);
  uint32_t i1 = (uint32_t)((gpu_va >> MMU_PD1_SHIFT) & MMU_PD1_MASK);
  uint32_t i0 = (uint32_t)((gpu_va >> MMU_PD0_SHIFT) & MMU_PD0_MASK);

  uint64_t *pd3 = (uint64_t *)nv_host_phys_to_virt(vmm->pdb_phys);
  uint64_t e3 = pd3[i3];
  assert(e3 != 0);
  uint64_t *pd2 =
      (uint64_t *)nv_host_phys_to_virt((e3 >> MMU_PTE_ADDR_SHIFT) << HOST_PAGE_SHIFT);
  uint64_t e2 = pd2[i2];
  assert(e2 != 0);
  uint64_t *pd1 =
      (uint64_t *)nv_host_phys_to_virt((e2 >> MMU_PTE_ADDR_SHIFT) << HOST_PAGE_SHIFT);
  uint64_t e1 = pd1[i1];
  assert(e1 != 0);
  uint64_t *pd0 =
      (uint64_t *)nv_host_phys_to_virt((e1 >> MMU_PTE_ADDR_SHIFT) << HOST_PAGE_SHIFT);

  if (page_size == NV_PAGE_2M) {
    return pd0[i0 * MMU_PD0_ENTRY_QWORDS + MMU_PD0_WORD_BIG];
  } else if (page_size == NV_PAGE_64K) {
    uint64_t d0 = pd0[i0 * MMU_PD0_ENTRY_QWORDS + MMU_PD0_WORD_BIG];
    assert(d0 != 0);
    uint64_t *lpt =
        (uint64_t *)nv_host_phys_to_virt((d0 >> MMU_PTE_ADDR_SHIFT) << HOST_PAGE_SHIFT);
    return lpt[(gpu_va >> MMU_LPT_SHIFT) & MMU_LPT_MASK];
  } else {
    uint64_t d1 = pd0[i0 * MMU_PD0_ENTRY_QWORDS + MMU_PD0_WORD_SMALL];
    assert(d1 != 0);
    uint64_t *spt =
        (uint64_t *)nv_host_phys_to_virt((d1 >> MMU_PTE_ADDR_SHIFT) << HOST_PAGE_SHIFT);
    return spt[(gpu_va >> MMU_SPT_SHIFT) & MMU_SPT_MASK];
  }
}

/*
 * Covers raw 5-level hardware page-table encoding and teardown:
 *   - 2 MiB VRAM leaf PTE encoding in PD0 word 0.
 *   - 64 KiB RO VRAM LPT PTE and 4 KiB privileged coherent-sysmem SPT PTE
 *     coexisting inside the same 2 MiB PD0 dual-PDE slot.
 *   - Sparse mapping encoding (VALID=0, VOL=1) for both sub-2M (4K SPT) and
 *     2M-aligned (PD0 leaf) ranges.
 *   - TLB flush hook invocation, single-page unmap clearing, and full
 *     nv_mmu_destroy_vmm() reclamation with zero leaked mock frames.
 */
static void test_mmu_5level(void) {
  constexpr uint64_t VA_2M           = 0x200000000ULL;
  constexpr uint64_t PA_2M           = 0x40000000ULL;
  constexpr uint64_t VA_DUAL_BASE    = 0x100000000ULL;
  constexpr uint64_t DUAL_64K_PAGES  = 2ULL;
  constexpr uint64_t DUAL_64K_SPAN   = DUAL_64K_PAGES * NV_PAGE_64K;
  constexpr uint64_t PA_64K_BASE     = 0x80000000ULL;
  constexpr uint64_t PA_4K_SYSMEM    = 0xABCDE000ULL;
  constexpr uint64_t VA_SPARSE_SUB2M = 0x300000000ULL;
  constexpr uint64_t VA_SPARSE_2M    = VA_SPARSE_SUB2M + NV_PAGE_2M;

  int start_frames = host_live_frames;
  host_tlb_flushes = 0;

  struct nv_vmm vmm;
  assert(nv_mmu_create_vmm(&vmm, 0, 1, 0, 0) == 0);
  assert(vmm.pdb_phys != 0);

  /* Map 2M VRAM page */
  assert(nv_mmu_map_range(&vmm, VA_2M, NV_PAGE_2M, NV_PAGE_2M,
                          NV_MEM_TARGET_VRAM, PA_2M, 0, 0, 0, 0, 0) == 0);
  uint64_t pte2m = walk_pte(&vmm, VA_2M, NV_PAGE_2M);
  assert((pte2m & NV_MMU_PTE_VALID) != 0);
  assert(((pte2m >> MMU_PTE_ADDR_SHIFT) << HOST_PAGE_SHIFT) == PA_2M);

  /* Map 64K LPT page */
  assert(nv_mmu_map_range(&vmm, VA_DUAL_BASE, DUAL_64K_SPAN, NV_PAGE_64K,
                          NV_MEM_TARGET_VRAM, PA_64K_BASE, 0, 0, 0, 1, 0) == 0);
  uint64_t pte64 = walk_pte(&vmm, VA_DUAL_BASE + NV_PAGE_64K, NV_PAGE_64K);
  assert((pte64 & NV_MMU_PTE_VALID) != 0);
  assert((pte64 & NV_MMU_PTE_RO) != 0);
  assert(((pte64 >> MMU_PTE_ADDR_SHIFT) << HOST_PAGE_SHIFT) ==
         PA_64K_BASE + NV_PAGE_64K);

  /* Map 4K SPT page in the SAME 2M region alongside 64K -> verifies dual-PDE */
  assert(nv_mmu_map_range(&vmm, VA_DUAL_BASE + DUAL_64K_SPAN, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_SYSMEM, PA_4K_SYSMEM, 0, 0, 0, 0, 1) == 0);
  uint64_t pte4 = walk_pte(&vmm, VA_DUAL_BASE + DUAL_64K_SPAN, NV_PAGE_4K);
  assert((pte4 & NV_MMU_PTE_VALID) != 0);
  assert((pte4 & NV_MMU_PTE_VOL) != 0);
  assert((pte4 & NV_MMU_PTE_PRIV) != 0);
  assert((pte4 & MMU_PTE_APERTURE_MASK) == NV_MMU_PTE_SYS_COH);
  assert(((pte4 >> MMU_PTE_ADDR_SHIFT) << HOST_PAGE_SHIFT) == PA_4K_SYSMEM);

  /* VER2 L2-cached GART encoding: SYS_COH with VOL=0 (vs SYSMEM SYS_COH|VOL) */
  uint64_t pte_sys = nv_mmu_encode_pte_ver(NV_MMU_VER2, PA_4K_SYSMEM,
                                           NV_MEM_TARGET_SYSMEM, 0U, 0, 1);
  assert((pte_sys & MMU_PTE_APERTURE_MASK) == NV_MMU_PTE_SYS_COH);
  assert((pte_sys & NV_MMU_PTE_VOL) != 0);
  uint64_t pte_cached = nv_mmu_encode_pte_ver(NV_MMU_VER2, PA_4K_SYSMEM,
                                              NV_MEM_TARGET_SYSMEM_CACHED, 0U, 0, 1);
  assert((pte_cached & MMU_PTE_APERTURE_MASK) == NV_MMU_PTE_SYS_COH);
  assert((pte_cached & NV_MMU_PTE_VOL) == 0);
  assert((pte_cached & NV_MMU_PTE_VALID) != 0);
  assert(nv_mmu_map_range(&vmm, VA_DUAL_BASE + DUAL_64K_SPAN + NV_PAGE_4K,
                          NV_PAGE_4K, NV_PAGE_4K, NV_MEM_TARGET_SYSMEM_CACHED,
                          PA_4K_SYSMEM, 0, 0, 0, 0, 1) == 0);
  uint64_t pte4_c = walk_pte(&vmm, VA_DUAL_BASE + DUAL_64K_SPAN + NV_PAGE_4K, NV_PAGE_4K);
  assert((pte4_c & MMU_PTE_APERTURE_MASK) == NV_MMU_PTE_SYS_COH);
  assert((pte4_c & NV_MMU_PTE_VOL) == 0);

  /* Sparse mapping: sub-2M goes to 4K SPT (valid=0, VOL=1); 2M goes to PD0 */
  assert(nv_mmu_map_sparse(&vmm, VA_SPARSE_SUB2M, DUAL_64K_SPAN) == 0);
  uint64_t ptesp = walk_pte(&vmm, VA_SPARSE_SUB2M, NV_PAGE_4K);
  assert((ptesp & NV_MMU_PTE_VALID) == 0);
  assert((ptesp & NV_MMU_PTE_VOL) != 0);
  assert(nv_mmu_map_sparse(&vmm, VA_SPARSE_2M, NV_PAGE_2M) == 0);
  uint64_t ptesp2m = walk_pte(&vmm, VA_SPARSE_2M, NV_PAGE_2M);
  assert((ptesp2m & NV_MMU_PTE_VALID) == 0);
  assert((ptesp2m & NV_MMU_PTE_VOL) != 0);

  nv_mmu_flush_tlb(&vmm);
  assert(host_tlb_flushes == 1);

  assert(nv_mmu_unmap_range(&vmm, VA_DUAL_BASE + DUAL_64K_SPAN, NV_PAGE_4K) == 0);
  assert(walk_pte(&vmm, VA_DUAL_BASE + DUAL_64K_SPAN, NV_PAGE_4K) == 0);

  nv_mmu_destroy_vmm(&vmm);
  assert(host_live_frames == start_frames);
  printf("[PASS] test_mmu_5level\n");
}

/* ---- Test 2b: 6-Level 57-bit Hopper/Blackwell GPU MMU (VER3) ------------ */
static uint64_t walk_pte_ver3(const struct nv_vmm *vmm, uint64_t gpu_va,
                              uint32_t page_size) {
  uint32_t i4 = (uint32_t)((gpu_va >> MMU_PD4_SHIFT) & MMU_PD4_MASK);
  uint32_t i3 = (uint32_t)((gpu_va >> MMU_PD3_SHIFT) & MMU_VER3_PD3_MASK);
  uint32_t i2 = (uint32_t)((gpu_va >> MMU_PD2_SHIFT) & MMU_PD2_MASK);
  uint32_t i1 = (uint32_t)((gpu_va >> MMU_PD1_SHIFT) & MMU_PD1_MASK);
  uint32_t i0 = (uint32_t)((gpu_va >> MMU_PD0_SHIFT) & MMU_PD0_MASK);

  uint64_t *pd4 = (uint64_t *)nv_host_phys_to_virt(vmm->pdb_phys);
  uint64_t e4 = pd4[i4];
  assert((e4 & ~NV_MMU_VER3_ADDR_MASK) == NV_MMU_VER3_PDE_SYS_COH);
  uint64_t *pd3 = (uint64_t *)nv_host_phys_to_virt(e4 & NV_MMU_VER3_ADDR_MASK);
  uint64_t e3 = pd3[i3];
  assert((e3 & ~NV_MMU_VER3_ADDR_MASK) == NV_MMU_VER3_PDE_SYS_COH);
  uint64_t *pd2 = (uint64_t *)nv_host_phys_to_virt(e3 & NV_MMU_VER3_ADDR_MASK);
  uint64_t e2 = pd2[i2];
  assert((e2 & ~NV_MMU_VER3_ADDR_MASK) == NV_MMU_VER3_PDE_SYS_COH);
  uint64_t *pd1 = (uint64_t *)nv_host_phys_to_virt(e2 & NV_MMU_VER3_ADDR_MASK);
  uint64_t e1 = pd1[i1];
  assert((e1 & ~NV_MMU_VER3_ADDR_MASK) == NV_MMU_VER3_PDE_SYS_COH);
  uint64_t *pd0 = (uint64_t *)nv_host_phys_to_virt(e1 & NV_MMU_VER3_ADDR_MASK);

  if (page_size == NV_PAGE_2M) {
    return pd0[i0 * MMU_PD0_ENTRY_QWORDS + MMU_PD0_WORD_BIG];
  } else if (page_size == NV_PAGE_64K) {
    uint64_t d0 = pd0[i0 * MMU_PD0_ENTRY_QWORDS + MMU_PD0_WORD_BIG];
    assert((d0 & ~NV_MMU_VER3_ADDR_BIG_MASK) == NV_MMU_VER3_PDE_SYS_COH);
    uint64_t *lpt = (uint64_t *)nv_host_phys_to_virt(d0 & NV_MMU_VER3_ADDR_BIG_MASK);
    return lpt[(gpu_va >> MMU_LPT_SHIFT) & MMU_LPT_MASK];
  } else {
    uint64_t d1 = pd0[i0 * MMU_PD0_ENTRY_QWORDS + MMU_PD0_WORD_SMALL];
    assert((d1 & ~NV_MMU_VER3_ADDR_MASK) == NV_MMU_VER3_PDE_SYS_COH);
    uint64_t *spt = (uint64_t *)nv_host_phys_to_virt(d1 & NV_MMU_VER3_ADDR_MASK);
    return spt[(gpu_va >> MMU_SPT_SHIFT) & MMU_SPT_MASK];
  }
}

/*
 * Covers Blackwell GB202 / Hopper GH100 MMU VER3 (6-level 57-bit VA):
 *   - Unshifted PDE/PTE physical address encoding, VER3 PDE PCF (VRAM vs
 *     coherent sysmem), VER3 PTE PCF (0x10..0x17 ACD encodings), and KIND[11:8].
 *   - High 57-bit VAs spanning both PD4[1] (bit 56 set) and PD3[256] (bit 55
 *     set, above VER2's 49-bit ceiling).
 *   - Dual-PDE 64 KiB RO VRAM + 4 KiB privileged coherent sysmem coexistence.
 *   - 2 MiB leaf overwrite reclaiming both LPT and SPT tables with zero leaks.
 *   - Sparse PD0 and 4K SPT VER3 encodings, unmap, and full tree teardown.
 */
static void test_mmu_6level_ver3(void) {
  constexpr uint64_t VA_HI_PD4       = (1ULL << MMU_PD4_SHIFT) + 0x200000000ULL;
  constexpr uint64_t PA_2M           = 0x700000000ULL; /* > 4 GiB VRAM PA (32 GiB GPU) */
  constexpr uint64_t VA_HI_PD3       = (1ULL << 55) + 0x100000000ULL; /* PD3[256] */
  constexpr uint64_t DUAL_64K_SPAN   = 2ULL * NV_PAGE_64K;
  constexpr uint64_t PA_64K_BASE     = 0x580000000ULL;
  constexpr uint64_t PA_4K_SYSMEM    = 0x000380012000ULL; /* > 4 GiB sysmem PA */
  constexpr uint64_t VA_OVERWRITE_2M = VA_HI_PD3 + NV_PAGE_2M;
  constexpr uint64_t PA_OVERWRITE_2M = 0x600000000ULL;
  constexpr uint64_t PROBE_OFF       = 0x37000ULL;
  constexpr uint64_t VA_SPARSE_SUB2M = VA_HI_PD4 + NV_PAGE_2M;
  constexpr uint64_t VA_SPARSE_2M    = VA_SPARSE_SUB2M + NV_PAGE_2M;

  /* Exact bit-level VER3 PDE/PTE encoding verification (ref/gh100/dev_mmu.h) */
  assert(nv_mmu_encode_pde_ver(NV_MMU_VER3, PA_2M, 0) == (PA_2M | 0x12ULL));
  assert(nv_mmu_encode_pde_ver(NV_MMU_VER3, PA_2M, 1) == (PA_2M | 0x0CULL));
  assert(nv_mmu_encode_pte_ver(NV_MMU_VER3, PA_2M, NV_MEM_TARGET_VRAM,
                               MMU_KIND_GENERIC_VRAM, 0, 0) == (PA_2M | 0x681ULL));
  assert(nv_mmu_encode_pte_ver(NV_MMU_VER3, PA_4K_SYSMEM, NV_MEM_TARGET_SYSMEM,
                               0U, 1, 1) == (PA_4K_SYSMEM | 0xBDULL));
  assert(nv_mmu_encode_pte_ver(NV_MMU_VER3, PA_4K_SYSMEM, NV_MEM_TARGET_SYSMEM_CACHED,
                               0U, 1, 1) == (PA_4K_SYSMEM | 0xBDULL));

  int start_frames = host_live_frames;
  host_tlb_flushes = 0;

  struct nv_vmm vmm;
  assert(nv_mmu_create_vmm_ver(&vmm, 0, 1, 0, 1, NV_MMU_VER3, 0, 0) == 0);
  assert(vmm.mmu_ver == NV_MMU_VER3);
  assert(vmm.pdb_phys != 0);

  /* 2 MiB VRAM page at VA bit 56 (PD4[1]) with KIND=6 */
  assert(nv_mmu_map_range(&vmm, VA_HI_PD4, NV_PAGE_2M, NV_PAGE_2M,
                          NV_MEM_TARGET_VRAM, PA_2M, 0, 0,
                          MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
  uint64_t pte2m = walk_pte_ver3(&vmm, VA_HI_PD4, NV_PAGE_2M);
  assert((pte2m & NV_MMU_PTE_VALID) != 0);
  assert((pte2m & NV_MMU_VER3_ADDR_MASK) == PA_2M);
  assert(((pte2m >> NV_MMU_VER3_PTE_KIND_SHIFT) & NV_MMU_VER3_PTE_KIND_MASK) ==
         MMU_KIND_GENERIC_VRAM);
  assert(((pte2m >> NV_MMU_VER3_PTE_PCF_SHIFT) & MMU_VER3_PTE_PCF_MASK) ==
         NV_MMU_VER3_PTE_PCF_ACD);

  uint64_t lpte = 0, lpa = 0;
  uint32_t lpg = 0;
  int lsys = -1;
  assert(nv_mmu_lookup_pte(&vmm, VA_HI_PD4 + PROBE_OFF, &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpte == pte2m && lpa == PA_2M + PROBE_OFF && lpg == NV_PAGE_2M && lsys == 0);

  /* 64 KiB RO VRAM + 4 KiB privileged coherent sysmem in PD3[256] dual-PDE */
  assert(nv_mmu_map_range(&vmm, VA_HI_PD3, DUAL_64K_SPAN, NV_PAGE_64K,
                          NV_MEM_TARGET_VRAM, PA_64K_BASE, 0, 0,
                          MMU_KIND_GENERIC_VRAM, 1, 0) == 0);
  uint64_t pte64 = walk_pte_ver3(&vmm, VA_HI_PD3 + NV_PAGE_64K, NV_PAGE_64K);
  assert((pte64 & NV_MMU_PTE_VALID) != 0);
  assert((pte64 & NV_MMU_VER3_ADDR_MASK) == PA_64K_BASE + NV_PAGE_64K);
  assert(((pte64 >> NV_MMU_VER3_PTE_PCF_SHIFT) & MMU_VER3_PTE_PCF_MASK) ==
         (NV_MMU_VER3_PTE_PCF_ACD | NV_MMU_VER3_PTE_PCF_RO));
  assert(((pte64 >> NV_MMU_VER3_PTE_KIND_SHIFT) & NV_MMU_VER3_PTE_KIND_MASK) ==
         MMU_KIND_GENERIC_VRAM);

  assert(nv_mmu_map_range(&vmm, VA_HI_PD3 + DUAL_64K_SPAN, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_SYSMEM, PA_4K_SYSMEM, 0, 0, 0, 0, 1) == 0);
  uint64_t pte4 = walk_pte_ver3(&vmm, VA_HI_PD3 + DUAL_64K_SPAN, NV_PAGE_4K);
  assert((pte4 & NV_MMU_PTE_VALID) != 0);
  assert((pte4 & MMU_PTE_APERTURE_MASK) == NV_MMU_PTE_SYS_COH);
  assert((pte4 & NV_MMU_VER3_ADDR_MASK) == PA_4K_SYSMEM);
  assert(((pte4 >> NV_MMU_VER3_PTE_PCF_SHIFT) & MMU_VER3_PTE_PCF_MASK) ==
         (NV_MMU_VER3_PTE_PCF_ACD | NV_MMU_VER3_PTE_PCF_PRIV | NV_MMU_VER3_PTE_PCF_UNCACHED));

  assert(nv_mmu_lookup_pte(&vmm, VA_HI_PD3 + DUAL_64K_SPAN, &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpa == PA_4K_SYSMEM && lpg == NV_PAGE_4K && lsys == 1);

  /* Overwrite mixed 4K (SPT) + 64K (LPT) slot with 2M leaf -> frees both tables */
  assert(nv_mmu_map_range(&vmm, VA_OVERWRITE_2M, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_VRAM, PA_64K_BASE, 0, 0, 0, 0, 0) == 0);
  assert(nv_mmu_map_range(&vmm, VA_OVERWRITE_2M + NV_PAGE_64K, NV_PAGE_64K, NV_PAGE_64K,
                          NV_MEM_TARGET_VRAM, PA_64K_BASE + NV_PAGE_64K, 0, 0, 0, 0, 0) == 0);
  int frames_with_subtables = host_live_frames;
  assert(nv_mmu_map_range(&vmm, VA_OVERWRITE_2M, NV_PAGE_2M, NV_PAGE_2M,
                          NV_MEM_TARGET_VRAM, PA_OVERWRITE_2M, 0, 0,
                          MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
  assert(host_live_frames == frames_with_subtables - 2);
  /* 2M leaf replacement flushes GPU TLB once before freeing replaced child tables. */
  assert(host_tlb_flushes == 1);
  assert(nv_mmu_lookup_pte(&vmm, VA_OVERWRITE_2M + PROBE_OFF, &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpg == NV_PAGE_2M && lpa == PA_OVERWRITE_2M + PROBE_OFF && lsys == 0);

  /* Sparse VER3: sub-2M SPT sparse + 2M PD0 sparse */
  assert(nv_mmu_map_sparse(&vmm, VA_SPARSE_SUB2M, DUAL_64K_SPAN) == 0);
  assert(walk_pte_ver3(&vmm, VA_SPARSE_SUB2M, NV_PAGE_4K) == NV_MMU_VER3_PTE_PCF_SPARSE);
  assert(nv_mmu_map_sparse(&vmm, VA_SPARSE_2M, NV_PAGE_2M) == 0);
  assert(walk_pte_ver3(&vmm, VA_SPARSE_2M, NV_PAGE_2M) == NV_MMU_VER3_PDE_PCF_SPARSE);

  /* Unmap both 4K and 2M sparse entries */
  assert(nv_mmu_unmap_range(&vmm, VA_HI_PD3 + DUAL_64K_SPAN, NV_PAGE_4K) == 0);
  assert(walk_pte_ver3(&vmm, VA_HI_PD3 + DUAL_64K_SPAN, NV_PAGE_4K) == 0);
  assert(nv_mmu_unmap_range(&vmm, VA_SPARSE_2M, NV_PAGE_2M) == 0);
  assert(walk_pte_ver3(&vmm, VA_SPARSE_2M, NV_PAGE_2M) == 0);

  nv_mmu_flush_tlb(&vmm);
  assert(host_tlb_flushes == 2);

  nv_mmu_destroy_vmm(&vmm);
  assert(host_live_frames == start_frames);
  printf("[PASS] test_mmu_6level_ver3\n");
}

/*
 * ---- Test 2c: VER3 Mixed-Aperture (VRAM PD4 + Sysmem PD3..SPT) ----------
 * Verifies the Blackwell GB202 production VMM layout where root PD4 resides in
 * VRAM (so SET_PAGE_DIRECTORY uses APERTURE_VIDMEM) while child tables live in
 * coherent sysmem, and confirms pd4_cache avoids redundant VRAM PD4 reads.
 */
struct mixed_pt_ctx {
  int vram_allocs;
  int vram_frees;
  int vram_reads;
  int vram_writes;
  int sys_allocs;
  int sys_frees;
  int tlb_flushes;
  int last_flush_sysmem;
};

static uint64_t mixed_alloc_pt(void *ctx, int *is_sysmem) {
  struct mixed_pt_ctx *m = (struct mixed_pt_ctx *)ctx;
  uint64_t p = nv_host_frame_alloc_zeroed();
  if (!p) return 0;
  if (is_sysmem && *is_sysmem == 0)
    m->vram_allocs++;
  else
    m->sys_allocs++;
  return p;
}

static void mixed_free_pt(void *ctx, uint64_t phys, int is_sysmem) {
  struct mixed_pt_ctx *m = (struct mixed_pt_ctx *)ctx;
  if (!phys) return;
  if (is_sysmem == 0)
    m->vram_frees++;
  else
    m->sys_frees++;
  nv_host_frame_free(phys);
}

static void mixed_write64(void *ctx, uint64_t pt_phys, int is_sysmem,
                          uint32_t off, uint64_t val) {
  struct mixed_pt_ctx *m = (struct mixed_pt_ctx *)ctx;
  if (is_sysmem == 0)
    m->vram_writes++;
  *(uint64_t *)((uint8_t *)nv_host_phys_to_virt(pt_phys) + off) = val;
}

static uint64_t mixed_read64(void *ctx, uint64_t pt_phys, int is_sysmem,
                             uint32_t off) {
  struct mixed_pt_ctx *m = (struct mixed_pt_ctx *)ctx;
  if (is_sysmem == 0)
    m->vram_reads++;
  return *(uint64_t *)((uint8_t *)nv_host_phys_to_virt(pt_phys) + off);
}

static void mixed_zero_pt(void *ctx, uint64_t pt_phys, int is_sysmem) {
  (void)ctx;
  (void)is_sysmem;
  memset(nv_host_phys_to_virt(pt_phys), 0, NV_PAGE_4K);
}

static void mixed_flush_tlb(void *ctx, uint64_t pdb_phys, int is_sysmem,
                            int is_bar) {
  struct mixed_pt_ctx *m = (struct mixed_pt_ctx *)ctx;
  (void)pdb_phys;
  (void)is_bar;
  m->tlb_flushes++;
  m->last_flush_sysmem = is_sysmem;
}

static void test_mmu_ver3_mixed_vram_pd4(void) {
  constexpr uint64_t VA_GPFIFO  = 0x20000000ULL;
  constexpr uint64_t VA_SEM     = 0x30000000ULL;
  constexpr uint64_t VA_HI_PD4  = (1ULL << MMU_PD4_SHIFT) + 0x40000000ULL;
  constexpr uint64_t PA_GPFIFO  = 0x204D50000ULL;
  constexpr uint64_t PA_SEM     = 0x204D60000ULL;
  constexpr uint64_t PA_VRAM_2M = 0x700000000ULL;
  constexpr uint32_t MAP_PAGES  = 6U;

  int start_frames = host_live_frames;
  struct mixed_pt_ctx m = {0};
  m.last_flush_sysmem = -1;
  struct nv_vmm_pt_ops ops = {
    .alloc_pt = mixed_alloc_pt,
    .free_pt = mixed_free_pt,
    .write64 = mixed_write64,
    .read64 = mixed_read64,
    .zero_pt = mixed_zero_pt,
    .flush_tlb = mixed_flush_tlb,
  };

  struct nv_vmm vmm;
  assert(nv_mmu_create_vmm_ver(&vmm, 0, 0 /* VRAM PD4 */, 0, 1 /* sysmem PTs */,
                               NV_MMU_VER3, &ops, &m) == 0);
  assert(vmm.pdb_sysmem == 0);
  assert(vmm.sysmem_pts == 1);
  assert(vmm.pd4_cache_en == 1);
  assert(m.vram_allocs == 1 && m.sys_allocs == 0);

  /* Map 6 x 4 KiB pages at GPFIFO VA + 1 x 4 KiB page at SEM VA (all PD4[0]) */
  assert(nv_mmu_map_range(&vmm, VA_GPFIFO, (uint64_t)MAP_PAGES * NV_PAGE_4K,
                          NV_PAGE_4K, NV_MEM_TARGET_SYSMEM, PA_GPFIFO,
                          0, 0, 0, 0, 0) == 0);
  assert(nv_mmu_map_range(&vmm, VA_SEM, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_SYSMEM, PA_SEM,
                          0, 0, 0, 0, 0) == 0);
  /* PD4[0] should have been read once + written once; subsequent walks use pd4_cache */
  assert(m.vram_writes == 1 && m.vram_reads == 1);

  /* Map a 2 MiB VRAM page under PD4[1] */
  assert(nv_mmu_map_range(&vmm, VA_HI_PD4, NV_PAGE_2M, NV_PAGE_2M,
                          NV_MEM_TARGET_VRAM, PA_VRAM_2M,
                          0, 0, MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
  assert(m.vram_writes == 2 && m.vram_reads == 2);

  /* Repeated lookups & unmaps must hit pd4_cache with zero additional VRAM reads */
  uint64_t lpte = 0, lpa = 0;
  uint32_t lpg = 0;
  int lsys = -1;
  assert(nv_mmu_lookup_pte(&vmm, VA_GPFIFO + 2ULL * NV_PAGE_4K,
                           &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpa == PA_GPFIFO + 2ULL * NV_PAGE_4K && lpg == NV_PAGE_4K && lsys == 1);
  assert(nv_mmu_lookup_pte(&vmm, VA_SEM, &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpa == PA_SEM && lpg == NV_PAGE_4K && lsys == 1);
  assert(nv_mmu_lookup_pte(&vmm, VA_HI_PD4, &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpa == PA_VRAM_2M && lpg == NV_PAGE_2M && lsys == 0);
  assert(nv_mmu_unmap_range(&vmm, VA_GPFIFO, (uint64_t)MAP_PAGES * NV_PAGE_4K) == 0);
  assert(m.vram_reads == 2 && m.vram_writes == 2);

  /* Verify TLB flush uses APERTURE_VIDMEM (is_sysmem == 0) */
  nv_mmu_flush_tlb(&vmm);
  assert(m.tlb_flushes == 1 && m.last_flush_sysmem == 0);

  /* Teardown must free VRAM PD4 via vram_frees and all child tables via sys_frees */
  nv_mmu_destroy_vmm(&vmm);
  assert(m.vram_allocs == 1 && m.vram_frees == 1);
  assert(m.sys_allocs > 0 && m.sys_frees == m.sys_allocs);
  assert(host_live_frames == start_frames);
  printf("[PASS] test_mmu_ver3_mixed_vram_pd4\n");
}

/*
 * ---- Test 2d: VER3 ReBAR BAR1 (32 GiB Top-Down 2M + 4K Over Sparse) ------
 * Exercises the exact Blackwell 32 GiB ReBAR BAR1 MMU geometry (is_bar=1,
 * all-VRAM page tables): mapping/unmapping/reusing a 128 MiB BO at the top of
 * 32 GiB BAR1 (0x7F7E00000, PD1[63]) with 2 MiB leaf PTEs allocates zero SPTs,
 * and mapping a 4 KiB page over a 2 MiB sparse PD0 slot clears word0 so SPT
 * translation takes effect cleanly.
 */
static void test_mmu_ver3_rebar_bar1(void) {
  constexpr uint64_t BAR1_TOP_128M_VA   = 0x7F7E00000ULL; /* 32 GiB - 130 MiB */
  constexpr uint64_t BAR1_BO_SIZE_128M  = 128ULL << 20;
  constexpr uint64_t BAR1_PA_BO1        = 0x400000000ULL;
  constexpr uint64_t BAR1_PA_BO2        = 0x500000000ULL;
  constexpr uint64_t BAR1_PROBE_OFF     = 0x03A13000ULL;
  constexpr uint64_t BAR1_SPARSE_VA     = 0x40000000ULL;
  constexpr uint64_t BAR1_SPARSE_PA_4K  = 0x12345000ULL;
  constexpr int      BAR1_VER3_DIR_PTS  = 5; /* PD4 + PD3 + PD2 + PD1 + PD0 */

  int start_frames = host_live_frames;
  struct mixed_pt_ctx m = {0};
  struct nv_vmm_pt_ops ops = {
    .alloc_pt = mixed_alloc_pt,
    .free_pt = mixed_free_pt,
    .write64 = mixed_write64,
    .read64 = mixed_read64,
    .zero_pt = mixed_zero_pt,
    .flush_tlb = mixed_flush_tlb,
  };

  struct nv_vmm bar1;
  assert(nv_mmu_create_vmm_ver(&bar1, 0, 0, 1 /* is_bar */, 0 /* VRAM PTs */,
                               NV_MMU_VER3, &ops, &m) == 0);

  /* Map 128 MiB with 2 MiB leaf PTEs near top of 32 GiB BAR1 (zero SPTs). */
  assert(nv_mmu_map_range(&bar1, BAR1_TOP_128M_VA, BAR1_BO_SIZE_128M, NV_PAGE_2M,
                          NV_MEM_TARGET_VRAM, BAR1_PA_BO1, 0, 0,
                          MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
  assert(m.vram_allocs == BAR1_VER3_DIR_PTS && m.sys_allocs == 0);

  uint64_t lpte = 0, lpa = 0;
  uint32_t lpg = 0;
  int lsys = -1;
  assert(nv_mmu_lookup_pte(&bar1, BAR1_TOP_128M_VA + BAR1_PROBE_OFF,
                           &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpg == (uint32_t)NV_PAGE_2M && lsys == 0);
  assert(lpa == BAR1_PA_BO1 + BAR1_PROBE_OFF);
  assert(nv_mmu_lookup_pte(&bar1, BAR1_TOP_128M_VA + BAR1_BO_SIZE_128M - NV_PAGE_4K,
                           &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpa == BAR1_PA_BO1 + BAR1_BO_SIZE_128M - NV_PAGE_4K);

  /* Unmap and remap with a second 128 MiB BO: reuses existing PD0 with 0 allocs. */
  assert(nv_mmu_unmap_range(&bar1, BAR1_TOP_128M_VA, BAR1_BO_SIZE_128M) == 0);
  assert(nv_mmu_lookup_pte(&bar1, BAR1_TOP_128M_VA + BAR1_PROBE_OFF,
                           &lpte, &lpa, &lpg, &lsys) == -ENOENT);
  assert(nv_mmu_map_range(&bar1, BAR1_TOP_128M_VA, BAR1_BO_SIZE_128M, NV_PAGE_2M,
                          NV_MEM_TARGET_VRAM, BAR1_PA_BO2, 0, 0,
                          MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
  assert(m.vram_allocs == BAR1_VER3_DIR_PTS);
  assert(nv_mmu_lookup_pte(&bar1, BAR1_TOP_128M_VA + BAR1_PROBE_OFF,
                           &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpa == BAR1_PA_BO2 + BAR1_PROBE_OFF);

  /* Mapping 4 KiB over a 2 MiB sparse PD0 clears word0 so SPT resolves cleanly. */
  assert(nv_mmu_map_sparse(&bar1, BAR1_SPARSE_VA, NV_PAGE_2M) == 0);
  assert(nv_mmu_map_range(&bar1, BAR1_SPARSE_VA + NV_PAGE_4K, NV_PAGE_4K,
                          NV_PAGE_4K, NV_MEM_TARGET_VRAM, BAR1_SPARSE_PA_4K,
                          0, 0, MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
  assert(nv_mmu_lookup_pte(&bar1, BAR1_SPARSE_VA + NV_PAGE_4K,
                           &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpg == (uint32_t)NV_PAGE_4K && lpa == BAR1_SPARSE_PA_4K && lsys == 0);

  nv_mmu_destroy_vmm(&bar1);
  assert(m.vram_frees == m.vram_allocs);
  assert(host_live_frames == start_frames);
  printf("[PASS] test_mmu_ver3_rebar_bar1\n");
}

/*
 * ---- Test 3: Semaphores, Syncobj, Timeline, Transfer & Sync-File --------
 * Covers the full DRM syncobj/timeline state machine:
 *   - 64-bit semaphore slot allocation & NV_SYNC_SEM_GPU_VA stride layout.
 *   - Created-signaled binary syncobj, WAIT_FOR_SUBMIT timeout on empty binary,
 *     and HW fence attach -> -ETIME -> GPU write + MSI IRQ -> signaled wait.
 *   - Timeline point attachment, default vs LAST_SUBMITTED query semantics,
 *     binary-to-timeline transfer advancing an intermediate point (3), and HW
 *     semaphore advance retiring the higher point (5).
 *   - Timeline point export to sync_file fd, import into a separate binary
 *     syncobj, and reset back to unsubmitted state.
 */
static void test_sync_and_syncobj(void) {
  constexpr uint64_t SEM_SLOT_STRIDE_BYTES = sizeof(uint64_t);
  constexpr uint64_t BIN_SEM_TARGET        = 42ULL;
  constexpr uint64_t TL_POINT_XFER         = 3ULL;
  constexpr uint64_t TL_POINT_HW           = 5ULL;
  constexpr uint64_t TL_SEM_TARGET         = 100ULL;

  assert(nv_sync_init() == 0);

  uint64_t sem_va = 0;
  uint32_t sem_slot = 0;
  assert(nv_sync_alloc_sem_slot(&sem_va, &sem_slot) == 0);
  assert(sem_slot > 0);
  assert(sem_va == NV_SYNC_SEM_GPU_VA + (uint64_t)sem_slot * SEM_SLOT_STRIDE_BYTES);
  assert(nv_sync_read_sem(sem_slot) == 0);

  struct nv_syncobj_table *tbl = nv_syncobj_table_create();
  assert(tbl != 0);

  uint32_t h_sig = 0, h_bin = 0, h_tl = 0, h_xfer = 0;
  assert(nv_sync_ioctl_create(tbl, NV_DRM_SYNCOBJ_CREATE_SIGNALED, &h_sig) == 0);
  assert(nv_sync_ioctl_create(tbl, 0, &h_bin) == 0);
  assert(nv_sync_ioctl_create(tbl, 0, &h_tl) == 0);
  assert(nv_sync_ioctl_create(tbl, 0, &h_xfer) == 0);

  /* Created-signaled waits cleanly immediately */
  assert(nv_sync_ioctl_wait(0, tbl, &h_sig, 0, 1, 0, 0, 0, 0) == 0);

  /* Unsignaled empty binary with WAIT_FOR_SUBMIT -> -ETIME at timeout=0 */
  assert(nv_sync_ioctl_wait(0, tbl, &h_bin, 0, 1, 0,
                            NV_DRM_SYNCOBJ_WAIT_FOR_SUBMIT, 0, 0) == -ETIME);

  /* Attach HW 64-bit fence at target=42 */
  assert(nv_sync_attach_fence(tbl, h_bin, 0, sem_slot, BIN_SEM_TARGET) == 0);
  assert(nv_sync_ioctl_wait(0, tbl, &h_bin, 0, 1, 0, 0, 0, 0) == -ETIME);

  /* Simulate GPU releasing 64-bit semaphore = 42 + MSI IRQ */
  nv_sync_write_sem(sem_slot, BIN_SEM_TARGET);
  nv_sync_on_msi_irq();
  assert(nv_sync_ioctl_wait(0, tbl, &h_bin, 0, 1, 0, 0, 0, 0) == 0);

  /* Timeline attach + query + signal + transfer */
  assert(nv_sync_attach_fence(tbl, h_tl, TL_POINT_HW, sem_slot, TL_SEM_TARGET) == 0);
  uint64_t qpt = 0;
  assert(nv_sync_ioctl_query(tbl, &h_tl, &qpt, 1, 0) == 0);
  assert(qpt == 0);
  assert(nv_sync_ioctl_query(tbl, &h_tl, &qpt, 1,
                             NV_DRM_SYNCOBJ_QUERY_LAST_SUBMITTED) == 0);
  assert(qpt == TL_POINT_HW);

  /* Transfer binary signaled fence -> timeline point 3 */
  assert(nv_sync_ioctl_transfer(tbl, h_bin, 0, h_tl, TL_POINT_XFER, 0) == 0);
  assert(nv_sync_ioctl_query(tbl, &h_tl, &qpt, 1, 0) == 0);
  assert(qpt == TL_POINT_XFER);

  /* Advance HW sem to 100 -> timeline reaches point 5 */
  nv_sync_write_sem(sem_slot, TL_SEM_TARGET);
  assert(nv_sync_ioctl_query(tbl, &h_tl, &qpt, 1, 0) == 0);
  assert(qpt == TL_POINT_HW);

  /* Export sync_file & import into h_xfer */
  int sfd = -1;
  assert(nv_sync_ioctl_handle_to_fd(0, tbl, h_tl,
                                    NV_DRM_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE,
                                    TL_POINT_HW, &sfd) == 0);
  assert(sfd >= 0);
  assert(nv_sync_ioctl_fd_to_handle(0, tbl, sfd,
                                    NV_DRM_SYNCOBJ_FD_TO_HANDLE_IMPORT_SYNC_FILE,
                                    0, &h_xfer) == 0);
  assert(nv_sync_ioctl_wait(0, tbl, &h_xfer, 0, 1, 0, 0, 0, 0) == 0);
  nv_sync_fd_release(0, 0); /* no-op safety */

  /* Reset */
  assert(nv_sync_ioctl_reset(tbl, &h_bin, 1) == 0);
  assert(nv_sync_ioctl_wait(0, tbl, &h_bin, 0, 1, 0,
                            NV_DRM_SYNCOBJ_WAIT_FOR_SUBMIT, 0, 0) == -ETIME);

  nv_sync_free_sem_slot(sem_slot);

  /* Batched wait resolution & shared-fence attach with direct sem_slot ref transfer. */
  {
    constexpr uint32_t BATCH_INVALID_HANDLE = 999U;
    constexpr uint64_t BATCH_TL_PT          = 7ULL;
    uint32_t hb = 0, ht = 0, hemp = 0;
    assert(nv_sync_ioctl_create(tbl, 0, &hb) == 0);
    assert(nv_sync_ioctl_create(tbl, 0, &ht) == 0);
    assert(nv_sync_ioctl_create(tbl, 0, &hemp) == 0);

    /* Error path with transfer_ref=1 must still release the sem_slot (no leak). */
    uint64_t err_va = 0, err_tgt = 0;
    uint32_t err_slot = 0;
    assert(nv_sync_alloc_sem_seq(&err_va, &err_slot, &err_tgt) == 0);
    uint32_t bad_hs[2] = {hb, BATCH_INVALID_HANDLE};
    uint64_t bad_pts[2] = {0ULL, 0ULL};
    assert(nv_sync_attach_fences_batch(tbl, bad_hs, bad_pts, 2U,
                                       err_slot, err_tgt, 1) == -ENOENT);

    uint64_t bva = 0, btgt = 0;
    uint32_t bslot = 0;
    assert(nv_sync_alloc_sem_seq(&bva, &bslot, &btgt) == 0);
    assert(bslot == err_slot); /* proves err_slot was reclaimed cleanly */

    uint32_t out_hs[2] = {hb, ht};
    uint64_t out_pts[2] = {0ULL, BATCH_TL_PT};
    assert(nv_sync_attach_fences_batch(tbl, out_hs, out_pts, 2U,
                                       bslot, btgt, 1) == 0);

    /* Mix of already-signaled (h_sig) + pending binary (hb) + pending timeline (ht).
     * Duplicate waits on the same HW semaphore VA coalesce into one ACQ entry. */
    uint32_t w_hs[3] = {h_sig, hb, ht};
    uint64_t w_pts[3] = {0ULL, 0ULL, BATCH_TL_PT};
    uint64_t out_vas[3] = {0};
    uint64_t out_vals[3] = {0};
    uint32_t out_cnt = 0;
    int all_hw = 0;
    assert(nv_sync_get_wait_sems_batch(tbl, w_hs, w_pts, 3U,
                                       out_vas, out_vals, 3U,
                                       &out_cnt, &all_hw) == 0);
    assert(all_hw == 1 && out_cnt == 1U);
    assert(out_vas[0] == bva && out_vals[0] == btgt);

    /* Unsubmitted binary in batch forces SW fallback (all_hw == 0). */
    uint32_t w_sw_hs[2] = {hb, hemp};
    uint64_t w_sw_pts[2] = {0ULL, 0ULL};
    assert(nv_sync_get_wait_sems_batch(tbl, w_sw_hs, w_sw_pts, 2U,
                                       out_vas, out_vals, 3U,
                                       &out_cnt, &all_hw) == 0);
    assert(all_hw == 0 && out_cnt == 0U);

    /* Signal GPU sem -> both outputs resolve as already-signaled and release bslot. */
    nv_sync_write_sem(bslot, btgt);
    assert(nv_sync_ioctl_wait(0, tbl, &hb, 0, 1, 0, 0, 0, 0) == 0);
    uint64_t qpt2 = 0;
    assert(nv_sync_ioctl_query(tbl, &ht, &qpt2, 1, 0) == 0);
    assert(qpt2 == BATCH_TL_PT);

    uint64_t bva2 = 0, btgt2 = 0;
    uint32_t bslot2 = 0;
    assert(nv_sync_alloc_sem_seq(&bva2, &bslot2, &btgt2) == 0);
    assert(bslot2 == bslot && btgt2 > btgt);
    nv_sync_free_sem_slot(bslot2);
  }

  /* Multi-queue out-of-order timeline chain ordering (dma_fence_chain semantics):
   *   1. Earlier unsignaled point (10) MUST block waiting/transfer/export/HW-batch
   *      on later already-signaled point (11).
   *   2. SW timeline signal (21) above pending HW point (20) MUST NOT overwrite
   *      max_signaled_pt or discard point 20's in-flight HW fence.
   *   3. Multiple concurrent unsignaled points (30 on slot A, 31 on slot B) MUST
   *      all appear in batched HW waits, respect max_out SW fallback, and snapshot
   *      as a chained multi-fence binary syncobj on TRANSFER. */
  {
    uint32_t h_mq = 0, h_b1 = 0, h_b2 = 0;
    assert(nv_sync_ioctl_create(tbl, 0, &h_mq) == 0);
    assert(nv_sync_ioctl_create(tbl, 0, &h_b1) == 0);
    assert(nv_sync_ioctl_create(tbl, 0, &h_b2) == 0);

    uint64_t va_a = 0, tgt_a = 0, va_b = 0, tgt_b = 0;
    uint32_t sl_a = 0, sl_b = 0;
    assert(nv_sync_alloc_sem_seq(&va_a, &sl_a, &tgt_a) == 0);
    assert(nv_sync_alloc_sem_seq(&va_b, &sl_b, &tgt_b) == 0);
    assert(sl_a != sl_b);

    uint64_t pt10 = 10ULL, pt11 = 11ULL;
    assert(nv_sync_attach_fences_batch(tbl, &h_mq, &pt10, 1U, sl_a, tgt_a, 1) == 0);
    assert(nv_sync_attach_fences_batch(tbl, &h_mq, &pt11, 1U, sl_b, tgt_b, 1) == 0);

    /* Q2 (pt=11) finishes before Q1 (pt=10). */
    nv_sync_write_sem(sl_b, tgt_b);

    uint64_t q = 99ULL;
    assert(nv_sync_ioctl_query(tbl, &h_mq, &q, 1, 0) == 0);
    assert(q == 0ULL);
    assert(nv_sync_ioctl_wait(0, tbl, &h_mq, &pt11, 1, 0, 0, 1, 0) == -ETIME);
    assert(nv_sync_ioctl_wait(0, tbl, &h_mq, &pt11, 1, 0,
                              NV_DRM_SYNCOBJ_WAIT_AVAILABLE, 1, 0) == 0);

    uint64_t ovas[4] = {0}, ovals[4] = {0};
    uint32_t ocnt = 0;
    int all_hw = 0;
    assert(nv_sync_get_wait_sems_batch(tbl, &h_mq, &pt11, 1U,
                                       ovas, ovals, 4U, &ocnt, &all_hw) == 0);
    assert(all_hw == 1 && ocnt == 1U && ovas[0] == va_a && ovals[0] == tgt_a);

    assert(nv_sync_ioctl_transfer(tbl, h_mq, pt11, h_b1, 0, 0) == 0);
    assert(nv_sync_ioctl_wait(0, tbl, &h_b1, 0, 1, 0, 0, 0, 0) == -ETIME);

    int mq_sfd = -1;
    assert(nv_sync_ioctl_handle_to_fd(0, tbl, h_mq,
                                      NV_DRM_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE,
                                      pt11, &mq_sfd) == 0);
    int pr = 0, pw = 0, pe = 0;
    nv_sync_host_poll_fd(mq_sfd, &pr, &pw, &pe);
    assert(pr == 0);

    /* Now Q1 (pt=10) completes -> pt=11, h_b1, and mq_sfd all become signaled. */
    nv_sync_write_sem(sl_a, tgt_a);
    assert(nv_sync_ioctl_query(tbl, &h_mq, &q, 1, 0) == 0);
    assert(q == pt11);
    assert(nv_sync_ioctl_wait(0, tbl, &h_mq, &pt11, 1, 0, 0, 1, 0) == 0);
    assert(nv_sync_ioctl_wait(0, tbl, &h_b1, 0, 1, 0, 0, 0, 0) == 0);
    nv_sync_host_poll_fd(mq_sfd, &pr, &pw, &pe);
    assert(pr == 1);
    nv_sync_host_close_fd(mq_sfd);

    /* SW timeline signal (21) while HW pt=20 is still pending. */
    uint64_t va_c = 0, tgt_c = 0;
    uint32_t sl_c = 0;
    uint64_t pt20 = 20ULL, pt21 = 21ULL;
    assert(nv_sync_alloc_sem_seq(&va_c, &sl_c, &tgt_c) == 0);
    assert(nv_sync_attach_fences_batch(tbl, &h_mq, &pt20, 1U, sl_c, tgt_c, 1) == 0);
    assert(nv_sync_ioctl_signal(tbl, &h_mq, &pt21, 1) == 0);
    assert(nv_sync_ioctl_query(tbl, &h_mq, &q, 1, 0) == 0);
    assert(q == pt11);
    assert(nv_sync_ioctl_wait(0, tbl, &h_mq, &pt21, 1, 0, 0, 1, 0) == -ETIME);
    assert(nv_sync_get_wait_sems_batch(tbl, &h_mq, &pt21, 1U,
                                       ovas, ovals, 4U, &ocnt, &all_hw) == 0);
    assert(all_hw == 1 && ocnt == 1U && ovas[0] == va_c && ovals[0] == tgt_c);
    nv_sync_write_sem(sl_c, tgt_c);
    assert(nv_sync_ioctl_query(tbl, &h_mq, &q, 1, 0) == 0);
    assert(q == pt21);

    /* Two concurrent unsignaled queues (pt=30 on sl_d, pt=31 on sl_e). */
    uint64_t va_d = 0, tgt_d = 0, va_e = 0, tgt_e = 0;
    uint32_t sl_d = 0, sl_e = 0;
    uint64_t pt30 = 30ULL, pt31 = 31ULL;
    assert(nv_sync_alloc_sem_seq(&va_d, &sl_d, &tgt_d) == 0);
    assert(nv_sync_alloc_sem_seq(&va_e, &sl_e, &tgt_e) == 0);
    assert(nv_sync_attach_fences_batch(tbl, &h_mq, &pt30, 1U, sl_d, tgt_d, 1) == 0);
    assert(nv_sync_attach_fences_batch(tbl, &h_mq, &pt31, 1U, sl_e, tgt_e, 1) == 0);

    assert(nv_sync_get_wait_sems_batch(tbl, &h_mq, &pt31, 1U,
                                       ovas, ovals, 4U, &ocnt, &all_hw) == 0);
    assert(all_hw == 1 && ocnt == 2U);
    assert((ovas[0] == va_d && ovals[0] == tgt_d && ovas[1] == va_e && ovals[1] == tgt_e) ||
           (ovas[0] == va_e && ovals[0] == tgt_e && ovas[1] == va_d && ovals[1] == tgt_d));

    /* Tight max_out=1 must safely fall back to SW wait without overflowing. */
    assert(nv_sync_get_wait_sems_batch(tbl, &h_mq, &pt31, 1U,
                                       ovas, ovals, 1U, &ocnt, &all_hw) == 0);
    assert(all_hw == 0 && ocnt == 0U);

    /* Transfer multi-queue timeline point -> chained binary syncobj h_b2. */
    assert(nv_sync_ioctl_transfer(tbl, h_mq, pt31, h_b2, 0, 0) == 0);
    assert(nv_sync_get_wait_sems_batch(tbl, &h_b2, 0, 1U,
                                       ovas, ovals, 4U, &ocnt, &all_hw) == 0);
    assert(all_hw == 1 && ocnt == 2U);
    nv_sync_write_sem(sl_d, tgt_d);
    assert(nv_sync_ioctl_wait(0, tbl, &h_b2, 0, 1, 0, 0, 0, 0) == -ETIME);
    nv_sync_write_sem(sl_e, tgt_e);
    assert(nv_sync_ioctl_wait(0, tbl, &h_b2, 0, 1, 0, 0, 0, 0) == 0);
    assert(nv_sync_ioctl_query(tbl, &h_mq, &q, 1, 0) == 0);
    assert(q == pt31);
  }

  nv_syncobj_table_destroy(tbl);
  printf("[PASS] test_sync_and_syncobj\n");
}

struct batch_pt_ctx {
  int single_writes;
  int batch_calls;
  int batch_ptes;
  int allocs;
  int frees;
};

static uint64_t batch_alloc_pt(void *ctx, int *is_sysmem) {
  struct batch_pt_ctx *b = (struct batch_pt_ctx *)ctx;
  uint64_t p = nv_host_frame_alloc_zeroed();
  if (p) b->allocs++;
  if (is_sysmem) *is_sysmem = 0;
  return p;
}

static void batch_free_pt(void *ctx, uint64_t phys, int is_sysmem) {
  struct batch_pt_ctx *b = (struct batch_pt_ctx *)ctx;
  (void)is_sysmem;
  if (phys) {
    b->frees++;
    nv_host_frame_free(phys);
  }
}

static void batch_write64(void *ctx, uint64_t pt_phys, int is_sysmem,
                          uint32_t off, uint64_t val) {
  struct batch_pt_ctx *b = (struct batch_pt_ctx *)ctx;
  (void)is_sysmem;
  b->single_writes++;
  *(uint64_t *)((uint8_t *)nv_host_phys_to_virt(pt_phys) + off) = val;
}

static void batch_write64_batch(void *ctx, uint64_t pt_phys, int is_sysmem,
                                uint32_t off, const uint64_t *vals,
                                uint32_t count) {
  struct batch_pt_ctx *b = (struct batch_pt_ctx *)ctx;
  (void)is_sysmem;
  assert(count > 0 && (off + count * sizeof(uint64_t)) <= NV_PAGE_4K);
  b->batch_calls++;
  b->batch_ptes += (int)count;
  uint64_t *dst = (uint64_t *)((uint8_t *)nv_host_phys_to_virt(pt_phys) + off);
  for (uint32_t i = 0; i < count; i++)
    dst[i] = vals[i];
}

static uint64_t batch_read64(void *ctx, uint64_t pt_phys, int is_sysmem,
                             uint32_t off) {
  (void)ctx;
  (void)is_sysmem;
  return *(uint64_t *)((uint8_t *)nv_host_phys_to_virt(pt_phys) + off);
}

static void batch_zero_pt(void *ctx, uint64_t pt_phys, int is_sysmem) {
  (void)ctx;
  (void)is_sysmem;
  memset(nv_host_phys_to_virt(pt_phys), 0, NV_PAGE_4K);
}

static void batch_flush_tlb(void *ctx, uint64_t pdb_phys, int is_sysmem, int is_bar) {
  (void)ctx;
  (void)pdb_phys;
  (void)is_sysmem;
  (void)is_bar;
}

static void test_mmu_batched_spt_and_l2_flag(void) {
  int start_frames = host_live_frames;
  struct batch_pt_ctx b = {0};
  struct nv_vmm_pt_ops ops = {
    .alloc_pt = batch_alloc_pt,
    .free_pt = batch_free_pt,
    .write64 = batch_write64,
    .write64_batch = batch_write64_batch,
    .read64 = batch_read64,
    .zero_pt = batch_zero_pt,
    .flush_tlb = batch_flush_tlb,
  };

  struct nv_vmm vmm;
  assert(nv_mmu_create_vmm_ver(&vmm, 0, 0, 1 /* is_bar */, 0,
                               NV_MMU_VER2, &ops, &b) == 0);
  assert(vmm.has_l2_sysmem == 0U);

  /* Map 8 MiB + 7*4K starting at an unaligned 4K offset crossing 5 PD0 spans. */
  constexpr uint64_t VA_BASE = 0x00103000ULL;
  constexpr uint64_t PA_BASE = 0x20003000ULL;
  constexpr uint32_t NPAGES  = 2055U;
  constexpr uint64_t MAP_LEN = (uint64_t)NPAGES * NV_PAGE_4K;

  assert(nv_mmu_map_range(&vmm, VA_BASE, MAP_LEN, NV_PAGE_4K,
                          NV_MEM_TARGET_VRAM, PA_BASE, 0, 0,
                          MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
  assert(vmm.has_l2_sysmem == 0U);
  assert(b.batch_ptes == (int)NPAGES);
  /* 64-entry batches across 5 PD0 spans need <= 40 calls vs 2055 unbatched. */
  assert(b.batch_calls > 0 && b.batch_calls <= 40);

  uint64_t lpte = 0, lpa = 0;
  uint32_t lpg = 0;
  int lsys = -1;
  for (uint32_t i = 0; i < NPAGES; i += 17U) {
    uint64_t va = VA_BASE + (uint64_t)i * NV_PAGE_4K;
    assert(nv_mmu_lookup_pte(&vmm, va, &lpte, &lpa, &lpg, &lsys) == 0);
    assert(lpg == NV_PAGE_4K && lsys == 0 && lpa == PA_BASE + (uint64_t)i * NV_PAGE_4K);
  }
  /* Check exact first and last page. */
  assert(nv_mmu_lookup_pte(&vmm, VA_BASE + MAP_LEN - NV_PAGE_4K,
                           &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpa == PA_BASE + MAP_LEN - NV_PAGE_4K);

  /* Unmap pure-SPT span: must batch clears and leave every page unmapped. */
  int calls_before_unmap = b.batch_calls;
  int ptes_before_unmap = b.batch_ptes;
  assert(nv_mmu_unmap_range(&vmm, VA_BASE, MAP_LEN) == 0);
  assert(b.batch_ptes - ptes_before_unmap == (int)NPAGES);
  assert((b.batch_calls - calls_before_unmap) <= 40);
  assert(nv_mmu_lookup_pte(&vmm, VA_BASE, &lpte, &lpa, &lpg, &lsys) == -ENOENT);
  assert(nv_mmu_lookup_pte(&vmm, VA_BASE + MAP_LEN - NV_PAGE_4K,
                           &lpte, &lpa, &lpg, &lsys) == -ENOENT);

  /* Mixed LPT + SPT: map 2x64K LPT, overwrite first 64K with batched 4K SPT,
   * then unmap across both 64K slots and confirm adjacent LPT is also cleared
   * while a 3rd LPT slot stays intact. */
  constexpr uint64_t VA_MIX  = 0x02000000ULL;
  constexpr uint64_t PA_LPT  = 0x30000000ULL;
  constexpr uint64_t PA_SPT  = 0x40000000ULL;
  assert(nv_mmu_map_range(&vmm, VA_MIX, 3ULL * NV_PAGE_64K, NV_PAGE_64K,
                          NV_MEM_TARGET_VRAM, PA_LPT, 0, 0, 0, 0, 0) == 0);
  assert(nv_mmu_map_range(&vmm, VA_MIX, NV_PAGE_64K, NV_PAGE_4K,
                          NV_MEM_TARGET_VRAM, PA_SPT, 0, 0, 0, 0, 0) == 0);
  assert(nv_mmu_lookup_pte(&vmm, VA_MIX + 5ULL * NV_PAGE_4K,
                           &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpg == NV_PAGE_4K && lpa == PA_SPT + 5ULL * NV_PAGE_4K);
  assert(nv_mmu_lookup_pte(&vmm, VA_MIX + NV_PAGE_64K,
                           &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpg == NV_PAGE_64K && lpa == PA_LPT + NV_PAGE_64K);

  assert(nv_mmu_unmap_range(&vmm, VA_MIX, 2ULL * NV_PAGE_64K) == 0);
  assert(nv_mmu_lookup_pte(&vmm, VA_MIX, &lpte, &lpa, &lpg, &lsys) == -ENOENT);
  assert(nv_mmu_lookup_pte(&vmm, VA_MIX + NV_PAGE_64K, &lpte, &lpa, &lpg, &lsys) == -ENOENT);
  assert(nv_mmu_lookup_pte(&vmm, VA_MIX + 2ULL * NV_PAGE_64K,
                           &lpte, &lpa, &lpg, &lsys) == 0);
  assert(lpg == NV_PAGE_64K && lpa == PA_LPT + 2ULL * NV_PAGE_64K);

  /* has_l2_sysmem stays 0 for uncached SYSMEM, flips to 1 for SYSMEM_CACHED. */
  assert(nv_mmu_map_range(&vmm, 0x04000000ULL, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_SYSMEM, 0x50000000ULL, 0, 0, 0, 0, 0) == 0);
  assert(vmm.has_l2_sysmem == 0U);
  assert(nv_mmu_map_range(&vmm, 0x04001000ULL, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_SYSMEM_CACHED, 0x50001000ULL, 0, 0, 0, 0, 0) == 0);
  assert(vmm.has_l2_sysmem == 1U);

  nv_mmu_destroy_vmm(&vmm);
  assert(b.frees == b.allocs);
  assert(host_live_frames == start_frames);

  /* Multi-handle WAIT_ALL with two HW semaphores (same slot + second slot). */
  struct nv_syncobj_table *tbl = nv_syncobj_table_create();
  assert(tbl != 0);
  uint32_t h1 = 0, h2 = 0, h3 = 0;
  assert(nv_sync_ioctl_create(tbl, 0, &h1) == 0);
  assert(nv_sync_ioctl_create(tbl, 0, &h2) == 0);
  assert(nv_sync_ioctl_create(tbl, 0, &h3) == 0);

  uint64_t sva1 = 0, sva2 = 0;
  uint32_t slot1 = 0, slot2 = 0;
  assert(nv_sync_alloc_sem_slot(&sva1, &slot1) == 0);
  assert(nv_sync_alloc_sem_slot(&sva2, &slot2) == 0);
  assert(nv_sync_attach_fence(tbl, h1, 0, slot1, 10ULL) == 0);
  assert(nv_sync_attach_fence(tbl, h2, 0, slot1, 20ULL) == 0);
  assert(nv_sync_attach_fence(tbl, h3, 0, slot2, 5ULL) == 0);

  uint32_t hs[3] = { h1, h2, h3 };
  uint32_t first = 99U;
  /* Partial progress: h1 done, h2 & h3 pending -> WAIT_ALL times out. */
  nv_sync_write_sem(slot1, 10ULL);
  assert(nv_sync_ioctl_wait(0, tbl, hs, 0, 3U, 0, NV_DRM_SYNCOBJ_WAIT_ALL,
                            0, &first) == -ETIME);
  /* WAIT_ANY succeeds immediately with h1 (index 0). */
  assert(nv_sync_ioctl_wait(0, tbl, hs, 0, 3U, 0, 0, 0, &first) == 0);
  assert(first == 0U);
  /* Advance slot1 to 20, slot2 still 0 -> WAIT_ALL still times out. */
  nv_sync_write_sem(slot1, 20ULL);
  assert(nv_sync_ioctl_wait(0, tbl, hs, 0, 3U, 0, NV_DRM_SYNCOBJ_WAIT_ALL,
                            0, &first) == -ETIME);
  /* Advance slot2 to 5 -> WAIT_ALL succeeds! */
  nv_sync_write_sem(slot2, 5ULL);
  assert(nv_sync_ioctl_wait(0, tbl, hs, 0, 3U, 0, NV_DRM_SYNCOBJ_WAIT_ALL,
                            0, &first) == 0);

  nv_sync_free_sem_slot(slot1);
  nv_sync_free_sem_slot(slot2);
  nv_syncobj_table_destroy(tbl);
  printf("[PASS] test_mmu_batched_spt_and_l2_flag\n");
}

static void test_rtx6000_ada_ecc_and_dmabuf_abi(void) {
  /* PCI ID constants */
  assert(NV_VENDOR_NVIDIA == 0x10DEU);
  assert(NV_DEV_AD102_RTX6000_ADA == 0x26B1U);
  assert(NV_DEV_AD102_RTX4090 == 0x2684U);

  /* LOCAL_MEM_RANGE decoding for 24/32/48 GiB non-ECC and 48 GiB ECC (45 GiB) */
  uint32_t reg_48g     = (48U << 4) | 10U;
  uint32_t reg_48g_ecc = reg_48g | (1U << 30);
  uint32_t reg_24g     = (24U << 4) | 10U;
  uint32_t reg_32g     = (32U << 4) | 10U;
  assert(nv_decode_local_mem_range(reg_48g) == (48ULL << 30));
  assert(nv_decode_local_mem_range(reg_48g_ecc) == (45ULL << 30));
  assert(nv_decode_local_mem_range(reg_24g) == (24ULL << 30));
  assert(nv_decode_local_mem_range(reg_32g) == (32ULL << 30));
  assert(nv_decode_local_mem_range(0U) == 0ULL);

  /* Multi-region 45 GiB ECC VRAM buddy simulation (2 disjoint usable regions) */
  struct nv_fb_region ecc_regs[2] = {
    { 0x0ULL, 16ULL << 30 },
    { 17ULL << 30, 28ULL << 30 },
  };
  assert(nv_vram_init_regions(ecc_regs, 2U) == 0);
  assert(nv_vram_total_bytes() == ((16ULL << 30) - NV_PAGE_64K) + (28ULL << 30));
  uint64_t a1 = 0, a2 = 0;
  assert(nv_vram_alloc(8ULL << 30, NV_PAGE_2M, &a1) == 0);
  assert(nv_vram_alloc(8ULL << 30, NV_PAGE_2M, &a2) == 0);
  assert(a1 != a2 && (a1 >= (17ULL << 30) || a2 >= (17ULL << 30)));
  nv_vram_free(a1, 8ULL << 30);
  nv_vram_free(a2, 8ULL << 30);
  assert(nv_vram_used_bytes() == 0);
  nv_vram_reset();

  /* DMA-BUF ioctl ABI encodings & sync_file export helper */
  assert(NV_DMA_BUF_IOCTL_SYNC == 0x40086200u);
  assert(NV_DMA_BUF_IOCTL_EXPORT_SYNC_FILE == 0xC0086202u);
  assert(NV_DMA_BUF_IOCTL_IMPORT_SYNC_FILE == 0x40086203u);

  int sfd = -1;
  assert(nv_sync_create_signaled_syncfile_fd(0, &sfd) == 0);
  assert(sfd >= 0);
  assert(nv_sync_is_valid_syncfile_fd(0, sfd) == 1);
  assert(nv_sync_is_valid_syncfile_fd(0, -1) == 0);

  /* Shareable linear BO -> coherent WB GART steering predicate (DRI3/WSI fix) */
  constexpr uint64_t SZ_8M   = 8ULL << 20;
  constexpr uint64_t SZ_64M  = 64ULL << 20;
  constexpr uint64_t SZ_128M = 128ULL << 20;
  /* Exportable linear VRAM BOs (with or without MAPPABLE / TILE_NONCONTIG) steer to GART */
  assert(nv_drm_should_steer_share_to_gart(NV_NOUVEAU_GEM_DOMAIN_VRAM, 0u, 0u, SZ_8M, NV_PAGE_4K) == 1);
  assert(nv_drm_should_steer_share_to_gart(NV_NOUVEAU_GEM_DOMAIN_VRAM | NV_NOUVEAU_GEM_DOMAIN_MAPPABLE,
                                           0u, NV_NOUVEAU_GEM_TILE_NONCONTIG, SZ_8M, NV_PAGE_64K) == 1);
  assert(nv_drm_should_steer_share_to_gart(NV_NOUVEAU_GEM_DOMAIN_VRAM | NV_NOUVEAU_GEM_DOMAIN_GART,
                                           0u, 0u, SZ_64M, NV_PAGE_2M) == 1);
  /* Private NO_SHARE VRAM BOs stay in VRAM */
  assert(nv_drm_should_steer_share_to_gart(NV_NOUVEAU_GEM_DOMAIN_VRAM | NV_NOUVEAU_GEM_DOMAIN_NO_SHARE,
                                           0u, 0u, SZ_8M, NV_PAGE_4K) == 0);
  assert(nv_drm_should_steer_share_to_gart(NV_NOUVEAU_GEM_DOMAIN_VRAM | NV_NOUVEAU_GEM_DOMAIN_MAPPABLE |
                                           NV_NOUVEAU_GEM_DOMAIN_NO_SHARE,
                                           0u, NV_NOUVEAU_GEM_TILE_NONCONTIG, SZ_8M, NV_PAGE_4K) == 0);
  /* Legacy tiled, oversized (>64 MiB), zero-sized, or GART-only BOs are not steered */
  assert(nv_drm_should_steer_share_to_gart(NV_NOUVEAU_GEM_DOMAIN_VRAM, 0x10u, 0u, SZ_8M, NV_PAGE_4K) == 0);
  assert(nv_drm_should_steer_share_to_gart(NV_NOUVEAU_GEM_DOMAIN_VRAM, 0u, 0x0600u, SZ_8M, NV_PAGE_4K) == 0);
  assert(nv_drm_should_steer_share_to_gart(NV_NOUVEAU_GEM_DOMAIN_VRAM, 0u, 0u, SZ_128M, NV_PAGE_4K) == 0);
  assert(nv_drm_should_steer_share_to_gart(NV_NOUVEAU_GEM_DOMAIN_VRAM, 0u, 0u, 0ULL, NV_PAGE_4K) == 0);
  assert(nv_drm_should_steer_share_to_gart(NV_NOUVEAU_GEM_DOMAIN_GART, 0u, 0u, SZ_8M, NV_PAGE_4K) == 0);
  printf("[PASS] test_rtx6000_ada_ecc_and_dmabuf_abi\n");
}

static void test_present_hbrdp_capture_mode_no_live_zc(void) {
  /* Exhaustively check all 32 combinations: live-swapchain ZC BO export must
   * NEVER be selected (prevents Root Cause A mid-scan overwrite tearing). */
  for (int gart = 0; gart <= 1; gart++) {
    for (int zc = 0; zc <= 1; zc++) {
      for (int pref_ce = 0; pref_ce <= 1; pref_ce++) {
        for (int pinned = 0; pinned <= 1; pinned++) {
          for (int ce_avail = 0; ce_avail <= 1; ce_avail++) {
            int mode = nv_present_select_capture_mode(
                gart, zc, pref_ce, pinned, ce_avail);
            assert(mode != NV_PRESENT_CAP_ZC_BO);
            if (ce_avail)
              assert(mode == NV_PRESENT_CAP_CE_SLOT);
            else if (gart)
              assert(mode == NV_PRESENT_CAP_CPU_SLOT);
            else
              assert(mode == NV_PRESENT_CAP_NONE);
          }
        }
      }
    }
  }
  printf("[PASS] test_present_hbrdp_capture_mode_no_live_zc\n");
}

static void test_dmabuf_sync_fence_tear_free(void) {
  assert(nv_sync_init() == 0);
  uint32_t live0 = nv_sync_bo_fence_live_count();

  struct nv_syncobj_table *tbl = nv_syncobj_table_create();
  assert(tbl != 0);
  uint32_t h = 0;
  assert(nv_sync_ioctl_create(tbl, 0, &h) == 0);

  constexpr uint32_t W = 256U;
  constexpr uint32_t H = 64U;
  constexpr uint32_t BAR_W = 16U;
  constexpr uint32_t FRAMES = 150U;
  uint32_t *prime_bo = (uint32_t *)calloc((size_t)W * H, sizeof(uint32_t));
  assert(prime_bo != 0);

  int16_t bo_write_fence = 0;
  int16_t bo_read_fence = 0;
  uint32_t torn_detected_midblit = 0;
  uint32_t torn_after_sync = 0;

  /* Seed frame 0 into PRIME BO */
  for (uint32_t y = 0; y < H; y++) {
    for (uint32_t x = 0; x < W; x++)
      prime_bo[y * W + x] = 0xFF000000U;
  }

  for (uint32_t f = 1U; f <= FRAMES; f++) {
    uint64_t sem_va = 0, sem_tgt = 0;
    uint32_t sem_slot = 0;
    assert(nv_sync_alloc_sem_seq(&sem_va, &sem_slot, &sem_tgt) == 0);
    assert(nv_sync_attach_fences_batch(tbl, &h, 0, 1U, sem_slot, sem_tgt, 1) == 0);

    int sfd_in = -1;
    assert(nv_sync_ioctl_handle_to_fd(
               0, tbl, h, NV_DRM_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE, 0ULL,
               &sfd_in) == 0);
    assert(nv_sync_fence_slot_import(0, sfd_in, &bo_write_fence) == 0);
    /* Mesa closes its temporary sync_file immediately after IMPORT_SYNC_FILE;
     * BO fence must remain live so MSI IRQs still wake PRIME poll()ers! */
    nv_sync_host_close_fd(sfd_in);
    assert(nv_sync_bo_fence_live_count() == live0 + 1U);

    /* GPU async blit writes ONLY the top half (rows 0..H/2-1) so far. */
    uint32_t bar_x = 1U + ((f * 7U) % (W - BAR_W - 2U));
    uint32_t bg_px = 0xFF000000U | ((f & 0xFFFU) << 12) | (bar_x & 0xFFFU);
    uint32_t bar_px = 0xFFF00000U | (f & 0xFFFFFU);
    for (uint32_t y = 0; y < H / 2U; y++) {
      for (uint32_t x = 0; x < W; x++)
        prime_bo[y * W + x] = (x >= bar_x && x < bar_x + BAR_W) ? bar_px : bg_px;
    }

    /* Confirm buffer is mid-blit torn right now (top=frame f, bottom=frame f-1). */
    if (prime_bo[0] != prime_bo[(H - 1U) * W])
      torn_detected_midblit++;

    /* Unsignaled write fence MUST block both poll(POLLIN), DMA_BUF_SYNC, and
     * EXPORT_SYNC_FILE readers! */
    assert(nv_sync_fence_slot_is_signaled(&bo_write_fence, 0, 0) == 0);
    assert(nv_sync_fence_slot_wait(0, &bo_write_fence, 0, 0, 0ULL) == -ETIME);

    int sfd_exp = -1;
    assert(nv_sync_fence_slot_export(0, &bo_write_fence, &bo_read_fence, 0,
                                     &sfd_exp) == 0);
    int er = -1, ew = 0, ee = 0;
    nv_sync_host_poll_fd(sfd_exp, &er, &ew, &ee);
    assert(er == 0);

    /* GPU finishes bottom half (rows H/2..H-1) and releases HW semaphore. */
    for (uint32_t y = H / 2U; y < H; y++) {
      for (uint32_t x = 0; x < W; x++)
        prime_bo[y * W + x] = (x >= bar_x && x < bar_x + BAR_W) ? bar_px : bg_px;
    }
    nv_sync_write_sem(sem_slot, sem_tgt);

    /* Fence is now signaled: poll/wait/export all unblock and auto-retire. */
    assert(nv_sync_fence_slot_is_signaled(&bo_write_fence, 0, 0) == 1);
    assert(nv_sync_fence_slot_wait(0, &bo_write_fence, 0, 0, 0ULL) == 0);
    assert(nv_sync_bo_fence_live_count() == live0);
    nv_sync_host_poll_fd(sfd_exp, &er, &ew, &ee);
    assert(er == 1);
    nv_sync_host_close_fd(sfd_exp);

    /* CPU CopyArea scan across all rows must see 0 torn frames. */
    uint32_t top_tag = prime_bo[0];
    for (uint32_t y = 0; y < H; y++) {
      const uint32_t *row = prime_bo + (size_t)y * W;
      if (row[0] != top_tag || row[bar_x] != bar_px ||
          row[bar_x + BAR_W - 1U] != bar_px) {
        torn_after_sync++;
        break;
      }
    }
  }
  assert(torn_detected_midblit == FRAMES);
  assert(torn_after_sync == 0U);

  /* Verify DMA_BUF_SYNC_READ vs DMA_BUF_SYNC_WRITE separation. */
  {
    uint64_t sva = 0, stgt = 0;
    uint32_t sslot = 0;
    assert(nv_sync_alloc_sem_seq(&sva, &sslot, &stgt) == 0);
    assert(nv_sync_attach_fences_batch(tbl, &h, 0, 1U, sslot, stgt, 1) == 0);
    int rfd = -1;
    assert(nv_sync_ioctl_handle_to_fd(
               0, tbl, h, NV_DRM_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE, 0ULL,
               &rfd) == 0);
    assert(nv_sync_fence_slot_import(0, rfd, &bo_read_fence) == 0);
    nv_sync_host_close_fd(rfd);
    assert(nv_sync_bo_fence_live_count() == live0 + 1U);

    /* Readers (check_read=0) proceed; writers (check_read=1) wait for read fence. */
    assert(nv_sync_fence_slot_is_signaled(&bo_write_fence, &bo_read_fence, 0) == 1);
    assert(nv_sync_fence_slot_is_signaled(&bo_write_fence, &bo_read_fence, 1) == 0);

    int exp_r = -1, exp_w = -1;
    assert(nv_sync_fence_slot_export(0, &bo_write_fence, &bo_read_fence, 0, &exp_r) == 0);
    assert(nv_sync_fence_slot_export(0, &bo_write_fence, &bo_read_fence, 1, &exp_w) == 0);
    int pr = 0, pw = 0;
    nv_sync_host_poll_fd(exp_r, &pr, 0, 0);
    nv_sync_host_poll_fd(exp_w, &pw, 0, 0);
    assert(pr == 1 && pw == 0);

    nv_sync_write_sem(sslot, stgt);
    assert(nv_sync_fence_slot_is_signaled(&bo_write_fence, &bo_read_fence, 1) == 1);
    nv_sync_host_poll_fd(exp_w, &pw, 0, 0);
    assert(pw == 1);
    nv_sync_host_close_fd(exp_r);
    nv_sync_host_close_fd(exp_w);
    assert(nv_sync_bo_fence_live_count() == live0);
  }

  /* 10,000-cycle overwrite + teardown stress (>4096 sem slots, >8192 fences):
   * proves zero sem_slot, g_fences[], or g_bo_fence_live leaks! */
  for (uint32_t i = 0; i < 10000U; i++) {
    uint64_t sva = 0, stgt = 0;
    uint32_t sslot = 0;
    assert(nv_sync_alloc_sem_seq(&sva, &sslot, &stgt) == 0);
    assert(nv_sync_attach_fences_batch(tbl, &h, 0, 1U, sslot, stgt, 1) == 0);
    int sfd = -1;
    assert(nv_sync_ioctl_handle_to_fd(
               0, tbl, h, NV_DRM_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE, 0ULL,
               &sfd) == 0);
    assert(nv_sync_fence_slot_import(0, sfd, &bo_write_fence) == 0);
    nv_sync_host_close_fd(sfd);
    if ((i & 3U) == 0U)
      nv_sync_write_sem(sslot, stgt);
  }
  nv_sync_fence_slot_clear(&bo_write_fence);
  nv_sync_fence_slot_clear(&bo_read_fence);
  assert(bo_write_fence == 0 && bo_read_fence == 0);
  assert(nv_sync_bo_fence_live_count() == live0);

  /* Invalid sync_file fd must be rejected cleanly without corrupting slot. */
  assert(nv_sync_fence_slot_import(0, -1, &bo_write_fence) == -EINVAL);

  free(prime_bo);
  nv_syncobj_table_destroy(tbl);
  printf("[PASS] test_dmabuf_sync_fence_tear_free (150 frames, 0 torn, 10k leak-free)\n");
}

/*
 * ---- Test 7: >= 4 GiB Single BOs (0xFF000000 Starfield + 4 GiB + 5 GiB) --
 * Verifies:
 *   - 48 GiB VRAM buddy allocates 0xFF000000 (3.984 GiB), 0x100000000 (4 GiB),
 *     and 0x140000000 (5 GiB) with 2 MiB alignment and exact tail-trimming, and
 *     rejects uint64_t overflow sizes cleanly.
 *   - Both VER2 (Ada 5-level) and VER3 (Blackwell 6-level) GPU MMUs map, look
 *     up (start/mid/end), sparse-map, and unmap 0xFF000000 and 4 GiB spans
 *     with zero frame leaks.
 *   - 3-level GART directory (> 1 GiB up to 16 GiB): rejects > 16 GiB &
 *     uint64_t overflow, rolls back partial 4 GiB OOM cleanly without leaking
 *     frames or corrupting nv_gart_used_bytes(), resolves 64-bit page indices
 *     across all 4 GiB quadrants, maps a page at bo_offset = 0xFFFFF000 into
 *     the GPU MMU, and tears down cleanly with zero leaked frames.
 */
static void test_large_4g_vram_gart_and_mmu(void) {
  constexpr uint64_t VRAM_BASE   = 0x10000000ULL;
  constexpr uint64_t VRAM_48G    = 48ULL * TEST_GIB;
  constexpr uint64_t SZ_SF       = 0xFF000000ULL;  /* 3.984 GiB Starfield BO */
  constexpr uint64_t SZ_4G       = 0x100000000ULL; /* 4.000 GiB BO */
  constexpr uint64_t SZ_5G       = 0x140000000ULL; /* 5.000 GiB non-pow2 BO */
  constexpr uint64_t VA_SF       = 0x400000000ULL;
  constexpr uint64_t VA_4G       = 0x800000000ULL;
  constexpr uint64_t VA_SPARSE   = 0xC00000000ULL;

  int start_frames = host_live_frames;
  assert(nv_vram_init(VRAM_BASE, VRAM_48G) == 0);

  /* Overflow guards must never wrap nchunks to 0. */
  uint64_t bad_pa = 0;
  assert(nv_vram_alloc(~0ULL, NV_PAGE_2M, &bad_pa) == -ENOMEM);
  assert(nv_vram_alloc(~0ULL - 0x100ULL, NV_PAGE_64K, &bad_pa) == -ENOMEM);

  uint64_t pa_sf = 0, pa_4g = 0, pa_5g = 0;
  assert(nv_vram_alloc(SZ_SF, NV_PAGE_2M, &pa_sf) == 0);
  assert((pa_sf & (NV_PAGE_2M - 1ULL)) == 0);
  assert(nv_vram_used_bytes() == SZ_SF);

  assert(nv_vram_alloc(SZ_4G, NV_PAGE_2M, &pa_4g) == 0);
  assert((pa_4g & (NV_PAGE_2M - 1ULL)) == 0);
  assert(nv_vram_used_bytes() == SZ_SF + SZ_4G);

  assert(nv_vram_alloc(SZ_5G, NV_PAGE_2M, &pa_5g) == 0);
  assert((pa_5g & (NV_PAGE_2M - 1ULL)) == 0);
  assert(nv_vram_used_bytes() == SZ_SF + SZ_4G + SZ_5G);

  /* Test full 2M map + lookup + sparse + unmap on both VER2 (Ada) & VER3 (Blackwell). */
  const int vers[2] = { NV_MMU_VER2, NV_MMU_VER3 };
  for (int vi = 0; vi < 2; vi++) {
    struct nv_vmm vmm;
    assert(nv_mmu_create_vmm_ver(&vmm, 0, 1, 0, 1, vers[vi], 0, 0) == 0);
    assert(nv_mmu_map_range(&vmm, VA_SF, SZ_SF, NV_PAGE_2M, NV_MEM_TARGET_VRAM,
                            pa_sf, 0, 0, MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
    assert(nv_mmu_map_range(&vmm, VA_4G, SZ_4G, NV_PAGE_2M, NV_MEM_TARGET_VRAM,
                            pa_4g, 0, 0, MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
    assert(nv_mmu_map_sparse(&vmm, VA_SPARSE, SZ_SF) == 0);

    /* Wraparound VA guards. */
    assert(nv_mmu_map_range(&vmm, ~0ULL - NV_PAGE_2M + 1ULL, 2ULL * NV_PAGE_2M,
                            NV_PAGE_2M, NV_MEM_TARGET_VRAM, pa_4g, 0, 0, 0, 0,
                            0) == -EINVAL);
    assert(nv_mmu_map_sparse(&vmm, ~0ULL - NV_PAGE_4K + 1ULL, 2ULL * NV_PAGE_4K) ==
           -EINVAL);
    assert(nv_mmu_unmap_range(&vmm, ~0ULL - NV_PAGE_4K + 1ULL, 2ULL * NV_PAGE_4K) ==
           -EINVAL);

    const uint64_t sf_probes[3] = { 0ULL, 0x80000000ULL, SZ_SF - NV_PAGE_2M };
    const uint64_t g4_probes[3] = { 0ULL, 0x80000000ULL, SZ_4G - NV_PAGE_2M };
    for (int k = 0; k < 3; k++) {
      uint64_t lpte = 0, lpa = 0;
      uint32_t lpg = 0;
      int lsys = -1;
      assert(nv_mmu_lookup_pte(&vmm, VA_SF + sf_probes[k], &lpte, &lpa, &lpg,
                               &lsys) == 0);
      assert(lpg == (uint32_t)NV_PAGE_2M && lpa == pa_sf + sf_probes[k] && lsys == 0);
      assert(nv_mmu_lookup_pte(&vmm, VA_4G + g4_probes[k], &lpte, &lpa, &lpg,
                               &lsys) == 0);
      assert(lpg == (uint32_t)NV_PAGE_2M && lpa == pa_4g + g4_probes[k] && lsys == 0);
    }

    assert(nv_mmu_unmap_range(&vmm, VA_SF, SZ_SF) == 0);
    assert(nv_mmu_unmap_range(&vmm, VA_4G, SZ_4G) == 0);
    assert(nv_mmu_unmap_range(&vmm, VA_SPARSE, SZ_SF) == 0);
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = -1;
    assert(nv_mmu_lookup_pte(&vmm, VA_SF + SZ_SF - NV_PAGE_2M, &lpte, &lpa, &lpg,
                             &lsys) == -ENOENT);
    assert(nv_mmu_lookup_pte(&vmm, VA_4G + SZ_4G - NV_PAGE_2M, &lpte, &lpa, &lpg,
                             &lsys) == -ENOENT);
    nv_mmu_destroy_vmm(&vmm);
  }

  nv_vram_free(pa_4g, SZ_4G);
  nv_vram_free(pa_sf, SZ_SF);
  nv_vram_free(pa_5g, SZ_5G);
  assert(nv_vram_used_bytes() == 0);
  assert(nv_vram_free_bytes() == VRAM_48G);
  nv_vram_reset();

  /* 3-level GART BO (> 1 GiB up to 16 GiB): overflow, OOM rollback, and lookup. */
  uint64_t gart_used0 = nv_gart_used_bytes();
  struct nv_gart_bo gbo;
  memset(&gbo, 0, sizeof(gbo));
  assert(nv_gart_alloc(~0ULL, 0, &gbo) == -ENOMEM);
  assert(nv_gart_alloc((16ULL * TEST_GIB) + NV_PAGE_4K, 0, &gbo) == -ENOMEM);
  assert(nv_gart_used_bytes() == gart_used0);

  /* Hold a live 64 KiB GART BO so partial OOM on 4 GiB proves g_gart_used_bytes
   * is NEVER decremented by a failed allocation! */
  struct nv_gart_bo live_bo;
  assert(nv_gart_alloc(NV_PAGE_64K, 0, &live_bo) == 0);
  assert(nv_gart_used_bytes() == gart_used0 + NV_PAGE_64K);
  int frames_with_live = host_live_frames;

  /* 4 GiB enters 3-level allocator, exhausts 512 mock frames, rolls back 100%. */
  assert(nv_gart_alloc(SZ_4G, 0, &gbo) == -ENOMEM);
  assert(host_live_frames == frames_with_live);
  assert(nv_gart_used_bytes() == gart_used0 + NV_PAGE_64K);
  nv_gart_free(&live_bo);
  assert(nv_gart_used_bytes() == gart_used0);
  assert(host_live_frames == start_frames);

  /* Sparse synthetic 3-level 4 GiB GART BO: verify lookup across all 4 GiB
   * quadrants, GPU MMU map at bo_offset = 4 GiB - 4 KiB, and clean teardown. */
  struct nv_gart_bo g4;
  memset(&g4, 0, sizeof(g4));
  g4.size = SZ_4G;
  g4.npages = SZ_4G >> HOST_PAGE_SHIFT; /* 1,048,576 pages (> 262,144 => 3-level) */
  g4.contig = 0;
  g4.dir_phys = nv_host_frame_alloc_zeroed();
  assert(g4.dir_phys != 0);
  uint64_t *root = (uint64_t *)nv_host_phys_to_virt(g4.dir_phys);
  const uint64_t test_idxs[4] = { 0ULL, 0x40000ULL, 0x80000ULL, 0xFFFFFULL };
  uint64_t test_pas[4] = { 0, 0, 0, 0 };
  for (int i = 0; i < 4; i++) {
    uint64_t mid_pa = nv_host_frame_alloc_zeroed();
    uint64_t leaf_pa = nv_host_frame_alloc_zeroed();
    uint64_t data_pa = nv_host_frame_alloc_zeroed();
    assert(mid_pa && leaf_pa && data_pa);
    uint64_t idx = test_idxs[i];
    root[idx >> 18] = mid_pa;
    uint64_t *mid = (uint64_t *)nv_host_phys_to_virt(mid_pa);
    mid[(idx >> 9) & 0x1FFULL] = leaf_pa;
    uint64_t *leaf = (uint64_t *)nv_host_phys_to_virt(leaf_pa);
    leaf[idx & 0x1FFULL] = data_pa;
    test_pas[i] = data_pa;
  }
  for (int i = 0; i < 4; i++)
    assert(nv_gart_page_phys(&g4, test_idxs[i]) == test_pas[i]);
  assert(nv_gart_page_phys(&g4, g4.npages) == 0);

  struct nv_vmm gvmm;
  assert(nv_mmu_create_vmm(&gvmm, 0, 1, 0, 0) == 0);
  assert(nv_mmu_map_range(&gvmm, VA_4G, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_SYSMEM, 0, &g4, SZ_4G - NV_PAGE_4K, 0,
                          0, 0) == 0);
  {
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = -1;
    assert(nv_mmu_lookup_pte(&gvmm, VA_4G, &lpte, &lpa, &lpg, &lsys) == 0);
    assert(lpg == (uint32_t)NV_PAGE_4K && lpa == test_pas[3] && lsys == 1);
  }
  /* Out-of-bounds bo_offset must be rejected upfront. */
  assert(nv_mmu_map_range(&gvmm, VA_4G, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_SYSMEM, 0, &g4, SZ_4G, 0, 0, 0) ==
         -EINVAL);
  nv_mmu_destroy_vmm(&gvmm);
  nv_gart_free(&g4);
  assert(host_live_frames == start_frames);
  printf("[PASS] test_large_4g_vram_gart_and_mmu\n");
}

/*
 * Verify a PTE preserves exact RO/PRIV/KIND attributes on both VER2 (Ada)
 * and VER3 (Blackwell) after splitting a 2 MiB leaf or 64 KiB LPT entry.
 */
static void assert_pte_attrs(int ver, uint64_t pte, uint8_t kind, int ro, int priv) {
  assert((pte & NV_MMU_PTE_VALID) != 0ULL);
  if (ver == NV_MMU_VER3) {
    uint64_t pcf = (pte >> NV_MMU_VER3_PTE_PCF_SHIFT) & MMU_VER3_PTE_PCF_MASK;
    uint64_t exp = NV_MMU_VER3_PTE_PCF_ACD |
                   (ro ? NV_MMU_VER3_PTE_PCF_RO : 0ULL) |
                   (priv ? NV_MMU_VER3_PTE_PCF_PRIV : 0ULL);
    assert(pcf == exp);
    assert(((pte >> NV_MMU_VER3_PTE_KIND_SHIFT) & NV_MMU_VER3_PTE_KIND_MASK) ==
           (uint64_t)kind);
  } else {
    assert(((pte & NV_MMU_PTE_RO) != 0ULL) == (ro != 0));
    assert(((pte & NV_MMU_PTE_PRIV) != 0ULL) == (priv != 0));
    assert(((pte >> 56U) & 0xFFULL) == (uint64_t)kind);
  }
}

/*
 * ---- Test 8: Mixed-Page-Size / Sparse / Partial-Unmap Splitting ---------
 * Exercises both VER2 (Ada 5-level) and VER3 (Blackwell 6-level), across both
 * single-write and batched write64_batch backends, for all mixed-page-size
 * transitions that caused GPU MMU faults on D3D12 tiled/sparse workloads:
 *   1. 2M sparse -> 64K tile map (LPT of sparse) -> 4K map inside sparse LPT
 *      slot preserves sibling 4K sparse PTEs (never downgrades to 0ULL).
 *   2. 64K valid LPT slot split by 4K map, 4K sparse map, and cross-64K
 *      non-aligned partial unmap preserves untouched sibling 4K PAs + attrs.
 *   3. 2M valid leaf split by 64K map, 4K map, 4K sparse map, 64K partial
 *      unmap, and 4K partial unmap preserves all untouched sibling PAs + attrs.
 *   4. 2M sparse partial unmap (64K and 4K slices) preserves sibling sparse.
 *   5. 2M sparse overwrite over mixed LPT+SPT flushes TLB and frees both
 *      displaced subtables with zero leaked frames on VMM teardown.
 */
static void test_mmu_mixed_split_and_sparse(void) {
  constexpr uint64_t VA_BASE     = 0x3FFDC00000ULL; /* mirrors Starfield 0x3ffdd3e000 */
  constexpr uint64_t PA_MAIN     = 0x100000000ULL;
  constexpr uint64_t PA_ALT      = 0x200000000ULL;
  constexpr uint64_t PA_PATCH    = 0x300000000ULL;
  const int vers[2] = { NV_MMU_VER2, NV_MMU_VER3 };

  for (int vi = 0; vi < 2; vi++) {
    int ver = vers[vi];
    for (int use_batch = 0; use_batch < 2; use_batch++) {
      int start_frames = host_live_frames;
      host_tlb_flushes = 0;
      struct batch_pt_ctx b = {0};
      struct nv_vmm_pt_ops bops = {
        .alloc_pt = batch_alloc_pt,
        .free_pt = batch_free_pt,
        .write64 = batch_write64,
        .write64_batch = batch_write64_batch,
        .read64 = batch_read64,
        .zero_pt = batch_zero_pt,
        .flush_tlb = batch_flush_tlb,
      };
      struct nv_vmm vmm;
      assert(nv_mmu_create_vmm_ver(&vmm, 0, 1, 0, 1, ver,
                                   use_batch ? &bops : 0,
                                   use_batch ? &b : 0) == 0);

      uint64_t pte = 0, pa = 0;
      uint32_t pg = 0;
      int sys = -1, sp = -1;

      /* 1. 2M sparse -> 64K tile map -> 4K map inside a sparse LPT slot */
      uint64_t va1 = VA_BASE;
      assert(nv_mmu_map_sparse(&vmm, va1, NV_PAGE_2M) == 0);
      assert(nv_mmu_inspect_va(&vmm, va1 + 0x12000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 1 && pg == (uint32_t)NV_PAGE_2M);

      assert(nv_mmu_map_range(&vmm, va1, NV_PAGE_64K, NV_PAGE_64K,
                              NV_MEM_TARGET_VRAM, PA_MAIN, 0, 0,
                              MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
      assert(nv_mmu_inspect_va(&vmm, va1 + 0x1000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(sp == 0 && pg == (uint32_t)NV_PAGE_64K && pa == PA_MAIN + 0x1000ULL);
      assert(nv_mmu_inspect_va(&vmm, va1 + 0x10000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 1 && pg == (uint32_t)NV_PAGE_64K);

      /* Map 4K at +0x1E000 inside sparse LPT slot 1 (same alignment pattern as 0x3ffdd3e000). */
      assert(nv_mmu_map_range(&vmm, va1 + 0x1E000ULL, NV_PAGE_4K, NV_PAGE_4K,
                              NV_MEM_TARGET_VRAM, PA_PATCH, 0, 0,
                              MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
      assert(nv_mmu_inspect_va(&vmm, va1 + 0x1E000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(sp == 0 && pg == (uint32_t)NV_PAGE_4K && pa == PA_PATCH);
      /* All other 15 x 4K pages in slot 1 MUST remain sparse (sp==1), NEVER 0ULL! */
      for (uint32_t k = 0; k < 16U; k++) {
        if (k == 14U) continue;
        assert(nv_mmu_inspect_va(&vmm, va1 + 0x10000ULL + ((uint64_t)k << 12),
                                 &pte, &pa, &pg, &sys, &sp) == -ENOENT);
        assert(sp == 1 && pg == (uint32_t)NV_PAGE_4K);
      }
      /* Slot 0 stays 64K valid; slot 2 stays 64K sparse. */
      assert(nv_mmu_inspect_va(&vmm, va1 + 0x5000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_64K && pa == PA_MAIN + 0x5000ULL);
      assert(nv_mmu_inspect_va(&vmm, va1 + 0x20000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 1 && pg == (uint32_t)NV_PAGE_64K);

      /* Overwrite this mixed LPT+SPT 2M slot with 2M sparse -> frees both tables. */
      int frames_before_rep = host_live_frames;
      int flushes_before_rep = host_tlb_flushes;
      assert(nv_mmu_map_sparse(&vmm, va1, NV_PAGE_2M) == 0);
      assert(host_live_frames == frames_before_rep - 2);
      if (!use_batch)
        assert(host_tlb_flushes == flushes_before_rep + 1);
      assert(nv_mmu_inspect_va(&vmm, va1 + 0x1E000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 1 && pg == (uint32_t)NV_PAGE_2M);

      /* 2. 64K valid LPT split by 4K map, 4K sparse map, and cross-64K unmap */
      uint64_t va2 = VA_BASE + NV_PAGE_2M;
      assert(nv_mmu_map_range(&vmm, va2, 3ULL * NV_PAGE_64K, NV_PAGE_64K,
                              NV_MEM_TARGET_VRAM, PA_MAIN, 0, 0,
                              MMU_KIND_GENERIC_VRAM, 1, 1) == 0);
      /* 4K map at slot 0 + 0x3000 */
      assert(nv_mmu_map_range(&vmm, va2 + 0x3000ULL, NV_PAGE_4K, NV_PAGE_4K,
                              NV_MEM_TARGET_VRAM, PA_PATCH, 0, 0, 0, 0, 0) == 0);
      assert(nv_mmu_inspect_va(&vmm, va2 + 0x3000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_4K && pa == PA_PATCH);
      for (uint32_t k = 0; k < 16U; k++) {
        if (k == 3U) continue;
        assert(nv_mmu_inspect_va(&vmm, va2 + ((uint64_t)k << 12),
                                 &pte, &pa, &pg, &sys, &sp) == 0);
        assert(pg == (uint32_t)NV_PAGE_4K && pa == PA_MAIN + ((uint64_t)k << 12));
        assert_pte_attrs(ver, pte, MMU_KIND_GENERIC_VRAM, 1, 1);
      }
      /* 4K sparse inside valid slot 1 at +0x15000 */
      assert(nv_mmu_map_sparse(&vmm, va2 + 0x15000ULL, NV_PAGE_4K) == 0);
      assert(nv_mmu_inspect_va(&vmm, va2 + 0x15000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 1 && pg == (uint32_t)NV_PAGE_4K);
      assert(nv_mmu_inspect_va(&vmm, va2 + 0x14000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_4K && pa == PA_MAIN + 0x14000ULL);
      assert_pte_attrs(ver, pte, MMU_KIND_GENERIC_VRAM, 1, 1);
      /* Cross-64K unaligned unmap: 0x10000 bytes from +0x1C000 to +0x2C000 */
      assert(nv_mmu_unmap_range(&vmm, va2 + 0x1C000ULL, NV_PAGE_64K) == 0);
      assert(nv_mmu_inspect_va(&vmm, va2 + 0x1B000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pa == PA_MAIN + 0x1B000ULL);
      assert(nv_mmu_inspect_va(&vmm, va2 + 0x1C000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 0);
      assert(nv_mmu_inspect_va(&vmm, va2 + 0x20000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 0);
      assert(nv_mmu_inspect_va(&vmm, va2 + 0x2B000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 0);
      assert(nv_mmu_inspect_va(&vmm, va2 + 0x2C000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_4K && pa == PA_MAIN + 0x2C000ULL);
      assert_pte_attrs(ver, pte, MMU_KIND_GENERIC_VRAM, 1, 1);

      /* 3a. 2M valid leaf split by 64K map */
      uint64_t va3 = VA_BASE + 2ULL * NV_PAGE_2M;
      assert(nv_mmu_map_range(&vmm, va3, NV_PAGE_2M, NV_PAGE_2M,
                              NV_MEM_TARGET_VRAM, PA_MAIN, 0, 0,
                              MMU_KIND_GENERIC_VRAM, 1, 1) == 0);
      assert(nv_mmu_map_range(&vmm, va3 + 0x20000ULL, NV_PAGE_64K, NV_PAGE_64K,
                              NV_MEM_TARGET_VRAM, PA_ALT, 0, 0, 0, 0, 0) == 0);
      assert(nv_mmu_inspect_va(&vmm, va3 + 0x20000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_64K && pa == PA_ALT);
      assert(nv_mmu_inspect_va(&vmm, va3 + 0x10000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_64K && pa == PA_MAIN + 0x10000ULL);
      assert_pte_attrs(ver, pte, MMU_KIND_GENERIC_VRAM, 1, 1);
      assert(nv_mmu_inspect_va(&vmm, va3 + 0x1F0000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_64K && pa == PA_MAIN + 0x1F0000ULL);
      assert_pte_attrs(ver, pte, MMU_KIND_GENERIC_VRAM, 1, 1);

      /* 3b. 2M valid leaf split by 4K map + 4K sparse + 4K unmap */
      uint64_t va4 = VA_BASE + 3ULL * NV_PAGE_2M;
      assert(nv_mmu_map_range(&vmm, va4, NV_PAGE_2M, NV_PAGE_2M,
                              NV_MEM_TARGET_VRAM, PA_MAIN, 0, 0,
                              MMU_KIND_GENERIC_VRAM, 1, 0) == 0);
      assert(nv_mmu_map_range(&vmm, va4 + 0x1000ULL, NV_PAGE_4K, NV_PAGE_4K,
                              NV_MEM_TARGET_VRAM, PA_PATCH, 0, 0, 0, 0, 0) == 0);
      assert(nv_mmu_inspect_va(&vmm, va4 + 0x1000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_4K && pa == PA_PATCH);
      assert(nv_mmu_inspect_va(&vmm, va4, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_4K && pa == PA_MAIN);
      assert_pte_attrs(ver, pte, MMU_KIND_GENERIC_VRAM, 1, 0);
      assert(nv_mmu_inspect_va(&vmm, va4 + 0x1FF000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_4K && pa == PA_MAIN + 0x1FF000ULL);
      assert_pte_attrs(ver, pte, MMU_KIND_GENERIC_VRAM, 1, 0);

      /* 3c. 2M valid leaf split by 4K sparse and by partial 64K / 4K unmap */
      uint64_t va5 = VA_BASE + 4ULL * NV_PAGE_2M;
      assert(nv_mmu_map_range(&vmm, va5, NV_PAGE_2M, NV_PAGE_2M,
                              NV_MEM_TARGET_VRAM, PA_MAIN, 0, 0,
                              MMU_KIND_GENERIC_VRAM, 0, 1) == 0);
      assert(nv_mmu_map_sparse(&vmm, va5 + 0x4000ULL, NV_PAGE_4K) == 0);
      assert(nv_mmu_inspect_va(&vmm, va5 + 0x4000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 1 && pg == (uint32_t)NV_PAGE_4K);
      assert(nv_mmu_inspect_va(&vmm, va5 + 0x5000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_4K && pa == PA_MAIN + 0x5000ULL);
      assert_pte_attrs(ver, pte, MMU_KIND_GENERIC_VRAM, 0, 1);

      uint64_t va6 = VA_BASE + 5ULL * NV_PAGE_2M;
      assert(nv_mmu_map_range(&vmm, va6, NV_PAGE_2M, NV_PAGE_2M,
                              NV_MEM_TARGET_VRAM, PA_MAIN, 0, 0,
                              MMU_KIND_GENERIC_VRAM, 1, 1) == 0);
      assert(nv_mmu_unmap_range(&vmm, va6 + 0x40000ULL, NV_PAGE_64K) == 0);
      assert(nv_mmu_inspect_va(&vmm, va6 + 0x40000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 0);
      assert(nv_mmu_inspect_va(&vmm, va6 + 0x30000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_64K && pa == PA_MAIN + 0x30000ULL);
      assert_pte_attrs(ver, pte, MMU_KIND_GENERIC_VRAM, 1, 1);
      assert(nv_mmu_unmap_range(&vmm, va6 + 0x32000ULL, NV_PAGE_4K) == 0);
      assert(nv_mmu_inspect_va(&vmm, va6 + 0x32000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 0);
      assert(nv_mmu_inspect_va(&vmm, va6 + 0x31000ULL, &pte, &pa, &pg, &sys, &sp) == 0);
      assert(pg == (uint32_t)NV_PAGE_4K && pa == PA_MAIN + 0x31000ULL);
      assert_pte_attrs(ver, pte, MMU_KIND_GENERIC_VRAM, 1, 1);

      /* 4. Partial unmap of 2M sparse PDE (64K slice then 4K slice) */
      uint64_t va7 = VA_BASE + 6ULL * NV_PAGE_2M;
      assert(nv_mmu_map_sparse(&vmm, va7, NV_PAGE_2M) == 0);
      assert(nv_mmu_unmap_range(&vmm, va7 + 0x20000ULL, NV_PAGE_64K) == 0);
      assert(nv_mmu_inspect_va(&vmm, va7 + 0x20000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 0);
      assert(nv_mmu_inspect_va(&vmm, va7 + 0x30000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 1 && pg == (uint32_t)NV_PAGE_64K);
      assert(nv_mmu_unmap_range(&vmm, va7 + 0x31000ULL, NV_PAGE_4K) == 0);
      assert(nv_mmu_inspect_va(&vmm, va7 + 0x31000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 0);
      assert(nv_mmu_inspect_va(&vmm, va7 + 0x30000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 1 && pg == (uint32_t)NV_PAGE_4K);
      assert(nv_mmu_inspect_va(&vmm, va7 + 0x32000ULL, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
      assert(sp == 1 && pg == (uint32_t)NV_PAGE_4K);

      nv_mmu_destroy_vmm(&vmm);
      if (use_batch)
        assert(b.frees == b.allocs);
      assert(host_live_frames == start_frames);
    }
  }
  printf("[PASS] test_mmu_mixed_split_and_sparse\n");
}

/*
 * ---- Test 9: Sparse VA Region OP_UNMAP Restoration & Kind Sanitization ---
 * Verifies Linux nouveau_uvmm.c / Mesa 26.2.6 NVK sparse VA semantics:
 *   1. OP_MAP|SPARSE registers an active sparse region; binding a BO tile
 *      and then unbinding it via non-sparse OP_UNMAP restores sparse PTEs
 *      (never faulting 0ULL PTEs).
 *   2. Straddling non-sparse OP_UNMAP across sparse + non-sparse boundaries
 *      restores sparse inside the region and zeroes PTEs outside.
 *   3. Adjacent sparse regions coalesce; interior OP_UNMAP|SPARSE splits into
 *      two regions and zeroes the interior; full OP_UNMAP|SPARSE reclaims
 *      all sparse directory/leaf pages.
 *   4. Multi-leaf sparse tables (> 256 disjoint regions) allocate/shrink with
 *      zero leaked frames on both VER2 (Ada) and VER3 (Blackwell).
 *   5. tu102_mmu_kind sanitization preserves compressed kinds on VRAM, maps
 *      compressed kinds to uncompressed on sysmem GART, and clamps invalid.
 */
static void test_sparse_region_unmap_and_kind_sanitize(void) {
  constexpr uint64_t VA_BASE     = 0x3FE0000000ULL;
  constexpr uint64_t PA_TILE     = 0x120000000ULL;
  constexpr uint64_t PA_ADJ      = 0x130000000ULL;
  constexpr uint64_t SPAN_4M     = 2ULL * NV_PAGE_2M;
  constexpr uint64_t SPAN_6M     = 3ULL * NV_PAGE_2M;
  constexpr uint32_t MULTI_N     = 300U; /* > 256 entries/page -> 2 leaf pages */
  constexpr uint64_t MULTI_BASE  = 0x3FF0000000ULL;
  constexpr uint64_t MULTI_STEP  = 2ULL * NV_PAGE_64K;

  /* Kind sanitization (Linux tu102_mmu_kind). */
  const uint8_t exp_sys[16] = {
    0x00U, 0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U, 0x00U,
    0x06U, 0x06U, 0x02U, 0x01U, 0x03U, 0x04U, 0x05U, 0x00U,
  };
  for (uint8_t k = 0; k < 16U; k++) {
    assert(nv_mmu_sanitize_kind(k, 0) == exp_sys[k]);
    uint8_t exp_vram = (k == 0x07U || k == 0x0FU) ? 0x00U : k;
    assert(nv_mmu_sanitize_kind(k, 1) == exp_vram);
  }
  assert(nv_mmu_sanitize_kind(0x10U, 1) == 0U);
  assert(nv_mmu_sanitize_kind(0xFFU, 0) == 0U);

  const int vers[2] = { NV_MMU_VER2, NV_MMU_VER3 };
  for (int vi = 0; vi < 2; vi++) {
    int start_frames = host_live_frames;
    struct nv_vmm vmm;
    assert(nv_mmu_create_vmm_ver(&vmm, 0, 1, 0, 1, vers[vi], 0, 0) == 0);

    uint64_t pte = 0, pa = 0;
    uint32_t pg = 0;
    int sys = -1, sp = -1;

    /* 1. OP_MAP|SPARSE over [VA_BASE, VA_BASE + 4 MiB) */
    assert(nv_mmu_sparse_region_map(&vmm, VA_BASE, SPAN_4M) == 0);
    assert(vmm.sparse_cnt == 1U);
    assert(nv_mmu_inspect_va(&vmm, VA_BASE + NV_PAGE_64K, &pte, &pa, &pg, &sys,
                             &sp) == -ENOENT);
    assert(sp == 1);

    /* Bind 64K tile + 4K tile inside sparse region, plus adjacent non-sparse BOs. */
    assert(nv_mmu_map_range(&vmm, VA_BASE + NV_PAGE_64K, NV_PAGE_64K, NV_PAGE_64K,
                            NV_MEM_TARGET_VRAM, PA_TILE, 0, 0,
                            MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
    assert(nv_mmu_map_range(&vmm, VA_BASE + 0x41000ULL, NV_PAGE_4K, NV_PAGE_4K,
                            NV_MEM_TARGET_VRAM, PA_TILE + 0x41000ULL, 0, 0,
                            MMU_KIND_GENERIC_VRAM, 0, 0) == 0);
    assert(nv_mmu_map_range(&vmm, VA_BASE - NV_PAGE_64K, NV_PAGE_64K, NV_PAGE_64K,
                            NV_MEM_TARGET_VRAM, PA_ADJ, 0, 0, 0, 0, 0) == 0);
    assert(nv_mmu_map_range(&vmm, VA_BASE + SPAN_4M, NV_PAGE_64K, NV_PAGE_64K,
                            NV_MEM_TARGET_VRAM, PA_ADJ + NV_PAGE_64K, 0, 0,
                            0, 0, 0) == 0);

    /* Non-sparse OP_UNMAP of tiles MUST restore sparse PTEs (sp == 1). */
    assert(nv_mmu_unmap_preserve_sparse(&vmm, VA_BASE + NV_PAGE_64K, NV_PAGE_64K) == 0);
    assert(nv_mmu_inspect_va(&vmm, VA_BASE + NV_PAGE_64K, &pte, &pa, &pg, &sys,
                             &sp) == -ENOENT);
    assert(sp == 1);
    assert(nv_mmu_unmap_preserve_sparse(&vmm, VA_BASE + 0x41000ULL, NV_PAGE_4K) == 0);
    assert(nv_mmu_inspect_va(&vmm, VA_BASE + 0x41000ULL, &pte, &pa, &pg, &sys,
                             &sp) == -ENOENT);
    assert(sp == 1);

    /* 2. Straddling non-sparse OP_UNMAP across non-sparse + sparse + non-sparse. */
    assert(nv_mmu_unmap_preserve_sparse(&vmm, VA_BASE - NV_PAGE_64K,
                                        SPAN_4M + (2ULL * NV_PAGE_64K)) == 0);
    assert(nv_mmu_inspect_va(&vmm, VA_BASE - NV_PAGE_64K, &pte, &pa, &pg, &sys,
                             &sp) == -ENOENT);
    assert(sp == 0);
    assert(nv_mmu_inspect_va(&vmm, VA_BASE, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
    assert(sp == 1);
    assert(nv_mmu_inspect_va(&vmm, VA_BASE + SPAN_4M - NV_PAGE_4K, &pte, &pa, &pg,
                             &sys, &sp) == -ENOENT);
    assert(sp == 1);
    assert(nv_mmu_inspect_va(&vmm, VA_BASE + SPAN_4M, &pte, &pa, &pg, &sys,
                             &sp) == -ENOENT);
    assert(sp == 0);

    /* 3. Coalesce adjacent sparse region, interior split, and full teardown. */
    assert(nv_mmu_sparse_region_map(&vmm, VA_BASE + SPAN_4M, NV_PAGE_2M) == 0);
    assert(vmm.sparse_cnt == 1U);
    assert(nv_mmu_sparse_region_unmap(&vmm, VA_BASE + NV_PAGE_2M, NV_PAGE_2M) == 0);
    assert(vmm.sparse_cnt == 2U);
    assert(nv_mmu_inspect_va(&vmm, VA_BASE + NV_PAGE_2M, &pte, &pa, &pg, &sys,
                             &sp) == -ENOENT);
    assert(sp == 0);
    assert(nv_mmu_inspect_va(&vmm, VA_BASE + 0x1000ULL, &pte, &pa, &pg, &sys,
                             &sp) == -ENOENT);
    assert(sp == 1);
    assert(nv_mmu_inspect_va(&vmm, VA_BASE + SPAN_4M + 0x1000ULL, &pte, &pa, &pg,
                             &sys, &sp) == -ENOENT);
    assert(sp == 1);
    assert(nv_mmu_sparse_region_unmap(&vmm, VA_BASE, SPAN_6M) == 0);
    assert(vmm.sparse_cnt == 0U && vmm.sparse_pages == 0U &&
           vmm.sparse_dir_phys == 0ULL);

    /* 4. Multi-page sparse table (> 256 disjoint intervals -> 2 leaf pages). */
    for (uint32_t i = 0; i < MULTI_N; i++) {
      uint64_t va = MULTI_BASE + (uint64_t)i * MULTI_STEP;
      assert(nv_mmu_sparse_region_map(&vmm, va, NV_PAGE_64K) == 0);
    }
    assert(vmm.sparse_cnt == MULTI_N && vmm.sparse_pages == 2U);
    uint64_t last_va = MULTI_BASE + (uint64_t)(MULTI_N - 1U) * MULTI_STEP;
    assert(nv_mmu_map_range(&vmm, last_va, NV_PAGE_64K, NV_PAGE_64K,
                            NV_MEM_TARGET_VRAM, PA_TILE, 0, 0, 0, 0, 0) == 0);
    assert(nv_mmu_unmap_preserve_sparse(&vmm, last_va, MULTI_STEP) == 0);
    assert(nv_mmu_inspect_va(&vmm, last_va, &pte, &pa, &pg, &sys, &sp) == -ENOENT);
    assert(sp == 1);
    assert(nv_mmu_inspect_va(&vmm, last_va + NV_PAGE_64K, &pte, &pa, &pg, &sys,
                             &sp) == -ENOENT);
    assert(sp == 0);
    assert(nv_mmu_sparse_region_unmap(&vmm, MULTI_BASE,
                                      (uint64_t)MULTI_N * MULTI_STEP) == 0);
    assert(vmm.sparse_cnt == 0U && vmm.sparse_pages == 0U &&
           vmm.sparse_dir_phys == 0ULL);

    nv_mmu_destroy_vmm(&vmm);
    assert(host_live_frames == start_frames);
  }
  printf("[PASS] test_sparse_region_unmap_and_kind_sanitize\n");
}

static void test_sync_drain_and_sparse_near(void) {
  assert(nv_sync_init() == 0);

  /* 1. nv_sync_free_sem_slot_seq preserves monotonicity even when GPU never
   *    reached last_seq before channel teardown. */
  uint64_t va1 = 0, t1 = 0, va2 = 0, t2 = 0;
  uint32_t s1 = 0, s2 = 0;
  assert(nv_sync_alloc_sem_seq(&va1, &s1, &t1) == 0);
  nv_sync_write_sem(s1, t1 + 1ULL);
  nv_sync_free_sem_slot_seq(s1, t1 + 5ULL);
  assert(nv_sync_alloc_sem_seq(&va2, &s2, &t2) == 0);
  assert(s2 == s1 && t2 == t1 + 6ULL);
  nv_sync_free_sem_slot(s2);

  /* 2. nv_sync_wait_sems_parked validation and multi-channel drain completion. */
  uint32_t sa = 0, sb = 0;
  uint64_t vaa = 0, ta = 0, vab = 0, tb = 0;
  assert(nv_sync_alloc_sem_seq(&vaa, &sa, &ta) == 0);
  assert(nv_sync_alloc_sem_seq(&vab, &sb, &tb) == 0);
  uint32_t slots[2] = { sa, sb };
  uint64_t tgts[2]  = { ta, tb };
  assert(nv_sync_wait_sems_parked(0, 0, 0, NV_SYNC_DRAIN_MAX + 1U, 0ULL) == -EINVAL);
  assert(nv_sync_wait_sems_parked(0, 0, tgts, 1U, 0ULL) == -EINVAL);
  assert(nv_sync_wait_sems_parked(0, 0, 0, 0U, 0ULL) == 0);
  assert(nv_sync_wait_sems_parked(0, slots, tgts, 2U, 0ULL) == -ETIME);
  assert(nv_sync_wait_sems_parked(0, slots, tgts, 2U, 50ULL) == -ETIME);
  nv_sync_write_sem(sa, ta);
  assert(nv_sync_wait_sems_parked(0, slots, tgts, 2U, 0ULL) == -ETIME);
  nv_sync_write_sem(sb, tb);
  assert(nv_sync_wait_sems_parked(0, slots, tgts, 2U, 0ULL) == 0);
  nv_sync_free_sem_slot_seq(sa, ta);
  nv_sync_free_sem_slot_seq(sb, tb);

  /* 3. nv_mmu_query_sparse_near bracketing queries on VER2 & VER3. */
  const int vers[2] = { NV_MMU_VER2, NV_MMU_VER3 };
  constexpr uint64_t BASE   = 0x3E10000000ULL;
  constexpr uint64_t STRIDE = 2ULL * NV_PAGE_2M;
  constexpr uint32_t N_INT  = 10U;
  constexpr uint32_t Q_MAX  = 5U;

  for (int vi = 0; vi < 2; vi++) {
    int start_frames = host_live_frames;
    struct nv_vmm vmm;
    assert(nv_mmu_create_vmm_ver(&vmm, 0, 1, 0, 1, vers[vi], 0, 0) == 0);

    uint64_t starts[Q_MAX] = {0}, ends[Q_MAX] = {0};
    uint32_t total = 99U;
    assert(nv_mmu_query_sparse_near(&vmm, BASE, starts, ends, Q_MAX, &total) == 0U);
    assert(total == 0U);

    for (uint32_t i = 0; i < N_INT; i++)
      assert(nv_mmu_sparse_region_map(&vmm, BASE + (uint64_t)i * STRIDE, NV_PAGE_2M) == 0);

    /* Query before first interval -> [0..4]. */
    assert(nv_mmu_query_sparse_near(&vmm, BASE - NV_PAGE_4K, starts, ends, Q_MAX, &total) == Q_MAX);
    assert(total == N_INT && starts[0] == BASE && starts[4] == BASE + 4ULL * STRIDE);

    /* Query inside interval 5 -> centered [3..7] with starts[2] <= va < ends[2]. */
    uint64_t va_mid = BASE + 5ULL * STRIDE + NV_PAGE_64K;
    assert(nv_mmu_query_sparse_near(&vmm, va_mid, starts, ends, Q_MAX, &total) == Q_MAX);
    assert(total == N_INT && starts[0] == BASE + 3ULL * STRIDE &&
           starts[2] <= va_mid && va_mid < ends[2] &&
           starts[4] == BASE + 7ULL * STRIDE);

    /* Query in gap between interval 5 and 6 -> [4..8]. */
    uint64_t va_gap = BASE + 5ULL * STRIDE + NV_PAGE_2M + NV_PAGE_64K;
    assert(nv_mmu_query_sparse_near(&vmm, va_gap, starts, ends, Q_MAX, &total) == Q_MAX);
    assert(total == N_INT && starts[0] == BASE + 4ULL * STRIDE &&
           starts[4] == BASE + 8ULL * STRIDE);

    /* Query past last interval -> trailing [5..9]. */
    assert(nv_mmu_query_sparse_near(&vmm, BASE + 20ULL * STRIDE, starts, ends, Q_MAX, &total) == Q_MAX);
    assert(total == N_INT && starts[0] == BASE + 5ULL * STRIDE &&
           ends[4] == BASE + 9ULL * STRIDE + NV_PAGE_2M);

    nv_mmu_destroy_vmm(&vmm);
    assert(host_live_frames == start_frames);
  }
  printf("[PASS] test_sync_drain_and_sparse_near\n");
}

int main(void) {
  test_vram_buddy_48g();
  test_vram_buddy_4090_5090();
  test_mmu_5level();
  test_mmu_6level_ver3();
  test_mmu_ver3_mixed_vram_pd4();
  test_mmu_ver3_rebar_bar1();
  test_sync_and_syncobj();
  test_mmu_batched_spt_and_l2_flag();
  test_rtx6000_ada_ecc_and_dmabuf_abi();
  test_present_hbrdp_capture_mode_no_live_zc();
  test_dmabuf_sync_fence_tear_free();
  test_large_4g_vram_gart_and_mmu();
  test_mmu_mixed_split_and_sparse();
  test_sparse_region_unmap_and_kind_sanitize();
  test_sync_drain_and_sparse_near();
  printf("ALL nv_core_test PASSED!\n");
  return 0;
}
