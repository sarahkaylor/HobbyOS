/*
 * nv_core_test.c - Kernel unit test suite for HobbyOS NVIDIA (Ada AD102 &
 * Blackwell GB202) VRAM buddy allocator (24/32/48 GiB), GART sysmem BOs,
 * GPU MMU (VER2 5-level & VER3 6-level 57-bit), and 64-bit semaphore/syncobj
 * state machine. Runs under KERNEL_MODE_UNIT_TEST on x86_64 only.
 */

#ifdef __x86_64__
#ifdef KERNEL_MODE_UNIT_TEST

#include "../unit_test.h"
#include "nv_core.h"
#include "nv_drm.h"
#include "frame.h"
#include "errno.h"

/* Synthetic VRAM buddy and GART test geometry. */
static constexpr uint64_t TEST_GIB           = 1ULL << 30;
static constexpr uint64_t TEST_VRAM_BASE     = 0x20000000ULL;
static constexpr uint64_t TEST_VRAM_SIZE_24G = 24ULL * TEST_GIB; /* RTX 4090 */
static constexpr uint64_t TEST_VRAM_SIZE_32G = 32ULL * TEST_GIB; /* RTX 5090 */
static constexpr uint64_t TEST_VRAM_SIZE_48G = 48ULL * TEST_GIB; /* RTX 6000 Ada */
static constexpr uint64_t TEST_VRAM_BLK_8G   = 8ULL * TEST_GIB;
/* Exceeds NV_GART_INLINE_PAGES (16) to exercise the 2-level SG directory path. */
static constexpr uint64_t TEST_GART_SG_PAGES = 20ULL;

/* Synthetic 5-level (VER2) & 6-level 57-bit (VER3) GPU MMU test addresses. */
static constexpr uint64_t TEST_MMU_VA_64K_SPAN     = 0x40000000ULL;
static constexpr uint64_t TEST_MMU_64K_SPAN_PAGES  = 2ULL;
static constexpr uint64_t TEST_MMU_PA_VRAM_BASE    = 0x80000000ULL;
static constexpr uint64_t TEST_MMU_VA_SPARSE       = 0x80000000ULL;
static constexpr uint64_t TEST_MMU_VA_2M_OVERWRITE = 0x40200000ULL;
static constexpr uint64_t TEST_MMU_PA_2M_OVERWRITE = 0x80200000ULL;
static constexpr uint64_t TEST_MMU_2M_PROBE_OFFSET = 0x13000ULL;
static constexpr uint64_t TEST_MMU_VER3_VA_PD4_HI  = (1ULL << 56) + 0x40000000ULL;
static constexpr uint64_t TEST_MMU_VER3_VA_PD3_HI  = (1ULL << 55) + 0x40200000ULL;
static constexpr uint64_t TEST_MMU_VER3_VA_SPARSE  = (1ULL << 56) + 0x80000000ULL;
static constexpr uint64_t TEST_MMU_VER3_PA_HI_VRAM = 0x700000000ULL;
static constexpr uint64_t TEST_BAR1_REBAR_128M_VA  = 0x7F7E00000ULL;
static constexpr uint64_t TEST_BAR1_REBAR_128M_SZ  = 128ULL << 20;
static constexpr uint64_t TEST_BAR1_DEFAULT_BYTES  = 256ULL << 20;
static constexpr uint8_t  TEST_MMU_KIND_GENERIC    = 6U;

/* Synthetic hardware semaphore & timeline syncobj test parameters. */
static constexpr uint64_t TEST_BIN_SEM_TARGET   = 77ULL;
static constexpr uint64_t TEST_TL_RETIRE_POINTS = 16ULL;
static constexpr uint64_t TEST_TL_SEM_TARGET    = 1ULL;

/*
 * Invariant 1 (VRAM buddy + GART):
 *   - 48 GiB VRAM buddy honors 4 KiB, 64 KiB, and 2 MiB natural alignment and
 *     coalesces out-of-order frees back to zero used bytes.
 *   - Non-contiguous GART allocation larger than NV_GART_INLINE_PAGES (16)
 *     populates its 2-level page directory and returns every kernel frame on
 *     nv_gart_free() with zero frame leaks.
 */
TEST(test_nv_kernel_vram_and_gart) {
  /* Restore/reset VRAM buddy with synthetic 48 GiB span after tests. */
  ASSERT(nv_vram_init(TEST_VRAM_BASE, TEST_VRAM_SIZE_48G) == 0);
  ASSERT(nv_vram_total_bytes() == TEST_VRAM_SIZE_48G);

  uint64_t p4k = 0, p64k = 0, p2m = 0;
  ASSERT(nv_vram_alloc(NV_PAGE_4K, NV_PAGE_4K, &p4k) == 0);
  ASSERT(nv_vram_alloc(NV_PAGE_64K, NV_PAGE_64K, &p64k) == 0);
  ASSERT(nv_vram_alloc(NV_PAGE_2M, NV_PAGE_2M, &p2m) == 0);
  ASSERT((p4k & (NV_PAGE_4K - 1)) == 0);
  ASSERT((p64k & (NV_PAGE_64K - 1)) == 0);
  ASSERT((p2m & (NV_PAGE_2M - 1)) == 0);

  nv_vram_free(p64k, NV_PAGE_64K);
  nv_vram_free(p2m, NV_PAGE_2M);
  nv_vram_free(p4k, NV_PAGE_4K);
  ASSERT(nv_vram_used_bytes() == 0);

  /* Also validate 24 GiB (RTX 4090) and 32 GiB (RTX 5090) VRAM capacities. */
  const uint64_t caps[2] = { TEST_VRAM_SIZE_24G, TEST_VRAM_SIZE_32G };
  for (uint32_t i = 0; i < 2U; i++) {
    ASSERT(nv_vram_init(TEST_VRAM_BASE, caps[i]) == 0);
    ASSERT(nv_vram_total_bytes() == caps[i]);
    uint64_t b1 = 0, b2 = 0;
    ASSERT(nv_vram_alloc(TEST_VRAM_BLK_8G, NV_PAGE_2M, &b1) == 0);
    ASSERT(nv_vram_alloc(TEST_VRAM_BLK_8G, NV_PAGE_2M, &b2) == 0);
    ASSERT(b1 != b2 && (b1 & (NV_PAGE_2M - 1ULL)) == 0);
    nv_vram_free(b2, TEST_VRAM_BLK_8G);
    nv_vram_free(b1, TEST_VRAM_BLK_8G);
    ASSERT(nv_vram_used_bytes() == 0);
  }
  nv_vram_reset();

  /* Verify coherent GART sysmem allocator returns frames cleanly with 0 leaks. */
  int f_before = frame_free_count();
  struct nv_gart_bo sg;
  ASSERT(nv_gart_alloc(TEST_GART_SG_PAGES * NV_PAGE_4K, 0, &sg) == 0);
  ASSERT(sg.npages == TEST_GART_SG_PAGES);
  ASSERT(nv_gart_page_phys(&sg, 0) != 0);
  ASSERT(nv_gart_page_phys(&sg, TEST_GART_SG_PAGES - 1ULL) != 0);
  nv_gart_free(&sg);
  ASSERT(nv_gart_alloc(~0ULL, 0, &sg) == -ENOMEM);
  ASSERT(nv_gart_alloc((16ULL << 30) + NV_PAGE_4K, 0, &sg) == -ENOMEM);
  ASSERT(frame_free_count() == f_before);

  tests_run++;
}

