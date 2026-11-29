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

#define HOST_MAX_FRAMES 512
static uint8_t host_frames[HOST_MAX_FRAMES][4096] __attribute__((aligned(4096)));
static uint8_t host_frame_used[HOST_MAX_FRAMES];
static int host_live_frames = 0;
static int host_tlb_flushes = 0;

uint64_t nv_host_frame_alloc_zeroed(void) {
  for (int i = 1; i < HOST_MAX_FRAMES; i++) {
    if (!host_frame_used[i]) {
      host_frame_used[i] = 1;
      host_live_frames++;
      memset(host_frames[i], 0, 4096);
      return (uint64_t)i << 12;
    }
  }
  return 0;
}

void nv_host_frame_free(uint64_t phys) {
  uint64_t idx = phys >> 12;
  assert(idx > 0 && idx < HOST_MAX_FRAMES);
  assert(host_frame_used[idx] == 1);
  host_frame_used[idx] = 0;
  host_live_frames--;
}

void *nv_host_phys_to_virt(uint64_t phys) {
  uint64_t idx = phys >> 12;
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
          memset(host_frames[start + k], 0, 4096);
        }
        return (uint64_t)start << 12;
      }
    } else {
      run = 0;
    }
  }
  return 0;
}

uint64_t nv_host_frame_free_bytes(void) {
  return (uint64_t)(HOST_MAX_FRAMES - 1 - host_live_frames) * 4096ULL;
}

void nv_mmu_hw_flush_pdb(uint64_t pdb_phys, int is_sysmem, int is_bar) {
  (void)pdb_phys;
  (void)is_sysmem;
  (void)is_bar;
  host_tlb_flushes++;
}

/* ---- Test 1: 48 GiB VRAM Buddy Allocator -------------------------------- */
static void test_vram_buddy_48g(void) {
  const uint64_t BASE = 0x10000000ULL;
  const uint64_t SIZE = 48ULL << 30; /* 48 GiB RTX 6000 Ada */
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
  assert(nv_vram_alloc(3 * NV_PAGE_64K, NV_PAGE_64K, &pexact) == 0);
  assert((pexact & (NV_PAGE_64K - 1)) == 0);

  /* Allocate 16 GiB block */
  assert(nv_vram_alloc(16ULL << 30, NV_PAGE_2M, &big) == 0);
  assert((big & (NV_PAGE_2M - 1)) == 0);

  uint64_t expected_used = NV_PAGE_4K + NV_PAGE_64K + NV_PAGE_2M +
                           (3 * NV_PAGE_64K) + (16ULL << 30);
  assert(nv_vram_used_bytes() == expected_used);
  assert(nv_vram_free_bytes() == SIZE - expected_used);

  /* Free in scrambled order and verify full coalescing */
  nv_vram_free(p2m, NV_PAGE_2M);
  nv_vram_free(p4k, NV_PAGE_4K);
  nv_vram_free(big, 16ULL << 30);
  nv_vram_free(pexact, 3 * NV_PAGE_64K);
  nv_vram_free(p64k, NV_PAGE_64K);
  assert(nv_vram_free_bytes() == SIZE);
  assert(nv_vram_used_bytes() == 0);

  /* Also verify GART contig & scatter-gather > 16 pages with zero frame leaks */
  int gart_start = host_live_frames;
  struct nv_gart_bo sg;
  assert(nv_gart_alloc(20 * NV_PAGE_4K, 0, &sg) == 0);
  assert(sg.npages == 20);
  assert(nv_gart_page_phys(&sg, 0) != 0);
  assert(nv_gart_page_phys(&sg, 19) != 0);
  nv_gart_free(&sg);
  assert(host_live_frames == gart_start);

  /* Verify coalesced 16 GiB * 2 works simultaneously */
  uint64_t b1 = 0, b2 = 0;
  assert(nv_vram_alloc(16ULL << 30, NV_PAGE_2M, &b1) == 0);
  assert(nv_vram_alloc(16ULL << 30, NV_PAGE_2M, &b2) == 0);
  assert(b1 != b2);
  nv_vram_free(b1, 16ULL << 30);
  nv_vram_free(b2, 16ULL << 30);

  /* Ensure offset 0 is never handed out when base==0. */
  assert(nv_vram_init(0ULL, 1ULL << 20) == 0);
  assert(nv_vram_total_bytes() == (1ULL << 20) - (64ULL << 10));
  uint64_t nz = 0;
  assert(nv_vram_alloc(NV_PAGE_4K, NV_PAGE_4K, &nz) == 0);
  assert(nz != 0);
  nv_vram_free(nz, NV_PAGE_4K);

  /* Multi-region test (split around carveout) */
  struct nv_fb_region regs[2] = {
    { 0x400000000ULL, 16ULL << 30 },
    { 0x800000000ULL, 16ULL << 30 },
  };
  assert(nv_vram_init_regions(regs, 2) == 0);
  assert(nv_vram_total_bytes() == (32ULL << 30));
  uint64_t ra = 0, rb = 0;
  assert(nv_vram_alloc(16ULL << 30, NV_PAGE_2M, &ra) == 0);
  assert(nv_vram_alloc(16ULL << 30, NV_PAGE_2M, &rb) == 0);
  assert(ra != rb);
  nv_vram_free(ra, 16ULL << 30);
  nv_vram_free(rb, 16ULL << 30);
  nv_vram_reset();
  printf("[PASS] test_vram_buddy_48g\n");
}

