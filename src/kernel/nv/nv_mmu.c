/*
 * nv_mmu.c - 5-level Turing/Ampere/Ada (TU102/AD102) GPU MMU implementation.
 *
 * Matches Linux drivers/gpu/drm/nouveau/nvkm/subdev/mmu/{vmmgp100.c,vmmtu102.c}:
 *   - 49-bit virtual address space [48:0]:
 *       PD3 (48:47, 2b =   4 entries x  8B)
 *       PD2 (46:38, 9b = 512 entries x  8B)
 *       PD1 (37:29, 9b = 512 entries x  8B)
 *       PD0 (28:21, 8b = 256 entries x 16B: word0=LPT/2M, word1=SPT)
 *       LPT (20:16, 5b =  32 entries x  8B, 64 KiB pages)
 *       SPT (20:12, 9b = 512 entries x  8B,  4 KiB pages)
 *   - PTE/PDE address encoding: (phys >> 4), aperture bits [2:1], VOL bit [3].
 *   - Hardware TLB invalidation via VFN registers 0xb830a0/a4/b0 (tu102_vmm_flush).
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

/* ---- Default coherent-sysmem PT ops (fast, direct DMAP access) ----------- */
static uint64_t sys_alloc_pt(void *ctx, int *is_sysmem) {
  (void)ctx;
  uint64_t p = frame_alloc_zeroed();
  if (is_sysmem) *is_sysmem = 1;
  return p;
}

static void sys_free_pt(void *ctx, uint64_t phys, int is_sysmem) {
  (void)ctx;
  (void)is_sysmem;
  if (phys) frame_free(phys);
}

static inline void nv_clflush_line(const volatile void *p) {
#ifndef NV_HOST_TEST
  __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
#else
  (void)p;
#endif
}

static void sys_write64(void *ctx, uint64_t pt_phys, int is_sysmem,
                        uint32_t off, uint64_t val) {
  (void)ctx;
  (void)is_sysmem;
  volatile uint64_t *p = (volatile uint64_t *)((uint8_t *)phys_to_virt(pt_phys) + off);
  *p = val;
  nv_clflush_line(p);
}

static uint64_t sys_read64(void *ctx, uint64_t pt_phys, int is_sysmem,
                           uint32_t off) {
  (void)ctx;
  (void)is_sysmem;
  volatile uint64_t *p = (volatile uint64_t *)((uint8_t *)phys_to_virt(pt_phys) + off);
  return *p;
}

static void sys_zero_pt(void *ctx, uint64_t pt_phys, int is_sysmem) {
  (void)ctx;
  (void)is_sysmem;
  volatile uint64_t *p = (volatile uint64_t *)phys_to_virt(pt_phys);
  for (int i = 0; i < 512; i++) p[i] = 0;
  for (int i = 0; i < 512; i += 8) nv_clflush_line(&p[i]);
}

static void default_flush_tlb(void *ctx, uint64_t pdb_phys, int is_sysmem, int is_bar) {
  (void)ctx;
  nv_mmu_hw_flush_pdb(pdb_phys, is_sysmem, is_bar);
}

/* ---- PDE / PTE Encoders -------------------------------------------------- */
uint64_t nv_mmu_encode_pde(uint64_t pt_phys, int is_sysmem) {
  if (!pt_phys) return 0;
  uint64_t v = (pt_phys >> 4);
  if (is_sysmem)
    v |= NV_MMU_PDE_SYS_COH;
  else
    v |= NV_MMU_PDE_VRAM;
  return v;
}

uint64_t nv_mmu_encode_pte(uint64_t phys, int target, uint8_t kind, int ro, int priv) {
  uint64_t v = (phys >> 4) | NV_MMU_PTE_VALID;
  if (target == NV_MEM_TARGET_SYSMEM)
    v |= NV_MMU_PTE_SYS_COH | NV_MMU_PTE_VOL;
  else
    v |= NV_MMU_PTE_VRAM;
  if (ro)
    v |= NV_MMU_PTE_RO;
  if (priv)
    v |= NV_MMU_PTE_PRIV;
  v |= ((uint64_t)kind << 56);
  return v;
}