/*
 * Invariant 2 (5-level GPU MMU + 64-bit semaphore/syncobj lifecycle):
 *   - MMU: maps/unmaps 64 KiB and sparse ranges, then overwrites a 2 MiB window
 *     containing both a 4 KiB SPT leaf and a 64 KiB LPT leaf with a single
 *     2 MiB leaf; verifies interior offset lookup resolves through the 2 MiB
 *     leaf and all replaced child page tables are freed (zero frame leaks).
 *   - Binary syncobj: wait times out (-ETIME) before GPU release, succeeds
 *     after semaphore write + MSI wakeup, and returns the semaphore slot to the
 *     pool once both caller and syncobj table drop their references.
 *   - Timeline syncobj: eagerly retires 16 signaled timeline points and
 *     advances the queried high-water mark to 16.
 *   - Monotonic semaphore allocation (nv_sync_alloc_sem_seq): reusing a freed
 *     slot issues a strictly higher target (t2 > t1) and NEVER zeroes the
 *     underlying coherent memory word (still == t1).
 */
TEST(test_nv_kernel_mmu_and_sync) {
  int f_before = frame_free_count();

  struct nv_vmm vmm;
  ASSERT(nv_mmu_create_vmm(&vmm, 0, 1, 0, 0) == 0);
  ASSERT(nv_mmu_map_range(&vmm, TEST_MMU_VA_64K_SPAN,
                          TEST_MMU_64K_SPAN_PAGES * NV_PAGE_64K, NV_PAGE_64K,
                          NV_MEM_TARGET_VRAM, TEST_MMU_PA_VRAM_BASE,
                          0, 0, 0, 0, 0) == 0);
  ASSERT(nv_mmu_map_sparse(&vmm, TEST_MMU_VA_SPARSE, NV_PAGE_2M) == 0);
  ASSERT(nv_mmu_map_range(&vmm, TEST_MMU_VA_SPARSE + NV_PAGE_4K,
                          NV_PAGE_4K, NV_PAGE_4K, NV_MEM_TARGET_VRAM,
                          TEST_MMU_PA_VRAM_BASE, 0, 0, 0, 0, 0) == 0);
  {
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = -1;
    ASSERT(nv_mmu_lookup_pte(&vmm, TEST_MMU_VA_SPARSE + NV_PAGE_4K,
                             &lpte, &lpa, &lpg, &lsys) == 0);
    ASSERT(lpg == (uint32_t)NV_PAGE_4K && lpa == TEST_MMU_PA_VRAM_BASE);
    EXPECT_EQ(nv_mmu_lookup_pte(&vmm, TEST_MMU_VA_SPARSE,
                                &lpte, &lpa, &lpg, &lsys), -ENOENT);
    uint64_t pd3e = vmm.ops.read64(vmm.ops_ctx, vmm.pdb_phys, vmm.pdb_sysmem,
                                   (uint32_t)(((TEST_MMU_VA_SPARSE >> 47) & 0x3ULL) * 8U));
    uint64_t pd2e = vmm.ops.read64(vmm.ops_ctx, (pd3e & 0x000FFFFFFFFFFFF0ULL) << 4, 1,
                                   (uint32_t)(((TEST_MMU_VA_SPARSE >> 38) & 0x1FFULL) * 8U));
    uint64_t pd1e = vmm.ops.read64(vmm.ops_ctx, (pd2e & 0x000FFFFFFFFFFFF0ULL) << 4, 1,
                                   (uint32_t)(((TEST_MMU_VA_SPARSE >> 29) & 0x1FFULL) * 8U));
    uint32_t pd0_off = (uint32_t)(((TEST_MMU_VA_SPARSE >> 21) & 0xFFULL) * 16U);
    uint64_t pd0_p = (pd1e & 0x000FFFFFFFFFFFF0ULL) << 4;
    uint64_t w0 = vmm.ops.read64(vmm.ops_ctx, pd0_p, 1, pd0_off + 0U);
    uint64_t w1 = vmm.ops.read64(vmm.ops_ctx, pd0_p, 1, pd0_off + 8U);
    ASSERT(w0 == 0ULL && !(w1 & 1ULL) && (w1 & 6ULL) != 0ULL);
    uint64_t sib = vmm.ops.read64(vmm.ops_ctx, (w1 & 0x000FFFFFFFFFFFF0ULL) << 4, 1, 0U);
    ASSERT(sib == NV_MMU_PTE_VOL && !(sib & NV_MMU_PTE_VALID));
  }
  ASSERT(nv_mmu_unmap_range(&vmm, TEST_MMU_VA_SPARSE, NV_PAGE_2M) == 0);
  ASSERT(nv_mmu_unmap_range(&vmm, TEST_MMU_VA_64K_SPAN,
                            TEST_MMU_64K_SPAN_PAGES * NV_PAGE_64K) == 0);
  /*
   * Overwriting an existing mixed 4K (SPT) + 64K (LPT) span with a 2M leaf
   * must reclaim both child tables (checked by frame_free_count() == f_before)
   * and translate interior offsets across the entire 2M page.
   */
  ASSERT(nv_mmu_map_range(&vmm, TEST_MMU_VA_2M_OVERWRITE, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_VRAM, TEST_MMU_PA_VRAM_BASE,
                          0, 0, 0, 0, 0) == 0);
  ASSERT(nv_mmu_map_range(&vmm, TEST_MMU_VA_2M_OVERWRITE + NV_PAGE_64K,
                          NV_PAGE_64K, NV_PAGE_64K,
                          NV_MEM_TARGET_VRAM, TEST_MMU_PA_VRAM_BASE + NV_PAGE_64K,
                          0, 0, 0, 0, 0) == 0);
  ASSERT(nv_mmu_map_range(&vmm, TEST_MMU_VA_2M_OVERWRITE, NV_PAGE_2M, NV_PAGE_2M,
                          NV_MEM_TARGET_VRAM, TEST_MMU_PA_2M_OVERWRITE,
                          0, 0, 0, 0, 0) == 0);
  {
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = 0;
    ASSERT(nv_mmu_lookup_pte(&vmm, TEST_MMU_VA_2M_OVERWRITE + TEST_MMU_2M_PROBE_OFFSET,
                             &lpte, &lpa, &lpg, &lsys) == 0);
    ASSERT(lpg == (uint32_t)NV_PAGE_2M);
    ASSERT(lpa == TEST_MMU_PA_2M_OVERWRITE + TEST_MMU_2M_PROBE_OFFSET);
  }
  ASSERT(nv_mmu_unmap_range(&vmm, TEST_MMU_VA_2M_OVERWRITE, NV_PAGE_2M) == 0);
  {
    uint64_t psys = nv_mmu_encode_pte_ver(NV_MMU_VER2, TEST_MMU_PA_VRAM_BASE,
                                          NV_MEM_TARGET_SYSMEM, 0U, 0, 0);
    uint64_t pcch = nv_mmu_encode_pte_ver(NV_MMU_VER2, TEST_MMU_PA_VRAM_BASE,
                                          NV_MEM_TARGET_SYSMEM_CACHED, 0U, 0, 0);
    ASSERT((psys & (NV_MMU_PTE_SYS_COH | NV_MMU_PTE_VOL)) ==
           (NV_MMU_PTE_SYS_COH | NV_MMU_PTE_VOL));
    ASSERT((pcch & NV_MMU_PTE_SYS_COH) == NV_MMU_PTE_SYS_COH);
    ASSERT(!(pcch & NV_MMU_PTE_VOL));
  }
  nv_mmu_destroy_vmm(&vmm);
  ASSERT(frame_free_count() == f_before);

  /* Coherent binary semaphore + syncobj wait/signal + slot reuse check. */
  ASSERT(nv_sync_init() == 0);
  uint64_t sva = 0;
  uint32_t slot = 0;
  ASSERT(nv_sync_alloc_sem_slot(&sva, &slot) == 0);
  struct nv_syncobj_table *tbl = nv_syncobj_table_create();
  ASSERT(tbl != 0);
  uint32_t h = 0;
  ASSERT(nv_sync_ioctl_create(tbl, 0, &h) == 0);
  ASSERT(nv_sync_attach_fence(tbl, h, 0, slot, TEST_BIN_SEM_TARGET) == 0);
  EXPECT_EQ(nv_sync_ioctl_wait(0, tbl, &h, 0, 1, 0, 0, 0, 0), -ETIME);
  nv_sync_write_sem(slot, TEST_BIN_SEM_TARGET);
  nv_sync_on_msi_irq();
  EXPECT_EQ(nv_sync_ioctl_wait(0, tbl, &h, 0, 1, 0, 0, 0, 0), 0);
  nv_sync_free_sem_slot(slot);
  nv_syncobj_table_destroy(tbl);
  {
    uint64_t sva2 = 0;
    uint32_t slot2 = 0;
    ASSERT(nv_sync_alloc_sem_slot(&sva2, &slot2) == 0);
    ASSERT(slot2 == slot);
    nv_sync_free_sem_slot(slot2);
  }

  /* Verify eager timeline fence retirement across many signaled points. */
  {
    struct nv_syncobj_table *tl_tbl = nv_syncobj_table_create();
    ASSERT(tl_tbl != 0);
    uint32_t th = 0;
    ASSERT(nv_sync_ioctl_create(tl_tbl, 0, &th) == 0);
    for (uint64_t pt = 1; pt <= TEST_TL_RETIRE_POINTS; pt++) {
      uint64_t pva = 0;
      uint32_t pslot = 0;
      ASSERT(nv_sync_alloc_sem_slot(&pva, &pslot) == 0);
      ASSERT(nv_sync_attach_fence(tl_tbl, th, pt, pslot, TEST_TL_SEM_TARGET) == 0);
      nv_sync_free_sem_slot(pslot);
      nv_sync_write_sem(pslot, TEST_TL_SEM_TARGET);
    }
    uint64_t qpt = 0;
    ASSERT(nv_sync_ioctl_query(tl_tbl, &th, &qpt, 1, 0) == 0);
    ASSERT(qpt == TEST_TL_RETIRE_POINTS);
    nv_syncobj_table_destroy(tl_tbl);
  }

  /* Verify monotonic sem_seq never resets g_sem_virt[slot] to 0 on reuse. */
  {
    uint64_t sva_m = 0, t1 = 0, t2 = 0;
    uint32_t s1 = 0, s2 = 0;
    ASSERT(nv_sync_alloc_sem_seq(&sva_m, &s1, &t1) == 0);
    ASSERT(t1 >= 1ULL);
    nv_sync_write_sem(s1, t1);
    nv_sync_free_sem_slot(s1);
    ASSERT(nv_sync_alloc_sem_seq(&sva_m, &s2, &t2) == 0);
    ASSERT(s2 == s1);
    ASSERT(t2 > t1);
    ASSERT(nv_sync_read_sem(s2) == t1);
    nv_sync_free_sem_slot(s2);
  }

  /* Verify batched EXEC wait resolution and shared-fence transfer_ref attach. */
  {
    static constexpr uint32_t TEST_BAD_HANDLE = 999U;
    static constexpr uint64_t TEST_BATCH_PT   = 9ULL;
    struct nv_syncobj_table *bt = nv_syncobj_table_create();
    ASSERT(bt != 0);
    uint32_t hsig = 0, hb = 0, ht = 0, hemp = 0;
    ASSERT(nv_sync_ioctl_create(bt, NV_DRM_SYNCOBJ_CREATE_SIGNALED, &hsig) == 0);
    ASSERT(nv_sync_ioctl_create(bt, 0, &hb) == 0);
    ASSERT(nv_sync_ioctl_create(bt, 0, &ht) == 0);
    ASSERT(nv_sync_ioctl_create(bt, 0, &hemp) == 0);

    uint64_t eva = 0, etgt = 0;
    uint32_t eslot = 0;
    ASSERT(nv_sync_alloc_sem_seq(&eva, &eslot, &etgt) == 0);
    uint32_t bad_h[2] = {hb, TEST_BAD_HANDLE};
    uint64_t bad_p[2] = {0ULL, 0ULL};
    EXPECT_EQ(nv_sync_attach_fences_batch(bt, bad_h, bad_p, 2U, eslot, etgt, 1), -ENOENT);

    uint64_t bva = 0, btgt = 0;
    uint32_t bslot = 0;
    ASSERT(nv_sync_alloc_sem_seq(&bva, &bslot, &btgt) == 0);
    ASSERT(bslot == eslot);
    uint32_t oh[2] = {hb, ht};
    uint64_t op[2] = {0ULL, TEST_BATCH_PT};
    ASSERT(nv_sync_attach_fences_batch(bt, oh, op, 2U, bslot, btgt, 1) == 0);

    uint32_t wh[3] = {hsig, hb, ht};
    uint64_t wp[3] = {0ULL, 0ULL, TEST_BATCH_PT};
    uint64_t ovas[4] = {0}, ovals[4] = {0};
    uint32_t ocnt = 0;
    int all_hw = 0;
    ASSERT(nv_sync_get_wait_sems_batch(bt, wh, wp, 3U, ovas, ovals, 4U, &ocnt, &all_hw) == 0);
    ASSERT(all_hw == 1 && ocnt == 1U);
    ASSERT(ovas[0] == bva && ovals[0] == btgt);

    uint32_t swh[2] = {hb, hemp};
    uint64_t swp[2] = {0ULL, 0ULL};
    ASSERT(nv_sync_get_wait_sems_batch(bt, swh, swp, 2U, ovas, ovals, 4U, &ocnt, &all_hw) == 0);
    ASSERT(all_hw == 0 && ocnt == 0U);

    nv_sync_write_sem(bslot, btgt);
    EXPECT_EQ(nv_sync_ioctl_wait(0, bt, &hb, 0, 1, 0, 0, 0, 0), 0);
    uint64_t qpt = 0;
    ASSERT(nv_sync_ioctl_query(bt, &ht, &qpt, 1, 0) == 0);
    ASSERT(qpt == TEST_BATCH_PT);

    /* Multi-queue out-of-order timeline wait & SW signal ordering check. */
    uint32_t hmq = 0, hmb = 0;
    ASSERT(nv_sync_ioctl_create(bt, 0, &hmq) == 0);
    ASSERT(nv_sync_ioctl_create(bt, 0, &hmb) == 0);
    uint64_t mva1 = 0, mtgt1 = 0, mva2 = 0, mtgt2 = 0;
    uint32_t msl1 = 0, msl2 = 0;
    ASSERT(nv_sync_alloc_sem_seq(&mva1, &msl1, &mtgt1) == 0);
    ASSERT(nv_sync_alloc_sem_seq(&mva2, &msl2, &mtgt2) == 0);
    uint64_t p1 = 10ULL, p2 = 11ULL, p3 = 12ULL;
    ASSERT(nv_sync_attach_fences_batch(bt, &hmq, &p1, 1U, msl1, mtgt1, 1) == 0);
    ASSERT(nv_sync_attach_fences_batch(bt, &hmq, &p2, 1U, msl2, mtgt2, 1) == 0);
    ASSERT(nv_sync_ioctl_signal(bt, &hmq, &p3, 1) == 0);
    nv_sync_write_sem(msl2, mtgt2);
    ASSERT(nv_sync_ioctl_query(bt, &hmq, &qpt, 1, 0) == 0);
    ASSERT(qpt == 0ULL);
    EXPECT_EQ(nv_sync_ioctl_wait(0, bt, &hmq, &p3, 1, 0, 0, 1, 0), -ETIME);
    ASSERT(nv_sync_get_wait_sems_batch(bt, &hmq, &p3, 1U, ovas, ovals, 4U, &ocnt, &all_hw) == 0);
    ASSERT(all_hw == 1 && ocnt == 1U && ovas[0] == mva1 && ovals[0] == mtgt1);
    ASSERT(nv_sync_ioctl_transfer(bt, hmq, p3, hmb, 0, 0) == 0);
    EXPECT_EQ(nv_sync_ioctl_wait(0, bt, &hmb, 0, 1, 0, 0, 0, 0), -ETIME);
    nv_sync_write_sem(msl1, mtgt1);
    EXPECT_EQ(nv_sync_ioctl_wait(0, bt, &hmb, 0, 1, 0, 0, 0, 0), 0);
    ASSERT(nv_sync_ioctl_query(bt, &hmq, &qpt, 1, 0) == 0);
    ASSERT(qpt == p3);

    nv_syncobj_table_destroy(bt);

    uint64_t bva2 = 0, btgt2 = 0;
    uint32_t bslot2 = 0;
    ASSERT(nv_sync_alloc_sem_seq(&bva2, &bslot2, &btgt2) == 0);
    ASSERT(bslot2 == bslot && btgt2 > btgt);
    nv_sync_free_sem_slot(bslot2);
  }

  tests_run++;
}