/* ---- Test 2: 5-Level Turing/Ada GPU MMU --------------------------------- */
static uint64_t walk_pte(const struct nv_vmm *vmm, uint64_t gpu_va, uint32_t page_size) {
  uint32_t i3 = (uint32_t)((gpu_va >> 47) & 0x3ULL);
  uint32_t i2 = (uint32_t)((gpu_va >> 38) & 0x1FFULL);
  uint32_t i1 = (uint32_t)((gpu_va >> 29) & 0x1FFULL);
  uint32_t i0 = (uint32_t)((gpu_va >> 21) & 0xFFULL);

  uint64_t *pd3 = (uint64_t *)nv_host_phys_to_virt(vmm->pdb_phys);
  uint64_t e3 = pd3[i3];
  assert(e3 != 0);
  uint64_t *pd2 = (uint64_t *)nv_host_phys_to_virt((e3 >> 8) << 12);
  uint64_t e2 = pd2[i2];
  assert(e2 != 0);
  uint64_t *pd1 = (uint64_t *)nv_host_phys_to_virt((e2 >> 8) << 12);
  uint64_t e1 = pd1[i1];
  assert(e1 != 0);
  uint64_t *pd0 = (uint64_t *)nv_host_phys_to_virt((e1 >> 8) << 12);

  if (page_size == NV_PAGE_2M) {
    return pd0[i0 * 2 + 0];
  } else if (page_size == NV_PAGE_64K) {
    uint64_t d0 = pd0[i0 * 2 + 0];
    assert(d0 != 0);
    uint64_t *lpt = (uint64_t *)nv_host_phys_to_virt((d0 >> 8) << 12);
    return lpt[(gpu_va >> 16) & 0x1FULL];
  } else {
    uint64_t d1 = pd0[i0 * 2 + 1];
    assert(d1 != 0);
    uint64_t *spt = (uint64_t *)nv_host_phys_to_virt((d1 >> 8) << 12);
    return spt[(gpu_va >> 12) & 0x1FFULL];
  }
}