static inline uint64_t pde_to_phys(uint64_t pde) {
  if ((pde & (3ULL << 1)) == 0) return 0;
  /* Preserve bits [51:4] -> 256-byte aligned child tables (LPT align=0x100). */
  return (pde & 0x000FFFFFFFFFFFF0ULL) << 4;
}

static inline int pde_is_sysmem(uint64_t pde) {
  return ((pde >> 1) & 3ULL) != 1ULL;
}

/* ---- Hardware TLB Invalidation (tu102_vmm_flush + g84_bar_flush) --------- */
#ifndef NV_HOST_TEST
static void nv_fb_flush_wait(void) {
  /* g84_bar_flush: flush PBUS/PRAMIN/XBAR writes through L2/FB before MMU walk. */
  nv_wr32(0x070000U, 0x00000001U);
  for (int i = 0; i < 2000000; i++) {
    uint32_t v = nv_rd32(0x070000U);
    if ((v & 0x00000002U) == 0 || (v & 0xFFF00000U) == 0xBAD00000U)
      break;
    __asm__ volatile("pause");
  }
}

void nv_mmu_hw_flush_pdb(uint64_t pdb_phys, int is_sysmem, int is_bar) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->ready || !hw->bar0 || !pdb_phys)
    return;

  if (!is_sysmem || is_bar)
    nv_fb_flush_wait();
  else
    __asm__ volatile("sfence" ::: "memory");

  uint32_t type = 0x00000001u; /* PAGE_ALL */
  if (is_bar)
    type |= 0x00000006u; /* HUB_ONLY | ALL_PDB */

  uint64_t pdb_lo = (pdb_phys >> 8);
  if (is_sysmem)
    pdb_lo |= 2ULL; /* SYS_MEM_COHERENT */

  nv_wr32(0xb830a0u, (uint32_t)(pdb_lo & 0xFFFFFFFFu));
  nv_wr32(0xb830a4u, (uint32_t)(pdb_lo >> 32));
  nv_wr32(0xb830b0u, 0x80000000u | type);

  for (int i = 0; i < 2000000; i++) {
    if (!(nv_rd32(0xb830b0u) & 0x80000000u))
      break;
    __asm__ volatile("pause");
  }

  if (is_bar) {
    for (int i = 0; i < 200000; i++) {
      uint32_t bstat = nv_rd32(0xb80f50u);
      if ((bstat & 0x0000000Cu) == 0 || (bstat & 0xFFF00000u) == 0xBAD00000u)
        break;
      __asm__ volatile("pause");
    }
  }
}
#endif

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
    dst->read64 = sys_read64;
    dst->zero_pt = sys_zero_pt;
    dst->flush_tlb = default_flush_tlb;
  }
}

int nv_mmu_create_vmm_with_pdb(struct nv_vmm *vmm, uint64_t external_pdb_phys,
                                int pdb_sysmem, int is_bar, int sysmem_pts,
                                const struct nv_vmm_pt_ops *ops, void *ops_ctx) {
  if (!vmm)
    return -EINVAL;
  vmm->used = 1;
  vmm->is_bar = is_bar;
  vmm->sysmem_pts = sysmem_pts;
  vmm->rm_vaspace_handle = 0;
  vmm->rm_client = 0;
  vmm->rm_device = 0;
  vmm->rm_subdevice = 0;
  vmm->kernel_managed_addr = 0;
  vmm->kernel_managed_size = 0;
  vmm->gr_va_next = 0;
  vmm->ops_ctx = ops_ctx;
  vmm->root_node = 0;
  mmu_fill_default_ops(&vmm->ops, ops);

  if (external_pdb_phys) {
    vmm->pdb_phys = external_pdb_phys;
    vmm->pdb_sysmem = pdb_sysmem;
  } else {
    int sm = sysmem_pts;
    uint64_t pdb = vmm->ops.alloc_pt(vmm->ops_ctx, &sm);
    if (!pdb) {
      vmm->used = 0;
      return -ENOMEM;
    }
    vmm->ops.zero_pt(vmm->ops_ctx, pdb, sm);
    vmm->pdb_phys = pdb;
    vmm->pdb_sysmem = sm;
  }
  return 0;
}