/*
 * Invariant 3 (6-level 57-bit Blackwell/Hopper MMU VER3):
 *   - Encodes unshifted PDE/PTE physical addresses, VER3 PCF, and KIND[11:8].
 *   - Maps/unmaps 64 KiB, 4 KiB, sparse, and 2 MiB pages at high 57-bit VAs
 *     spanning PD4[1] (bit 56) and PD3[256] (bit 55, above VER2's 49-bit limit).
 *   - Overwriting a mixed 4K (SPT) + 64K (LPT) slot with a 2 MiB leaf frees
 *     both child tables, and nv_mmu_destroy_vmm() reclaims every frame.
 */
TEST(test_nv_kernel_mmu_ver3) {
  int f_before = frame_free_count();

  struct nv_vmm vmm;
  ASSERT(nv_mmu_create_vmm_ver(&vmm, 0, 1, 0, 1, NV_MMU_VER3, 0, 0) == 0);
  ASSERT(vmm.mmu_ver == NV_MMU_VER3);

  ASSERT(nv_mmu_map_range(&vmm, TEST_MMU_VER3_VA_PD4_HI,
                          TEST_MMU_64K_SPAN_PAGES * NV_PAGE_64K, NV_PAGE_64K,
                          NV_MEM_TARGET_VRAM, TEST_MMU_VER3_PA_HI_VRAM,
                          0, 0, TEST_MMU_KIND_GENERIC, 0, 0) == 0);
  ASSERT(nv_mmu_map_sparse(&vmm, TEST_MMU_VER3_VA_SPARSE, NV_PAGE_2M) == 0);

  {
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = -1;
    ASSERT(nv_mmu_lookup_pte(&vmm, TEST_MMU_VER3_VA_PD4_HI + NV_PAGE_64K,
                             &lpte, &lpa, &lpg, &lsys) == 0);
    ASSERT(lpg == (uint32_t)NV_PAGE_64K);
    ASSERT(lpa == TEST_MMU_VER3_PA_HI_VRAM + NV_PAGE_64K);
    ASSERT(lsys == 0);
    ASSERT(((lpte >> NV_MMU_VER3_PTE_KIND_SHIFT) & NV_MMU_VER3_PTE_KIND_MASK) ==
           TEST_MMU_KIND_GENERIC);
  }

  /* Overwrite mixed 4K + 64K at PD3[256] with 2 MiB leaf -> zero leaked frames */
  ASSERT(nv_mmu_map_range(&vmm, TEST_MMU_VER3_VA_PD3_HI, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_VRAM, TEST_MMU_PA_VRAM_BASE,
                          0, 0, 0, 0, 0) == 0);
  ASSERT(nv_mmu_map_range(&vmm, TEST_MMU_VER3_VA_PD3_HI + NV_PAGE_64K,
                          NV_PAGE_64K, NV_PAGE_64K,
                          NV_MEM_TARGET_VRAM, TEST_MMU_PA_VRAM_BASE + NV_PAGE_64K,
                          0, 0, TEST_MMU_KIND_GENERIC, 0, 0) == 0);
  ASSERT(nv_mmu_map_range(&vmm, TEST_MMU_VER3_VA_PD3_HI, NV_PAGE_2M, NV_PAGE_2M,
                          NV_MEM_TARGET_VRAM, TEST_MMU_VER3_PA_HI_VRAM,
                          0, 0, TEST_MMU_KIND_GENERIC, 0, 0) == 0);
  {
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = -1;
    ASSERT(nv_mmu_lookup_pte(&vmm, TEST_MMU_VER3_VA_PD3_HI + TEST_MMU_2M_PROBE_OFFSET,
                             &lpte, &lpa, &lpg, &lsys) == 0);
    ASSERT(lpg == (uint32_t)NV_PAGE_2M);
    ASSERT(lpa == TEST_MMU_VER3_PA_HI_VRAM + TEST_MMU_2M_PROBE_OFFSET);
    ASSERT(lsys == 0);
  }

  ASSERT(nv_mmu_unmap_range(&vmm, TEST_MMU_VER3_VA_PD4_HI,
                            TEST_MMU_64K_SPAN_PAGES * NV_PAGE_64K) == 0);
  ASSERT(nv_mmu_unmap_range(&vmm, TEST_MMU_VER3_VA_PD3_HI, NV_PAGE_2M) == 0);
  /* Mapping 4 KiB over a 2 MiB sparse PD0 clears word0 and preserves sparse PTEs on sibling slots. */
  ASSERT(nv_mmu_map_range(&vmm, TEST_MMU_VER3_VA_SPARSE + NV_PAGE_4K,
                          NV_PAGE_4K, NV_PAGE_4K, NV_MEM_TARGET_VRAM,
                          TEST_MMU_PA_VRAM_BASE, 0, 0,
                          TEST_MMU_KIND_GENERIC, 0, 0) == 0);
  {
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = -1;
    ASSERT(nv_mmu_lookup_pte(&vmm, TEST_MMU_VER3_VA_SPARSE + NV_PAGE_4K,
                             &lpte, &lpa, &lpg, &lsys) == 0);
    ASSERT(lpg == (uint32_t)NV_PAGE_4K && lpa == TEST_MMU_PA_VRAM_BASE);
    EXPECT_EQ(nv_mmu_lookup_pte(&vmm, TEST_MMU_VER3_VA_SPARSE,
                                &lpte, &lpa, &lpg, &lsys), -ENOENT);
    uint64_t pd4e = vmm.ops.read64(vmm.ops_ctx, vmm.pdb_phys, vmm.pdb_sysmem,
                                   (uint32_t)(((TEST_MMU_VER3_VA_SPARSE >> 56) & 0x1ULL) * 8U));
    uint64_t pd3e = vmm.ops.read64(vmm.ops_ctx, pd4e & NV_MMU_VER3_ADDR_MASK, 1,
                                   (uint32_t)(((TEST_MMU_VER3_VA_SPARSE >> 47) & 0x1FFULL) * 8U));
    uint64_t pd2e = vmm.ops.read64(vmm.ops_ctx, pd3e & NV_MMU_VER3_ADDR_MASK, 1,
                                   (uint32_t)(((TEST_MMU_VER3_VA_SPARSE >> 38) & 0x1FFULL) * 8U));
    uint64_t pd1e = vmm.ops.read64(vmm.ops_ctx, pd2e & NV_MMU_VER3_ADDR_MASK, 1,
                                   (uint32_t)(((TEST_MMU_VER3_VA_SPARSE >> 29) & 0x1FFULL) * 8U));
    uint32_t pd0_off = (uint32_t)(((TEST_MMU_VER3_VA_SPARSE >> 21) & 0xFFULL) * 16U);
    uint64_t pd0_p = pd1e & NV_MMU_VER3_ADDR_MASK;
    uint64_t w0 = vmm.ops.read64(vmm.ops_ctx, pd0_p, 1, pd0_off + 0U);
    uint64_t w1 = vmm.ops.read64(vmm.ops_ctx, pd0_p, 1, pd0_off + 8U);
    ASSERT(w0 == 0ULL && !(w1 & 1ULL) && (w1 & 6ULL) != 0ULL);
    uint64_t sib = vmm.ops.read64(vmm.ops_ctx, w1 & NV_MMU_VER3_ADDR_MASK, 1, 0U);
    ASSERT(sib == NV_MMU_VER3_PTE_PCF_SPARSE && !(sib & NV_MMU_PTE_VALID));
  }
  ASSERT(nv_mmu_unmap_range(&vmm, TEST_MMU_VER3_VA_SPARSE, NV_PAGE_2M) == 0);

  /* Mapping 64 KiB over a 2 MiB sparse PD0 splits into LPT preserving sibling sparse entries. */
  {
    const uint64_t va_sp64 = TEST_MMU_VER3_VA_SPARSE + NV_PAGE_2M;
    ASSERT(nv_mmu_map_sparse(&vmm, va_sp64, NV_PAGE_2M) == 0);
    ASSERT(nv_mmu_map_range(&vmm, va_sp64 + NV_PAGE_64K,
                            NV_PAGE_64K, NV_PAGE_64K, NV_MEM_TARGET_VRAM,
                            TEST_MMU_PA_VRAM_BASE, 0, 0,
                            TEST_MMU_KIND_GENERIC, 0, 0) == 0);
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = -1;
    ASSERT(nv_mmu_lookup_pte(&vmm, va_sp64 + NV_PAGE_64K,
                             &lpte, &lpa, &lpg, &lsys) == 0);
    ASSERT(lpg == (uint32_t)NV_PAGE_64K && lpa == TEST_MMU_PA_VRAM_BASE);
    EXPECT_EQ(nv_mmu_lookup_pte(&vmm, va_sp64,
                                &lpte, &lpa, &lpg, &lsys), -ENOENT);
    uint64_t pd4e = vmm.ops.read64(vmm.ops_ctx, vmm.pdb_phys, vmm.pdb_sysmem,
                                   (uint32_t)(((va_sp64 >> 56) & 0x1ULL) * 8U));
    uint64_t pd3e = vmm.ops.read64(vmm.ops_ctx, pd4e & NV_MMU_VER3_ADDR_MASK, 1,
                                   (uint32_t)(((va_sp64 >> 47) & 0x1FFULL) * 8U));
    uint64_t pd2e = vmm.ops.read64(vmm.ops_ctx, pd3e & NV_MMU_VER3_ADDR_MASK, 1,
                                   (uint32_t)(((va_sp64 >> 38) & 0x1FFULL) * 8U));
    uint64_t pd1e = vmm.ops.read64(vmm.ops_ctx, pd2e & NV_MMU_VER3_ADDR_MASK, 1,
                                   (uint32_t)(((va_sp64 >> 29) & 0x1FFULL) * 8U));
    uint32_t pd0_off = (uint32_t)(((va_sp64 >> 21) & 0xFFULL) * 16U);
    uint64_t w0 = vmm.ops.read64(vmm.ops_ctx, pd1e & NV_MMU_VER3_ADDR_MASK, 1, pd0_off + 0U);
    ASSERT(!(w0 & 1ULL) && (w0 & 6ULL) != 0ULL);
    uint64_t sib = vmm.ops.read64(vmm.ops_ctx, w0 & NV_MMU_VER3_ADDR_BIG_MASK, 1, 0U);
    ASSERT(sib == NV_MMU_VER3_PTE_PCF_SPARSE && !(sib & NV_MMU_PTE_VALID));
    ASSERT(nv_mmu_unmap_range(&vmm, va_sp64, NV_PAGE_2M) == 0);
  }

  /* High ReBAR BAR1 128 MiB 2M span (PD1[63]) maps, translates, and unmaps cleanly. */
  ASSERT(nv_mmu_map_range(&vmm, TEST_BAR1_REBAR_128M_VA, TEST_BAR1_REBAR_128M_SZ,
                          NV_PAGE_2M, NV_MEM_TARGET_VRAM, TEST_MMU_VER3_PA_HI_VRAM,
                          0, 0, TEST_MMU_KIND_GENERIC, 0, 0) == 0);
  {
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = -1;
    ASSERT(nv_mmu_lookup_pte(&vmm, TEST_BAR1_REBAR_128M_VA + TEST_MMU_2M_PROBE_OFFSET,
                             &lpte, &lpa, &lpg, &lsys) == 0);
    ASSERT(lpg == (uint32_t)NV_PAGE_2M);
    ASSERT(lpa == TEST_MMU_VER3_PA_HI_VRAM + TEST_MMU_2M_PROBE_OFFSET);
  }
  ASSERT(nv_mmu_unmap_range(&vmm, TEST_BAR1_REBAR_128M_VA, TEST_BAR1_REBAR_128M_SZ) == 0);
  ASSERT(nv_bar1_managed_bytes() == TEST_BAR1_DEFAULT_BYTES);

  nv_mmu_destroy_vmm(&vmm);
  ASSERT(frame_free_count() == f_before);

  tests_run++;
}

