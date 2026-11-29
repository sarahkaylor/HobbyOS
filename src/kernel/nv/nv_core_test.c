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

TEST(test_nv_kernel_vram_and_gart) {
  /* Restore/reset VRAM buddy with synthetic 48 GiB span after tests. */
  ASSERT(nv_vram_init(0x20000000ULL, 48ULL << 30) == 0);
  ASSERT(nv_vram_total_bytes() == (48ULL << 30));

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
  ASSERT(nv_gart_alloc(20 * NV_PAGE_4K, 0, &sg) == 0);
  ASSERT(sg.npages == 20);
  ASSERT(nv_gart_page_phys(&sg, 0) != 0);
  ASSERT(nv_gart_page_phys(&sg, 19) != 0);
  nv_gart_free(&sg);
  ASSERT(frame_free_count() == f_before);

  tests_run++;
}

TEST(test_nv_kernel_mmu_and_sync) {
  int f_before = frame_free_count();

  struct nv_vmm vmm;
  ASSERT(nv_mmu_create_vmm(&vmm, 0, 1, 0, 0) == 0);
  ASSERT(nv_mmu_map_range(&vmm, 0x40000000ULL, 2 * NV_PAGE_64K, NV_PAGE_64K,
                          NV_MEM_TARGET_VRAM, 0x80000000ULL, 0, 0, 0, 0, 0) == 0);
  ASSERT(nv_mmu_map_sparse(&vmm, 0x80000000ULL, NV_PAGE_64K) == 0);
  ASSERT(nv_mmu_unmap_range(&vmm, 0x40000000ULL, 2 * NV_PAGE_64K) == 0);
  /* A 2M leaf over an existing 4K/64K span must free the old SPT/LPT (no
     page-table leak) and translate the whole span as one 2M page. */
  ASSERT(nv_mmu_map_range(&vmm, 0x40200000ULL, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_VRAM, 0x80000000ULL, 0, 0, 0, 0, 0) == 0);
  ASSERT(nv_mmu_map_range(&vmm, 0x40210000ULL, NV_PAGE_64K, NV_PAGE_64K,
                          NV_MEM_TARGET_VRAM, 0x80010000ULL, 0, 0, 0, 0, 0) == 0);
  ASSERT(nv_mmu_map_range(&vmm, 0x40200000ULL, NV_PAGE_2M, NV_PAGE_2M,
                          NV_MEM_TARGET_VRAM, 0x80200000ULL, 0, 0, 0, 0, 0) == 0);
  {
    uint64_t lpte = 0, lpa = 0;
    uint32_t lpg = 0;
    int lsys = 0;
    ASSERT(nv_mmu_lookup_pte(&vmm, 0x40213000ULL, &lpte, &lpa, &lpg, &lsys) == 0);
    ASSERT(lpg == (uint32_t)NV_PAGE_2M);
    ASSERT(lpa == 0x80213000ULL);
  }
  ASSERT(nv_mmu_unmap_range(&vmm, 0x40200000ULL, NV_PAGE_2M) == 0);
  nv_mmu_destroy_vmm(&vmm);
  ASSERT(frame_free_count() == f_before);

  /* Coherent semaphore + syncobj test */
  ASSERT(nv_sync_init() == 0);
  uint64_t sva = 0;
  uint32_t slot = 0;
  ASSERT(nv_sync_alloc_sem_slot(&sva, &slot) == 0);
  struct nv_syncobj_table *tbl = nv_syncobj_table_create();
  ASSERT(tbl != 0);
  uint32_t h = 0;
  ASSERT(nv_sync_ioctl_create(tbl, 0, &h) == 0);
  ASSERT(nv_sync_attach_fence(tbl, h, 0, slot, 77ULL) == 0);
  EXPECT_EQ(nv_sync_ioctl_wait(0, tbl, &h, 0, 1, 0, 0, 0, 0), -ETIME);
  nv_sync_write_sem(slot, 77ULL);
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
    for (uint64_t pt = 1; pt <= 16; pt++) {
      uint64_t pva = 0;
      uint32_t pslot = 0;
      ASSERT(nv_sync_alloc_sem_slot(&pva, &pslot) == 0);
      ASSERT(nv_sync_attach_fence(tl_tbl, th, pt, pslot, 1ULL) == 0);
      nv_sync_free_sem_slot(pslot);
      nv_sync_write_sem(pslot, 1ULL);
    }
    uint64_t qpt = 0;
    ASSERT(nv_sync_ioctl_query(tl_tbl, &th, &qpt, 1, 0) == 0);
    ASSERT(qpt == 16ULL);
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