int nv_mmu_create_vmm(struct nv_vmm *vmm, int is_bar, int sysmem_pts,
                      const struct nv_vmm_pt_ops *ops, void *ops_ctx) {
  return nv_mmu_create_vmm_with_pdb(vmm, 0, sysmem_pts, is_bar, sysmem_pts,
                                    ops, ops_ctx);
}

static void mmu_free_pd0_subtables(struct nv_vmm *vmm, uint64_t pd0_phys, int pd0_sm) {
  for (uint32_t i = 0; i < 256; i++) {
    uint64_t w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, i * 16u);
    uint64_t w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, i * 16u + 8u);
    /* w0 is LPT PDE if VALID==0 and aperture!=0 */
    if (!(w0 & NV_MMU_PTE_VALID) && (w0 & (3ULL << 1))) {
      uint64_t lpt = pde_to_phys(w0);
      if (lpt) vmm->ops.free_pt(vmm->ops_ctx, lpt, pde_is_sysmem(w0));
    }
    if (!(w1 & NV_MMU_PTE_VALID) && (w1 & (3ULL << 1))) {
      uint64_t spt = pde_to_phys(w1);
      if (spt) vmm->ops.free_pt(vmm->ops_ctx, spt, pde_is_sysmem(w1));
    }
  }
}

static void mmu_free_level(struct nv_vmm *vmm, uint64_t pt_phys, int pt_sm, int level) {
  if (!pt_phys) return;
  if (level == 1) { /* PD0 */
    mmu_free_pd0_subtables(vmm, pt_phys, pt_sm);
    vmm->ops.free_pt(vmm->ops_ctx, pt_phys, pt_sm);
    return;
  }
  uint32_t n = (level == 4) ? 4u : 512u;
  for (uint32_t i = 0; i < n; i++) {
    uint64_t pde = vmm->ops.read64(vmm->ops_ctx, pt_phys, pt_sm, i * 8u);
    if (!(pde & NV_MMU_PTE_VALID) && (pde & (3ULL << 1))) {
      uint64_t child = pde_to_phys(pde);
      if (child) mmu_free_level(vmm, child, pde_is_sysmem(pde), level - 1);
    }
  }
  vmm->ops.free_pt(vmm->ops_ctx, pt_phys, pt_sm);
}

void nv_mmu_destroy_vmm(struct nv_vmm *vmm) {
  if (!vmm || !vmm->used)
    return;
  if (vmm->pdb_phys)
    mmu_free_level(vmm, vmm->pdb_phys, vmm->pdb_sysmem, 4);
  vmm->pdb_phys = 0;
  vmm->used = 0;
}

/* ---- Page Table Walk & Allocation ---------------------------------------- */
static int mmu_ensure_child(struct nv_vmm *vmm, uint64_t parent_phys, int parent_sm,
                            uint32_t off, uint64_t *child_phys, int *child_sm) {
  uint64_t entry = vmm->ops.read64(vmm->ops_ctx, parent_phys, parent_sm, off);
  if (!(entry & NV_MMU_PTE_VALID) && (entry & (3ULL << 1))) {
    *child_phys = pde_to_phys(entry);
    *child_sm = pde_is_sysmem(entry);
    return 0;
  }
  int sm = vmm->sysmem_pts;
  uint64_t pt = vmm->ops.alloc_pt(vmm->ops_ctx, &sm);
  if (!pt)
    return -ENOMEM;
  vmm->ops.zero_pt(vmm->ops_ctx, pt, sm);
  vmm->ops.write64(vmm->ops_ctx, parent_phys, parent_sm, off, nv_mmu_encode_pde(pt, sm));
  *child_phys = pt;
  *child_sm = sm;
  return 0;
}