extern int nv_drm_test_prime_roundtrip(void);
extern int nv_drm_test_ia32_mmap_bounds(void);
extern int nv_drm_test_large_bo_vm_bind(void);
extern int nv_drm_test_client_pool(void);
extern int nv_drm_test_vmb_hist_and_drain(void);

TEST(test_nv_rtx6000_ada_and_prime) {
  /* RTX 6000 Ada (10de:26b1) 48 GiB non-ECC and ECC LOCAL_MEM_RANGE decoding.
   * scale=10 (1 GiB step), mag=48 -> 48 GiB; ECC bit 30 -> 48 * 15 / 16 = 45 GiB. */
  uint32_t reg_48g     = (48U << 4) | 10U;
  uint32_t reg_48g_ecc = reg_48g | (1U << 30);
  uint32_t reg_24g     = (24U << 4) | 10U;
  uint32_t reg_32g     = (32U << 4) | 10U;
  ASSERT(nv_decode_local_mem_range(reg_48g) == (48ULL << 30));
  ASSERT(nv_decode_local_mem_range(reg_48g_ecc) == (45ULL << 30));
  ASSERT(nv_decode_local_mem_range(reg_24g) == (24ULL << 30));
  ASSERT(nv_decode_local_mem_range(reg_32g) == (32ULL << 30));
  ASSERT(nv_decode_local_mem_range(0U) == 0ULL);

  /* PRIME/DMA-BUF export, cross-client import, lseek size & refcount lifecycle. */
  EXPECT_EQ(nv_drm_test_prime_roundtrip(), 0);
  /* IA-32 & 64-bit compat VA bounds for DRM GART BO and BAR1 VRAM mmap. */
  EXPECT_EQ(nv_drm_test_ia32_mmap_bounds(), 0);
  /* 3.984 GiB (0xFF000000) & 4 GiB VRAM BO alloc + VM_BIND + unmap lifecycle. */
  EXPECT_EQ(nv_drm_test_large_bo_vm_bind(), 0);
  /* 128-client DRM pool + lazy 4 KiB GEM handle page lifecycle. */
  EXPECT_EQ(nv_drm_test_client_pool(), 0);
  tests_run++;
}

