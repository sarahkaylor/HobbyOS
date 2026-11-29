/*
 * nv_core_test.c - Kernel unit test suite for HobbyOS AD102 VRAM buddy
 * allocator, GART sysmem BOs, 5-level GPU MMU, and 64-bit semaphore/syncobj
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
static constexpr uint64_t TEST_VRAM_SIZE_48G = 48ULL * TEST_GIB;
/* Exceeds NV_GART_INLINE_PAGES (16) to exercise the 2-level SG directory path. */
static constexpr uint64_t TEST_GART_SG_PAGES = 20ULL;

/* Synthetic 5-level GPU MMU test virtual/physical addresses. */
static constexpr uint64_t TEST_MMU_VA_64K_SPAN     = 0x40000000ULL;
static constexpr uint64_t TEST_MMU_64K_SPAN_PAGES  = 2ULL;
static constexpr uint64_t TEST_MMU_PA_VRAM_BASE    = 0x80000000ULL;
static constexpr uint64_t TEST_MMU_VA_SPARSE       = 0x80000000ULL;
static constexpr uint64_t TEST_MMU_VA_2M_OVERWRITE = 0x40200000ULL;
static constexpr uint64_t TEST_MMU_PA_2M_OVERWRITE = 0x80200000ULL;
static constexpr uint64_t TEST_MMU_2M_PROBE_OFFSET = 0x13000ULL;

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
  nv_vram_reset();

  /* Verify coherent GART sysmem allocator returns frames cleanly with 0 leaks. */
  int f_before = frame_free_count();
  struct nv_gart_bo sg;
  ASSERT(nv_gart_alloc(TEST_GART_SG_PAGES * NV_PAGE_4K, 0, &sg) == 0);
  ASSERT(sg.npages == TEST_GART_SG_PAGES);
  ASSERT(nv_gart_page_phys(&sg, 0) != 0);
  ASSERT(nv_gart_page_phys(&sg, TEST_GART_SG_PAGES - 1ULL) != 0);
  nv_gart_free(&sg);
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
  ASSERT(nv_mmu_map_sparse(&vmm, TEST_MMU_VA_SPARSE, NV_PAGE_64K) == 0);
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

  tests_run++;
}

void nv_core_test_suite(void) {
  uart_puts("\n--- Running NVIDIA M3/M4 Core Unit Tests ---\n");
  test_nv_kernel_vram_and_gart();
  test_nv_kernel_mmu_and_sync();
}

#endif /* KERNEL_MODE_UNIT_TEST */
#endif /* __x86_64__ */