static int mmu_walk_to_pd0(struct nv_vmm *vmm, uint64_t va, int create,
                           uint64_t *pd0_phys, int *pd0_sm) {
  uint32_t i3 = (uint32_t)((va >> 47) & 0x3u);
  uint32_t i2 = (uint32_t)((va >> 38) & 0x1FFu);
  uint32_t i1 = (uint32_t)((va >> 29) & 0x1FFu);

  uint64_t cur_p = vmm->pdb_phys;
  int cur_sm = vmm->pdb_sysmem;

  uint32_t idxs[3] = { i3, i2, i1 };
  for (int lvl = 0; lvl < 3; lvl++) {
    uint32_t off = idxs[lvl] * 8u;
    if (create) {
      if (mmu_ensure_child(vmm, cur_p, cur_sm, off, &cur_p, &cur_sm) != 0)
        return -ENOMEM;
    } else {
      uint64_t e = vmm->ops.read64(vmm->ops_ctx, cur_p, cur_sm, off);
      if ((e & NV_MMU_PTE_VALID) || !(e & (3ULL << 1)))
        return -ENOENT;
      cur_p = pde_to_phys(e);
      cur_sm = pde_is_sysmem(e);
      if (!cur_p) return -ENOENT;
    }
  }
  *pd0_phys = cur_p;
  *pd0_sm = cur_sm;
  return 0;
}