/*
 * Invariant 5 (Mixed-page-size & sparse splitting on VER2 Ada + VER3 Blackwell):
 *   - 2 MiB sparse -> 64 KiB tile bind -> 4 KiB bind inside a sparse LPT slot
 *     preserves all 15 sibling 4 KiB sparse PTEs (never downgrades to 0ULL).
 *   - 2 MiB valid leaf split by 64 KiB/4 KiB binds and partial unmaps preserves
 *     exact sibling physical addresses and returns every kernel frame on destroy.
 */
TEST(test_nv_kernel_mmu_mixed_splits) {
  static constexpr uint64_t VA_MIX_BASE = 0x3FFDC00000ULL;
  static constexpr uint64_t PA_BASE_A   = 0x100000000ULL;
  static constexpr uint64_t PA_BASE_B   = 0x200000000ULL;
  const int vers[2] = { NV_MMU_VER2, NV_MMU_VER3 };

  int f_before = frame_free_count();
  for (int vi = 0; vi < 2; vi++) {
    struct nv_vmm vmm;
    ASSERT(nv_mmu_create_vmm_ver(&vmm, 0, 1, 0, 1, vers[vi], 0, 0) == 0);

    uint64_t pte = 0, pa = 0;
    uint32_t pg = 0;
    int sys = -1, sp = -1;

    /* 2M sparse -> 64K valid slot 0 -> 4K valid inside sparse slot 1 (+0x1E000) */
    ASSERT(nv_mmu_map_sparse(&vmm, VA_MIX_BASE, NV_PAGE_2M) == 0);
    ASSERT(nv_mmu_map_range(&vmm, VA_MIX_BASE, NV_PAGE_64K, NV_PAGE_64K,
                            NV_MEM_TARGET_VRAM, PA_BASE_A, 0, 0,
                            TEST_MMU_KIND_GENERIC, 0, 0) == 0);
    ASSERT(nv_mmu_map_range(&vmm, VA_MIX_BASE + 0x1E000ULL, NV_PAGE_4K,
                            NV_PAGE_4K, NV_MEM_TARGET_VRAM, PA_BASE_B,
                            0, 0, TEST_MMU_KIND_GENERIC, 0, 0) == 0);
    EXPECT_EQ(nv_mmu_inspect_va(&vmm, VA_MIX_BASE + 0x1E000ULL,
                                &pte, &pa, &pg, &sys, &sp), 0);
    ASSERT(pg == (uint32_t)NV_PAGE_4K && pa == PA_BASE_B && sp == 0);
    EXPECT_EQ(nv_mmu_inspect_va(&vmm, VA_MIX_BASE + 0x10000ULL,
                                &pte, &pa, &pg, &sys, &sp), -ENOENT);
    ASSERT(pg == (uint32_t)NV_PAGE_4K && sp == 1);
    EXPECT_EQ(nv_mmu_inspect_va(&vmm, VA_MIX_BASE + 0x20000ULL,
                                &pte, &pa, &pg, &sys, &sp), -ENOENT);
    ASSERT(pg == (uint32_t)NV_PAGE_64K && sp == 1);

    /* 2M valid leaf -> partial 64K unmap -> partial 4K unmap preserves siblings */
    uint64_t va2 = VA_MIX_BASE + NV_PAGE_2M;
    ASSERT(nv_mmu_map_range(&vmm, va2, NV_PAGE_2M, NV_PAGE_2M,
                            NV_MEM_TARGET_VRAM, PA_BASE_A, 0, 0,
                            TEST_MMU_KIND_GENERIC, 1, 0) == 0);
    ASSERT(nv_mmu_unmap_range(&vmm, va2 + 0x20000ULL, NV_PAGE_64K) == 0);
    EXPECT_EQ(nv_mmu_inspect_va(&vmm, va2 + 0x20000ULL,
                                &pte, &pa, &pg, &sys, &sp), -ENOENT);
    ASSERT(sp == 0);
    ASSERT(nv_mmu_unmap_range(&vmm, va2 + 0x12000ULL, NV_PAGE_4K) == 0);
    EXPECT_EQ(nv_mmu_inspect_va(&vmm, va2 + 0x12000ULL,
                                &pte, &pa, &pg, &sys, &sp), -ENOENT);
    ASSERT(sp == 0);
    EXPECT_EQ(nv_mmu_inspect_va(&vmm, va2 + 0x11000ULL,
                                &pte, &pa, &pg, &sys, &sp), 0);
    ASSERT(pg == (uint32_t)NV_PAGE_4K && pa == PA_BASE_A + 0x11000ULL);

    nv_mmu_destroy_vmm(&vmm);
  }
  ASSERT(frame_free_count() == f_before);
  tests_run++;
}

