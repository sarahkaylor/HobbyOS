/*
 * nv_core_test.c - Host unit tests for HobbyOS AD102 VRAM buddy allocator,
 * 5-level Turing/Ada GPU MMU, 64-bit semaphores + DRM syncobj/timeline,
 * and Linux Nouveau DRM UAPI ABI layouts.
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
static constexpr uint32_t MMU_PD3_SHIFT         = 47U;
static constexpr uint64_t MMU_PD3_MASK          = 0x3ULL;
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
 *   - 48 GiB synthetic span (the largest AD102 board, RTX 6000 Ada; the
 *     allocator itself is seeded from GSP-RM's usable regions at runtime, so
 *     the 24 GiB RTX 4090 span exercises the same code path).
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
  constexpr uint64_t SIZE               = 48ULL * TEST_GIB; /* synthetic AD102 span */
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
  nv_syncobj_table_destroy(tbl);
  printf("[PASS] test_sync_and_syncobj\n");
}

int main(void) {
  test_vram_buddy_48g();
  test_mmu_5level();
  test_sync_and_syncobj();
  printf("ALL nv_core_test PASSED!\n");
  return 0;
}