/* ---- Mapping ------------------------------------------------------------- */
int nv_mmu_map_range(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size,
                     uint32_t page_size, int target, uint64_t phys_contig,
                     const struct nv_gart_bo *gart_bo, uint64_t bo_offset,
                     uint8_t kind, int ro, int priv) {
  if (!vmm || !vmm->used || size == 0)
    return -EINVAL;
  if (page_size != NV_PAGE_4K && page_size != NV_PAGE_64K && page_size != NV_PAGE_2M)
    return -EINVAL;
  if ((gpu_va & (page_size - 1ULL)) || (size & (page_size - 1ULL)))
    return -EINVAL;
  if (target == NV_MEM_TARGET_SYSMEM && !gart_bo && !phys_contig)
    return -EINVAL;

  uint64_t off = 0;
  while (off < size) {
    uint64_t va = gpu_va + off;
    uint64_t pd0_phys = 0;
    int pd0_sm = 0;
    if (mmu_walk_to_pd0(vmm, va, 1, &pd0_phys, &pd0_sm) != 0)
      return -ENOMEM;

    uint32_t i0 = (uint32_t)((va >> 21) & 0xFFu);
    uint32_t pd0_off = i0 * 16u;

    uint64_t pa = 0;
    if (gart_bo) {
      /* If page_size > 4K on a scatter-gather GART BO, check contiguity or fall back to 4K */
      uint64_t p0 = nv_gart_page_phys(gart_bo, (bo_offset + off) >> 12);
      if (!p0) return -EINVAL;
      pa = p0;
      if (page_size > NV_PAGE_4K && !gart_bo->contig) {
        uint64_t sub_pages = page_size >> 12;
        int is_contig = 1;
        for (uint64_t s = 1; s < sub_pages; s++) {
          if (nv_gart_page_phys(gart_bo, ((bo_offset + off) >> 12) + s) != p0 + (s << 12)) {
            is_contig = 0;
            break;
          }
        }
        if (!is_contig) {
          /* Map this chunk as 4K pages */
          int rc = nv_mmu_map_range(vmm, va, page_size, NV_PAGE_4K, target, 0,
                                    gart_bo, bo_offset + off, kind, ro, priv);
          if (rc != 0) return rc;
          off += page_size;
          continue;
        }
      }
    } else {
      pa = phys_contig + bo_offset + off;
    }

    if (page_size == NV_PAGE_2M) {
      if (pa & (NV_PAGE_2M - 1ULL)) {
        int rc = nv_mmu_map_range(vmm, va, NV_PAGE_2M, NV_PAGE_4K, target,
                                  phys_contig, gart_bo, bo_offset + off,
                                  kind, ro, priv);
        if (rc != 0) return rc;
        off += NV_PAGE_2M;
        continue;
      }
      uint64_t pte = nv_mmu_encode_pte(pa, target, kind, ro, priv);
      uint64_t old0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 0u);
      uint64_t old1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 8u);
      vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 0u, pte);
      vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 8u, 0ULL);
      /* The 2M leaf replaces the whole PDE span: release any LPT/SPT that
       * previously hung off it (our own tables only, never RM BAR tables). */
      if (!vmm->is_bar) {
        if (!(old0 & NV_MMU_PTE_VALID) && (old0 & (3ULL << 1))) {
          uint64_t t = pde_to_phys(old0);
          if (t) vmm->ops.free_pt(vmm->ops_ctx, t, pde_is_sysmem(old0));
        }
        if (!(old1 & NV_MMU_PTE_VALID) && (old1 & (3ULL << 1))) {
          uint64_t t = pde_to_phys(old1);
          if (t) vmm->ops.free_pt(vmm->ops_ctx, t, pde_is_sysmem(old1));
        }
      }
      off += NV_PAGE_2M;
      continue;
    }

    if (page_size == NV_PAGE_64K) {
      if (pa & (NV_PAGE_64K - 1ULL)) {
        int rc = nv_mmu_map_range(vmm, va, NV_PAGE_64K, NV_PAGE_4K, target,
                                  phys_contig, gart_bo, bo_offset + off,
                                  kind, ro, priv);
        if (rc != 0) return rc;
        off += NV_PAGE_64K;
        continue;
      }
      uint64_t lpt_phys = 0;
      int lpt_sm = 0;
      if (mmu_ensure_child(vmm, pd0_phys, pd0_sm, pd0_off + 0u, &lpt_phys, &lpt_sm) != 0)
        return -ENOMEM;
      uint32_t lpti = (uint32_t)((va >> 16) & 0x1Fu);
      uint64_t pte = nv_mmu_encode_pte(pa, target, kind, ro, priv);
      vmm->ops.write64(vmm->ops_ctx, lpt_phys, lpt_sm, lpti * 8u, pte);
      /* Clear overlapping 4K SPT slots so pre-existing SPTs do not shadow LPT. */
      uint64_t w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 8u);
      if (!(w1 & NV_MMU_PTE_VALID) && (w1 & (3ULL << 1))) {
        uint64_t spt_phys = pde_to_phys(w1);
        int spt_sm = pde_is_sysmem(w1);
        uint32_t spti0 = lpti * 16u;
        for (uint32_t s = 0; s < 16u; s++) {
          if (vmm->ops.read64(vmm->ops_ctx, spt_phys, spt_sm, (spti0 + s) * 8u) != 0ULL)
            vmm->ops.write64(vmm->ops_ctx, spt_phys, spt_sm, (spti0 + s) * 8u, 0ULL);
        }
      }
      off += NV_PAGE_64K;
      continue;
    }

    /* NV_PAGE_4K (SPT) */
    uint64_t spt_phys = 0;
    int spt_sm = 0;
    if (mmu_ensure_child(vmm, pd0_phys, pd0_sm, pd0_off + 8u, &spt_phys, &spt_sm) != 0)
      return -ENOMEM;
    /* Clear overlapping 64K LPT slot to 0ULL (not PRIV) so MMU walks SPT. */
    uint64_t w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 0u);
    if (!(w0 & NV_MMU_PTE_VALID) && (w0 & (3ULL << 1))) {
      uint64_t lpt_phys = pde_to_phys(w0);
      int lpt_sm = pde_is_sysmem(w0);
      uint32_t lpti = (uint32_t)((va >> 16) & 0x1Fu);
      uint64_t lpte = vmm->ops.read64(vmm->ops_ctx, lpt_phys, lpt_sm, lpti * 8u);
      if (lpte != 0ULL)
        vmm->ops.write64(vmm->ops_ctx, lpt_phys, lpt_sm, lpti * 8u, 0ULL);
    }
    uint32_t spti = (uint32_t)((va >> 12) & 0x1FFu);
    uint64_t pte = nv_mmu_encode_pte(pa, target, kind, ro, priv);
    vmm->ops.write64(vmm->ops_ctx, spt_phys, spt_sm, spti * 8u, pte);
    off += NV_PAGE_4K;
  }

  return 0;
}