/*
 * Invariant 6 (Sparse VA OP_UNMAP restoration, sysmem kind sanitization, and
 * coherent GART default):
 *   - Non-sparse OP_UNMAP inside an active OP_MAP|SPARSE region restores
 *     non-faulting sparse PTEs (never faulting 0ULL) while zeroing adjacent
 *     non-sparse subranges; OP_UNMAP|SPARSE clears PTEs and frees metadata.
 *   - Compressed PTE kinds (0x08..0x0E) map to uncompressed on sysmem GART
 *     and invalid kind 0x07 clamps to 0.
 *   - GART sysmem defaults to VOL=1 coherent (nv_gart_l2_cached_enabled()==0).
 */
TEST(test_nv_kernel_sparse_unmap_and_kind) {
  static constexpr uint64_t VA_SP_BASE = 0x3FE0000000ULL;
  static constexpr uint64_t PA_SP_TILE = 0x120000000ULL;
  static constexpr uint64_t SPAN_4M    = 2ULL * NV_PAGE_2M;
  const int vers[2] = { NV_MMU_VER2, NV_MMU_VER3 };

  EXPECT_EQ(nv_gart_l2_cached_enabled(), 0);
  EXPECT_EQ((int)nv_mmu_sanitize_kind(0x08U, 1), 0x08);
  EXPECT_EQ((int)nv_mmu_sanitize_kind(0x08U, 0), 0x06);
  EXPECT_EQ((int)nv_mmu_sanitize_kind(0x0AU, 0), 0x02);
  EXPECT_EQ((int)nv_mmu_sanitize_kind(0x07U, 1), 0x00);
  EXPECT_EQ((int)nv_mmu_sanitize_kind(0x0FU, 0), 0x00);

  int f_before = frame_free_count();
  for (int vi = 0; vi < 2; vi++) {
    struct nv_vmm vmm;
    ASSERT(nv_mmu_create_vmm_ver(&vmm, 0, 1, 0, 1, vers[vi], 0, 0) == 0);

    uint64_t pte = 0, pa = 0;
    uint32_t pg = 0;
    int sys = -1, sp = -1;

    ASSERT(nv_mmu_sparse_region_map(&vmm, VA_SP_BASE, SPAN_4M) == 0);
    ASSERT(nv_mmu_map_range(&vmm, VA_SP_BASE + NV_PAGE_64K, NV_PAGE_64K,
                            NV_PAGE_64K, NV_MEM_TARGET_VRAM, PA_SP_TILE, 0, 0,
                            TEST_MMU_KIND_GENERIC, 0, 0) == 0);
    ASSERT(nv_mmu_map_range(&vmm, VA_SP_BASE - NV_PAGE_64K, NV_PAGE_64K,
                            NV_PAGE_64K, NV_MEM_TARGET_VRAM,
                            PA_SP_TILE + NV_PAGE_64K, 0, 0, 0, 0, 0) == 0);

    /* Straddling non-sparse unmap: zero outside sparse region, sparse inside. */
    ASSERT(nv_mmu_unmap_preserve_sparse(&vmm, VA_SP_BASE - NV_PAGE_64K,
                                        3ULL * NV_PAGE_64K) == 0);
    EXPECT_EQ(nv_mmu_inspect_va(&vmm, VA_SP_BASE - NV_PAGE_64K,
                                &pte, &pa, &pg, &sys, &sp), -ENOENT);
    EXPECT_EQ(sp, 0);
    EXPECT_EQ(nv_mmu_inspect_va(&vmm, VA_SP_BASE + NV_PAGE_64K,
                                &pte, &pa, &pg, &sys, &sp), -ENOENT);
    EXPECT_EQ(sp, 1);

    /* Explicit OP_UNMAP|SPARSE removes sparse region and zeroes PTEs. */
    ASSERT(nv_mmu_sparse_region_unmap(&vmm, VA_SP_BASE, SPAN_4M) == 0);
    ASSERT(vmm.sparse_cnt == 0U && vmm.sparse_dir_phys == 0ULL);
    EXPECT_EQ(nv_mmu_inspect_va(&vmm, VA_SP_BASE + NV_PAGE_64K,
                                &pte, &pa, &pg, &sys, &sp), -ENOENT);
    EXPECT_EQ(sp, 0);

    nv_mmu_destroy_vmm(&vmm);
  }
  ASSERT(frame_free_count() == f_before);
  tests_run++;
}