static void test_mmu_5level(void) {
  int start_frames = host_live_frames;
  host_tlb_flushes = 0;

  struct nv_vmm vmm;
  assert(nv_mmu_create_vmm(&vmm, 0, 1, 0, 0) == 0);
  assert(vmm.pdb_phys != 0);

  /* Map 2M VRAM page */
  assert(nv_mmu_map_range(&vmm, 0x200000000ULL, NV_PAGE_2M, NV_PAGE_2M,
                          NV_MEM_TARGET_VRAM, 0x40000000ULL, 0, 0, 0, 0, 0) == 0);
  uint64_t pte2m = walk_pte(&vmm, 0x200000000ULL, NV_PAGE_2M);
  assert((pte2m & NV_MMU_PTE_VALID) != 0);
  assert(((pte2m >> 8) << 12) == 0x40000000ULL); /* (phys >> 4) => phys == ((pte & addr_mask) << 4) */

  /* Map 64K LPT page */
  assert(nv_mmu_map_range(&vmm, 0x100000000ULL, 2 * NV_PAGE_64K, NV_PAGE_64K,
                          NV_MEM_TARGET_VRAM, 0x80000000ULL, 0, 0, 0, 1, 0) == 0);
  uint64_t pte64 = walk_pte(&vmm, 0x100010000ULL, NV_PAGE_64K);
  assert((pte64 & NV_MMU_PTE_VALID) != 0);
  assert((pte64 & NV_MMU_PTE_RO) != 0);
  assert(((pte64 >> 8) << 12) == 0x80010000ULL);

  /* Map 4K SPT page in the SAME 2M region alongside 64K -> verifies dual-PDE */
  assert(nv_mmu_map_range(&vmm, 0x100020000ULL, NV_PAGE_4K, NV_PAGE_4K,
                          NV_MEM_TARGET_SYSMEM, 0xABCDE000ULL, 0, 0, 0, 0, 1) == 0);
  uint64_t pte4 = walk_pte(&vmm, 0x100020000ULL, NV_PAGE_4K);
  assert((pte4 & NV_MMU_PTE_VALID) != 0);
  assert((pte4 & NV_MMU_PTE_VOL) != 0);
  assert((pte4 & NV_MMU_PTE_PRIV) != 0);
  assert((pte4 & 0x6ULL) == NV_MMU_PTE_SYS_COH);
  assert(((pte4 >> 8) << 12) == 0xABCDE000ULL);

  /* Sparse mapping: sub-2M goes to 4K SPT (valid=0, VOL=1); 2M goes to PD0 */
  assert(nv_mmu_map_sparse(&vmm, 0x300000000ULL, 2 * NV_PAGE_64K) == 0);
  uint64_t ptesp = walk_pte(&vmm, 0x300000000ULL, NV_PAGE_4K);
  assert((ptesp & NV_MMU_PTE_VALID) == 0);
  assert((ptesp & NV_MMU_PTE_VOL) != 0);
  assert(nv_mmu_map_sparse(&vmm, 0x300200000ULL, NV_PAGE_2M) == 0);
  uint64_t ptesp2m = walk_pte(&vmm, 0x300200000ULL, NV_PAGE_2M);
  assert((ptesp2m & NV_MMU_PTE_VALID) == 0);
  assert((ptesp2m & NV_MMU_PTE_VOL) != 0);

  nv_mmu_flush_tlb(&vmm);
  assert(host_tlb_flushes == 1);

  assert(nv_mmu_unmap_range(&vmm, 0x100020000ULL, NV_PAGE_4K) == 0);
  assert(walk_pte(&vmm, 0x100020000ULL, NV_PAGE_4K) == 0);

  nv_mmu_destroy_vmm(&vmm);
  assert(host_live_frames == start_frames);
  printf("[PASS] test_mmu_5level\n");
}

/* ---- Test 3: Semaphores, Syncobj, Timeline, Transfer & Sync-File -------- */
static void test_sync_and_syncobj(void) {
  assert(nv_sync_init() == 0);

  uint64_t sem_va = 0;
  uint32_t sem_slot = 0;
  assert(nv_sync_alloc_sem_slot(&sem_va, &sem_slot) == 0);
  assert(sem_slot > 0);
  assert(sem_va == NV_SYNC_SEM_GPU_VA + (uint64_t)sem_slot * 8ULL);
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
  assert(nv_sync_attach_fence(tbl, h_bin, 0, sem_slot, 42ULL) == 0);
  assert(nv_sync_ioctl_wait(0, tbl, &h_bin, 0, 1, 0, 0, 0, 0) == -ETIME);

  /* Simulate GPU releasing 64-bit semaphore = 42 + MSI IRQ */
  nv_sync_write_sem(sem_slot, 42ULL);
  nv_sync_on_msi_irq();
  assert(nv_sync_ioctl_wait(0, tbl, &h_bin, 0, 1, 0, 0, 0, 0) == 0);

  /* Timeline attach + query + signal + transfer */
  assert(nv_sync_attach_fence(tbl, h_tl, 5, sem_slot, 100ULL) == 0);
  uint64_t qpt = 0;
  assert(nv_sync_ioctl_query(tbl, &h_tl, &qpt, 1, 0) == 0);
  assert(qpt == 0);
  assert(nv_sync_ioctl_query(tbl, &h_tl, &qpt, 1,
                             NV_DRM_SYNCOBJ_QUERY_LAST_SUBMITTED) == 0);
  assert(qpt == 5);

  /* Transfer binary signaled fence -> timeline point 3 */
  assert(nv_sync_ioctl_transfer(tbl, h_bin, 0, h_tl, 3, 0) == 0);
  assert(nv_sync_ioctl_query(tbl, &h_tl, &qpt, 1, 0) == 0);
  assert(qpt == 3);

  /* Advance HW sem to 100 -> timeline reaches point 5 */
  nv_sync_write_sem(sem_slot, 100ULL);
  assert(nv_sync_ioctl_query(tbl, &h_tl, &qpt, 1, 0) == 0);
  assert(qpt == 5);

  /* Export sync_file & import into h_xfer */
  int sfd = -1;
  assert(nv_sync_ioctl_handle_to_fd(0, tbl, h_tl,
                                    NV_DRM_SYNCOBJ_HANDLE_TO_FD_EXPORT_SYNC_FILE,
                                    5, &sfd) == 0);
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