int nv_mmu_map_sparse(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size) {
  if (!vmm || !vmm->used || size == 0)
    return -EINVAL;
  if ((gpu_va & (NV_PAGE_4K - 1ULL)) || (size & (NV_PAGE_4K - 1ULL)))
    return -EINVAL;

  uint64_t off = 0;
  while (off < size) {
    uint64_t va = gpu_va + off;
    uint64_t rem = size - off;
    uint64_t pd0_phys = 0;
    int pd0_sm = 0;
    if (mmu_walk_to_pd0(vmm, va, 1, &pd0_phys, &pd0_sm) != 0)
      return -ENOMEM;

    uint32_t i0 = (uint32_t)((va >> 21) & 0xFFu);
    uint32_t pd0_off = i0 * 16u;

    /* 2 MiB sparse PDE when aligned and no existing subtables */
    if ((va & (NV_PAGE_2M - 1ULL)) == 0 && rem >= NV_PAGE_2M) {
      uint64_t w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 0u);
      uint64_t w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 8u);
      if (w0 == 0 && w1 == 0) {
        vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 0u, NV_MMU_PTE_VOL);
        vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 8u, 0ULL);
        off += NV_PAGE_2M;
        continue;
      }
    }

    uint64_t spt_phys = 0;
    int spt_sm = 0;
    if (mmu_ensure_child(vmm, pd0_phys, pd0_sm, pd0_off + 8u, &spt_phys, &spt_sm) != 0)
      return -ENOMEM;
    uint32_t spti = (uint32_t)((va >> 12) & 0x1FFu);
    vmm->ops.write64(vmm->ops_ctx, spt_phys, spt_sm, spti * 8u, NV_MMU_PTE_VOL);
    off += NV_PAGE_4K;
  }
  return 0;
}

int nv_mmu_unmap_range(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t size) {
  if (!vmm || !vmm->used || size == 0)
    return -EINVAL;
  if ((gpu_va & (NV_PAGE_4K - 1ULL)) || (size & (NV_PAGE_4K - 1ULL)))
    return -EINVAL;

  uint64_t off = 0;
  while (off < size) {
    uint64_t va = gpu_va + off;
    uint64_t rem = size - off;
    uint64_t pd0_phys = 0;
    int pd0_sm = 0;
    if (mmu_walk_to_pd0(vmm, va, 0, &pd0_phys, &pd0_sm) != 0) {
      uint64_t step = NV_PAGE_2M - (va & (NV_PAGE_2M - 1ULL));
      off += (step < rem) ? step : rem;
      continue;
    }

    uint32_t i0 = (uint32_t)((va >> 21) & 0xFFu);
    uint32_t pd0_off = i0 * 16u;
    uint64_t w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 0u);
    uint64_t w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 8u);

    /* Nothing mapped under this PDE: skip straight to the next 2 MiB. */
    if (w0 == 0 && w1 == 0) {
      uint64_t step = NV_PAGE_2M - (va & (NV_PAGE_2M - 1ULL));
      off += (step < rem) ? step : rem;
      continue;
    }

    /* Case 1: 2 MiB large PTE or 2 MiB sparse PDE */
    if (((w0 & NV_MMU_PTE_VALID) || (w0 == NV_MMU_PTE_VOL)) &&
        (va & (NV_PAGE_2M - 1ULL)) == 0 && rem >= NV_PAGE_2M) {
      vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 0u, 0ULL);
      vmm->ops.write64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 8u, 0ULL);
      off += NV_PAGE_2M;
      continue;
    }

    int has_spt = !(w1 & NV_MMU_PTE_VALID) && (w1 & (3ULL << 1));

    /* Case 2: LPT (64 KiB) */
    if (!(w0 & NV_MMU_PTE_VALID) && (w0 & (3ULL << 1))) {
      uint64_t lpt_phys = pde_to_phys(w0);
      int lpt_sm = pde_is_sysmem(w0);
      uint32_t lpti = (uint32_t)((va >> 16) & 0x1Fu);
      if ((va & (NV_PAGE_64K - 1ULL)) == 0 && rem >= NV_PAGE_64K) {
        vmm->ops.write64(vmm->ops_ctx, lpt_phys, lpt_sm, lpti * 8u, 0ULL);
        if (!has_spt) {
          off += NV_PAGE_64K; /* no SPT behind it: whole 64K slot done */
          continue;
        }
      }
    }

    /* Case 3: SPT (4 KiB) */
    if (has_spt) {
      uint64_t spt_phys = pde_to_phys(w1);
      int spt_sm = pde_is_sysmem(w1);
      uint32_t spti = (uint32_t)((va >> 12) & 0x1FFu);
      vmm->ops.write64(vmm->ops_ctx, spt_phys, spt_sm, spti * 8u, 0ULL);
    }

    off += NV_PAGE_4K;
  }

  return 0;
}