/*
 * Invariant 7 (Synchronous VM_BIND OP_UNMAP drain & MMU fault telemetry):
 *   - nv_sync_free_sem_slot_seq() preserves monotonic target ceilings across
 *     multi-release channel semaphores even if the GPU never reached last_seq.
 *   - nv_mmu_query_sparse_near() returns sorted bracketing sparse intervals
 *     on both VER2 (Ada) and VER3 (Blackwell) with zero frame leaks.
 *   - VM_BIND history ring buffer wraps cleanly and nv_sync_wait_sems_parked()
 *     latches initial targets across NV_DRM_PARKED restarts (starvation-free).
 */
TEST(test_nv_kernel_drain_and_fault_diag) {
  ASSERT(nv_sync_init() == 0);

  /* Monotonic slot teardown ceiling (unreached last_seq). */
  uint64_t va1 = 0, t1 = 0, va2 = 0, t2 = 0;
  uint32_t s1 = 0, s2 = 0;
  ASSERT(nv_sync_alloc_sem_seq(&va1, &s1, &t1) == 0);
  nv_sync_write_sem(s1, t1 + 1ULL);
  nv_sync_free_sem_slot_seq(s1, t1 + 7ULL);
  ASSERT(nv_sync_alloc_sem_seq(&va2, &s2, &t2) == 0);
  ASSERT(s2 == s1 && t2 == t1 + 8ULL);
  nv_sync_free_sem_slot(s2);

  /* Sparse-interval bracketing query on VER2 & VER3. */
  static constexpr uint64_t VA_DIAG = 0x3E12000000ULL;
  static constexpr uint64_t STRIDE  = 2ULL * NV_PAGE_2M;
  static constexpr uint32_t N_INT   = 8U;
  static constexpr uint32_t Q_MAX   = 5U;
  const int vers[2] = { NV_MMU_VER2, NV_MMU_VER3 };
  int f_before = frame_free_count();
  for (int vi = 0; vi < 2; vi++) {
    struct nv_vmm vmm;
    ASSERT(nv_mmu_create_vmm_ver(&vmm, 0, 1, 0, 1, vers[vi], 0, 0) == 0);
    uint64_t starts[Q_MAX] = {0}, ends[Q_MAX] = {0};
    uint32_t total = 99U;
    ASSERT(nv_mmu_query_sparse_near(&vmm, VA_DIAG, starts, ends, Q_MAX, &total) == 0U);
    ASSERT(total == 0U);
    for (uint32_t i = 0; i < N_INT; i++)
      ASSERT(nv_mmu_sparse_region_map(&vmm, VA_DIAG + (uint64_t)i * STRIDE, NV_PAGE_2M) == 0);
    uint64_t probe = VA_DIAG + 4ULL * STRIDE + NV_PAGE_4K;
    ASSERT(nv_mmu_query_sparse_near(&vmm, probe, starts, ends, Q_MAX, &total) == Q_MAX);
    ASSERT(total == N_INT && starts[0] == VA_DIAG + 2ULL * STRIDE &&
           starts[2] <= probe && probe < ends[2] &&
           starts[4] == VA_DIAG + 6ULL * STRIDE);
    nv_mmu_destroy_vmm(&vmm);
  }
  ASSERT(frame_free_count() == f_before);

  /* Ring buffer wraparound + starvation-free parked drain restart test. */
  EXPECT_EQ(nv_drm_test_vmb_hist_and_drain(), 0);
  tests_run++;
}

void nv_core_test_suite(void) {
  uart_puts("\n--- Running NVIDIA M3/M4 Core Unit Tests ---\n");
  test_nv_kernel_vram_and_gart();
  test_nv_kernel_mmu_and_sync();
  test_nv_kernel_mmu_ver3();
  test_nv_rtx6000_ada_and_prime();
  test_nv_kernel_mmu_mixed_splits();
  test_nv_kernel_sparse_unmap_and_kind();
  test_nv_kernel_drain_and_fault_diag();
}

#endif /* KERNEL_MODE_UNIT_TEST */
#endif /* __x86_64__ */