int nv_mmu_lookup_pte(struct nv_vmm *vmm, uint64_t gpu_va, uint64_t *pte_out,
                      uint64_t *phys_out, uint32_t *page_size_out,
                      int *is_sysmem_out) {
  if (!vmm || !vmm->used)
    return -EINVAL;

  uint64_t pd0_phys = 0;
  int pd0_sm = 0;
  if (mmu_walk_to_pd0(vmm, gpu_va, 0, &pd0_phys, &pd0_sm) != 0)
    return -ENOENT;

  uint32_t i0 = (uint32_t)((gpu_va >> 21) & 0xFFu);
  uint32_t pd0_off = i0 * 16u;
  uint64_t w0 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 0u);
  uint64_t w1 = vmm->ops.read64(vmm->ops_ctx, pd0_phys, pd0_sm, pd0_off + 8u);

  uint64_t pte = 0;
  uint64_t pg_sz = 0;
  if (w0 & NV_MMU_PTE_VALID) {
    pte = w0;
    pg_sz = NV_PAGE_2M;
  } else {
    if (!(w1 & NV_MMU_PTE_VALID) && (w1 & (3ULL << 1))) {
      uint64_t spt_phys = pde_to_phys(w1);
      int spt_sm = pde_is_sysmem(w1);
      uint32_t spti = (uint32_t)((gpu_va >> 12) & 0x1FFu);
      uint64_t sp = vmm->ops.read64(vmm->ops_ctx, spt_phys, spt_sm, spti * 8u);
      if (sp & NV_MMU_PTE_VALID) {
        pte = sp;
        pg_sz = NV_PAGE_4K;
      }
    }
    if (!pte && !(w0 & NV_MMU_PTE_VALID) && (w0 & (3ULL << 1))) {
      uint64_t lpt_phys = pde_to_phys(w0);
      int lpt_sm = pde_is_sysmem(w0);
      uint32_t lpti = (uint32_t)((gpu_va >> 16) & 0x1Fu);
      uint64_t lp = vmm->ops.read64(vmm->ops_ctx, lpt_phys, lpt_sm, lpti * 8u);
      if (lp & NV_MMU_PTE_VALID) {
        pte = lp;
        pg_sz = NV_PAGE_64K;
      }
    }
  }
  if (!pte)
    return -ENOENT;

  uint64_t base_pa = (pte & 0x00FFFFFFFFFFFF00ULL) << 4;
  if (pte_out) *pte_out = pte;
  if (phys_out) *phys_out = (base_pa & ~(pg_sz - 1ULL)) | (gpu_va & (pg_sz - 1ULL));
  if (page_size_out) *page_size_out = (uint32_t)pg_sz;
  if (is_sysmem_out) *is_sysmem_out = (((pte >> 1) & 3ULL) != 0ULL) ? 1 : 0;
  return 0;
}

#endif /* __x86_64__ || NV_HOST_TEST */
