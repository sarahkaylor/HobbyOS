/*
 * nv_bar.c - BAR2 kernel VRAM mapping and BAR1 WC user mapping for AD102.
 *
 * - BAR2 (PCI BAR2/3, 32 MiB WC PAT4, halved to 16 MiB for driver use):
 *   Provides direct WC kernel CPU access to VRAM objects (instmem, page
 *   tables, etc.) using a 5-level BAR2 VMM bound via GSP-RM UPDATE_BAR_PDE.
 *   Bootstraps page tables via PRAMIN (NV_PBUS_BAR0_WINDOW).
 *
 * - BAR1 (PCI BAR1, 256 MiB+ WC PAT4):
 *   Maps VRAM GEM BOs into the BAR1 aperture via BAR1 VMM (wrapping GSP-RM's
 *   bar1_pde_base or standalone PDB), then maps the BAR1 CPU physical range
 *   into user address spaces with PAT4 Write-Combining (mode 1).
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

/* PRAMIN-backed PT ops for BAR1/BAR2 VMMs (page tables live in VRAM). */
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
    uint64_t rb = 0;
    nv_pramin_write(pt_phys + off, &val, sizeof(val));
    nv_pramin_read(pt_phys + off, &rb, sizeof(rb)); /* flush posted PRAMIN write */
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
    for (int i = 0; i < 512; i++) p[i] = 0;
  } else {
    nv_pramin_zero(pt_phys, NV_PAGE_4K);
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
  .read64 = bar_vram_read64,
  .zero_pt = bar_vram_zero_pt,
  .flush_tlb = bar_flush_tlb,
};

/* ---- BAR2 Kernel Mapper (16 MiB = 4096 x 4 KiB slots) -------------------- */
#define NV_BAR2_MAX_BYTES  (16ULL << 20)
#define NV_BAR2_SLOTS      (NV_BAR2_MAX_BYTES >> 12) /* 4096 */
#define NV_BAR2_WORDS      (NV_BAR2_SLOTS / 64)

/* ---- BAR1 User Aperture (256 MiB managed in 64 KiB chunks = 4096 chunks) - */
#define NV_BAR1_MANAGED_BYTES (256ULL << 20)
#define NV_BAR1_CHUNKS        (NV_BAR1_MANAGED_BYTES >> 16) /* 4096 */
#define NV_BAR1_WORDS         (NV_BAR1_CHUNKS / 64)

static struct {
  spinlock_t lock;
  int initialized;
  struct nv_vmm bar2_vmm;
  uint64_t bar2_limit;
  uint64_t bar2_bmp[NV_BAR2_WORDS];

  struct nv_vmm bar1_vmm;
  uint64_t bar1_limit;
  uint64_t bar1_bmp[NV_BAR1_WORDS];
} g_bar;

static int bmp_alloc_run(uint64_t *bmp, uint32_t total_bits, uint32_t count,
                         uint32_t *start_out) {
  uint32_t run = 0, run_start = 0;
  for (uint32_t i = 0; i < total_bits; i++) {
    uint32_t w = i >> 6, b = i & 63;
    if ((bmp[w] & (1ULL << b)) == 0) {
      if (run == 0) run_start = i;
      run++;
      if (run == count) {
        for (uint32_t k = 0; k < count; k++) {
          uint32_t idx = run_start + k;
          bmp[idx >> 6] |= (1ULL << (idx & 63));
        }
        *start_out = run_start;
        return 0;
      }
    } else {
      run = 0;
    }
  }
  return -ENOSPC;
}

static void bmp_free_run(uint64_t *bmp, uint32_t total_bits, uint32_t start,
                         uint32_t count) {
  for (uint32_t k = 0; k < count; k++) {
    uint32_t idx = start + k;
    if (idx >= total_bits) break;
    bmp[idx >> 6] &= ~(1ULL << (idx & 63));
  }
}

static uint64_t bar_walk_read(uint64_t pt_phys, int is_sysmem, uint32_t off) {
  if (g_bar.bar2_vmm.used && g_bar.bar2_vmm.ops.read64)
    return g_bar.bar2_vmm.ops.read64(g_bar.bar2_vmm.ops_ctx, pt_phys, is_sysmem, off);
  return bar_vram_read64(0, pt_phys, is_sysmem, off);
}

static void bar_dump_vmm_walk(const char *tag, const struct nv_vmm *vmm,
                              uint64_t gpu_va) {
  uint32_t i3 = (uint32_t)((gpu_va >> 47) & 0x3U);
  uint32_t i2 = (uint32_t)((gpu_va >> 38) & 0x1FFU);
  uint32_t i1 = (uint32_t)((gpu_va >> 29) & 0x1FFU);
  uint32_t i0 = (uint32_t)((gpu_va >> 21) & 0xFFU);
  uint32_t lpti = (uint32_t)((gpu_va >> 16) & 0x1FU);
  uint32_t spti = (uint32_t)((gpu_va >> 12) & 0x1FFU);
  uint64_t pd3_e = 0, pd2_e = 0, pd1_e = 0, pd0_w0 = 0, pd0_w1 = 0;
  uint64_t lpt_e = 0, spt_e = 0;
  if (vmm && vmm->used && vmm->pdb_phys) {
    pd3_e = bar_walk_read(vmm->pdb_phys, vmm->pdb_sysmem, i3 * 8U);
    if (!(pd3_e & 1ULL) && (pd3_e & 6ULL)) {
      uint64_t p2 = (pd3_e >> 8) << 12;
      int sm2 = ((pd3_e >> 1) & 3ULL) != 1ULL;
      pd2_e = bar_walk_read(p2, sm2, i2 * 8U);
      if (!(pd2_e & 1ULL) && (pd2_e & 6ULL)) {
        uint64_t p1 = (pd2_e >> 8) << 12;
        int sm1 = ((pd2_e >> 1) & 3ULL) != 1ULL;
        pd1_e = bar_walk_read(p1, sm1, i1 * 8U);
        if (!(pd1_e & 1ULL) && (pd1_e & 6ULL)) {
          uint64_t p0 = (pd1_e >> 8) << 12;
          int sm0 = ((pd1_e >> 1) & 3ULL) != 1ULL;
          pd0_w0 = bar_walk_read(p0, sm0, i0 * 16U + 0U);
          pd0_w1 = bar_walk_read(p0, sm0, i0 * 16U + 8U);
          if (!(pd0_w0 & 1ULL) && (pd0_w0 & 6ULL)) {
            uint64_t lpt = (pd0_w0 >> 8) << 12;
            int sml = ((pd0_w0 >> 1) & 3ULL) != 1ULL;
            lpt_e = bar_walk_read(lpt, sml, lpti * 8U);
          }
          if (!(pd0_w1 & 1ULL) && (pd0_w1 & 6ULL)) {
            uint64_t spt = (pd0_w1 >> 8) << 12;
            int sms = ((pd0_w1 >> 1) & 3ULL) != 1ULL;
            spt_e = bar_walk_read(spt, sms, spti * 8U);
          }
        }
      }
    }
  }
  uart_puts(tag);
  uart_puts(" pdb=0x"); uart_print_hex(vmm ? vmm->pdb_phys : 0);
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
  uint32_t b2blk = nv_rd32(0xb80f48U);
  uint64_t inst_pa = (uint64_t)(b2blk & 0x0FFFFFFFU) << 12;
  uint64_t inst_pdb = 0, inst_lim = 0, inst_2a0 = 0, b2_slot0 = 0;
  if (inst_pa) {
    nv_pramin_read(inst_pa + 0x200ULL, &inst_pdb, 8);
    nv_pramin_read(inst_pa + 0x208ULL, &inst_lim, 8);
    nv_pramin_read(inst_pa + 0x2a0ULL, &inst_2a0, 8);
  }
  if (hw && hw->bar2_pde_base)
    nv_pramin_read(hw->bar2_pde_base, &b2_slot0, 8);

  uart_puts("[NV BAR2] va=0x"); uart_print_hex(gpu_va);
  uart_puts(" bar1_pde=0x"); uart_print_hex(hw ? hw->bar1_pde_base : 0);
  uart_puts(" bar2_pde=0x"); uart_print_hex(hw ? hw->bar2_pde_base : 0);
  uart_puts(" b2_slot0=0x"); uart_print_hex(b2_slot0);
  uart_puts(" our_pdb=0x"); uart_print_hex(g_bar.bar2_vmm.pdb_phys);
  uart_puts("\n[NV BAR2] 0xb80f48=0x"); uart_print_hex(b2blk);
  uart_puts(" inst_pdb=0x"); uart_print_hex(inst_pdb);
  uart_puts(" inst_208=0x"); uart_print_hex(inst_lim);
  uart_puts(" inst_2a0=0x"); uart_print_hex(inst_2a0);
  uart_puts("\n[NV BAR2] r070000=0x"); uart_print_hex(nv_rd32(0x070000U));
  uart_puts(" rb830b0=0x"); uart_print_hex(nv_rd32(0xb830b0U));
  uart_puts(" rb80f50=0x"); uart_print_hex(nv_rd32(0xb80f50U));
  uart_puts(" r100c80=0x"); uart_print_hex(nv_rd32(0x100c80U));
  uart_puts("\n");
  bar_dump_vmm_walk("[NV BAR2] walk", &g_bar.bar2_vmm, gpu_va);
}

static int bar1_selftest_slot0(const struct nv_hw_info *hw, uint64_t b1_pa) {
  nv_pramin_zero(b1_pa, NV_PAGE_64K);
  if (nv_mmu_map_range(&g_bar.bar1_vmm, 0, NV_PAGE_64K, NV_PAGE_4K,
                       NV_MEM_TARGET_VRAM, b1_pa, 0, 0, 6, 0, 0) != 0)
    return -EIO;
  nv_mmu_hw_flush_pdb(g_bar.bar1_vmm.pdb_phys, 0, 1);

  if (!hw->bar1)
    return 0;

  volatile uint32_t *b1p = (volatile uint32_t *)hw->bar1;
  b1p[0] = 0x1BADB002U;
  b1p[0x40] = 0xDEADBEEFU;
  __asm__ volatile("sfence" ::: "memory");
  uint32_t rd_b1 = b1p[0];
  uint32_t rd_pram = 0, rd_pram2 = 0;
  nv_pramin_read(b1_pa, &rd_pram, 4);
  nv_pramin_read(b1_pa + 0x100ULL, &rd_pram2, 4);
  uint32_t flt_st = nv_rd32(0xB83094U);

  if (rd_pram == 0x1BADB002U && rd_pram2 == 0xDEADBEEFU && flt_st == 0) {
    uart_puts("[NV BAR] BAR1 ok wr=0x1BADB002 rd_b1=0x");
    uart_print_hex(rd_b1);
    uart_puts(" rd_pram=0x");
    uart_print_hex(rd_pram);
    uart_puts(" flt_st=0x0\n");
    return 0;
  }

  uart_puts("[NV BAR1] FAIL wr=0x1BADB002 rd_b1=0x"); uart_print_hex(rd_b1);
  uart_puts(" rd_pram=0x"); uart_print_hex(rd_pram);
  uart_puts(" rd_pram2=0x"); uart_print_hex(rd_pram2);
  uart_puts(" pa=0x"); uart_print_hex(b1_pa);
  uart_puts(" r0xb80f40=0x"); uart_print_hex(nv_rd32(0xB80F40U));
  uart_puts(" r0xb80f50=0x"); uart_print_hex(nv_rd32(0xB80F50U));
  uart_puts(" flt_st=0x"); uart_print_hex(flt_st);
  uart_puts(" flt_lo=0x"); uart_print_hex(nv_rd32(0xB83080U));
  uart_puts(" flt_info=0x"); uart_print_hex(nv_rd32(0xB83090U));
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
    /* Wrap GSP-RM's pre-existing bar2_pde_base (which already has PD3/PD2/PD1/PD0
     * and 16 SPTs for 0..32 MiB in VRAM plus pd3[1] for RM's own half). */
    int b2_ok = hw->bar2_pde_base
                    ? (nv_mmu_create_vmm_with_pdb(&g_bar.bar2_vmm, hw->bar2_pde_base,
                                                  0, 1, 0, &g_bar_vram_ops, 0) == 0)
                    : (nv_mmu_create_vmm(&g_bar.bar2_vmm, 1, 0, &g_bar_vram_ops, 0) == 0);
    if (b2_ok) {
      uint64_t test_pa = 0;
      if (nv_vram_alloc(NV_PAGE_4K, NV_PAGE_4K, &test_pa) == 0) {
        uint32_t magic = 0xCAFEBABEU, magic_rb = 0;
        nv_pramin_write(test_pa, &magic, sizeof(magic));
        nv_pramin_read(test_pa, &magic_rb, sizeof(magic_rb));
        /* Map slot 0 to a real usable VRAM page with kind=6 (generic VRAM), priv=0. */
        if (nv_mmu_map_range(&g_bar.bar2_vmm, 0, NV_PAGE_4K, NV_PAGE_4K,
                             NV_MEM_TARGET_VRAM, test_pa, 0, 0, 6, 0, 0) == 0) {
          uint64_t pdb = hw->bar2_pde_base ? hw->bar2_pde_base : g_bar.bar2_vmm.pdb_phys;
          if (!hw->bar2_pde_base) {
            uint64_t pdbe = bar_walk_read(g_bar.bar2_vmm.pdb_phys, 0, 0);
            nv_mmu_hw_flush_pdb(g_bar.bar2_vmm.pdb_phys, 0, 1);
            (void)nv_gsp_update_bar_pde(2, pdbe, 47);
          }
          nv_mmu_hw_flush_pdb(pdb, 0, 1);
          g_bar.initialized = 1;

          if (hw->bar2) {
            uint32_t bar2_rd0 = *(volatile uint32_t *)hw->bar2;
            uint32_t flt_st = nv_rd32(0xB83094U);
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
              uart_puts(" flt_lo=0x"); uart_print_hex(nv_rd32(0xB83080U));
              uart_puts(" flt_info=0x"); uart_print_hex(nv_rd32(0xB83090U));
              uart_puts("\n");
            }
          }
        }
      }
    }

    /* BAR1 setup: wrap GSP-RM's bar1_pde_base if provided, else bind a fresh PDB. */
    uint64_t b1_lim = hw->bar1_size ? hw->bar1_size : NV_BAR1_MANAGED_BYTES;
    if (b1_lim > NV_BAR1_MANAGED_BYTES) b1_lim = NV_BAR1_MANAGED_BYTES;
    g_bar.bar1_limit = b1_lim;

    int b1_ok = hw->bar1_pde_base
                    ? (nv_mmu_create_vmm_with_pdb(&g_bar.bar1_vmm, hw->bar1_pde_base, 0, 1, 0,
                                                  &g_bar_vram_ops, 0) == 0)
                    : (nv_mmu_create_vmm(&g_bar.bar1_vmm, 1, 0, &g_bar_vram_ops, 0) == 0);
    if (b1_ok) {
      if (!hw->bar1_pde_base) {
        uint64_t pdbe = bar_walk_read(g_bar.bar1_vmm.pdb_phys, 0, 0);
        nv_mmu_hw_flush_pdb(g_bar.bar1_vmm.pdb_phys, 0, 1);
        (void)nv_gsp_update_bar_pde(1, pdbe, 47);
      }
      g_bar.bar1_bmp[0] |= 1ULL; /* reserve chunk 0 [0, 64 KiB) for BAR1 selftest */
      uint64_t b1_test_pa = 0;
      if (nv_vram_alloc(NV_PAGE_64K, NV_PAGE_64K, &b1_test_pa) == 0) {
        if (bar1_selftest_slot0(hw, b1_test_pa) != 0 && hw->bar1_pde_base) {
          /* Retry with a fresh driver-owned BAR1 PDB bound via UPDATE_BAR_PDE(1). */
          struct nv_vmm fresh_b1;
          if (nv_mmu_create_vmm(&fresh_b1, 1, 0, &g_bar_vram_ops, 0) == 0) {
            g_bar.bar1_vmm = fresh_b1;
            uint64_t pdbe = bar_walk_read(g_bar.bar1_vmm.pdb_phys, 0, 0);
            nv_mmu_hw_flush_pdb(g_bar.bar1_vmm.pdb_phys, 0, 1);
            int urc = nv_gsp_update_bar_pde(1, pdbe, 47);
            uart_puts("[NV BAR1] fallback UPDATE_BAR_PDE(1) rc="); print_int(urc);
            uart_puts("\n");
            (void)bar1_selftest_slot0(hw, b1_test_pa);
          }
        }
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

  uint64_t aligned_off = vram_phys & (NV_PAGE_4K - 1ULL);
  uint64_t pa_base = vram_phys - aligned_off;
  uint64_t total_sz = (size + aligned_off + NV_PAGE_4K - 1ULL) & ~(NV_PAGE_4K - 1ULL);
  uint32_t npages = (uint32_t)(total_sz >> 12);

  uint64_t fl = spinlock_acquire_irqsave(&g_bar.lock);
  if (!g_bar.initialized || !g_bar.bar2_vmm.used) {
    spinlock_release_irqrestore(&g_bar.lock, fl);
    return 0;
  }

  uint32_t max_slots = (uint32_t)(g_bar.bar2_limit >> 12);
  uint32_t slot = 0;
  /* Reserve slot 0 for flush readback */
  if (g_bar.bar2_bmp[0] == 0) g_bar.bar2_bmp[0] |= 1ULL;
  if (bmp_alloc_run(g_bar.bar2_bmp, max_slots, npages, &slot) != 0) {
    spinlock_release_irqrestore(&g_bar.lock, fl);
    return 0;
  }

  uint64_t gpu_va = (uint64_t)slot << 12;
  int rc = nv_mmu_map_range(&g_bar.bar2_vmm, gpu_va, total_sz, NV_PAGE_4K,
                            NV_MEM_TARGET_VRAM, pa_base, 0, 0, 6, 0, 0);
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
  uint64_t total_sz = (size + NV_PAGE_4K - 1ULL) & ~(NV_PAGE_4K - 1ULL);
  uint32_t slot = (uint32_t)(bar2_off >> 12);
  uint32_t npages = (uint32_t)(total_sz >> 12);

  uint64_t fl = spinlock_acquire_irqsave(&g_bar.lock);
  if (g_bar.initialized && g_bar.bar2_vmm.used && slot > 0) {
    nv_mmu_unmap_range(&g_bar.bar2_vmm, (uint64_t)slot << 12, total_sz);
    uint64_t pdb = (hw && hw->bar2_pde_base) ? hw->bar2_pde_base : g_bar.bar2_vmm.pdb_phys;
    nv_mmu_hw_flush_pdb(pdb, 0, 1);
    bmp_free_run(g_bar.bar2_bmp, (uint32_t)(g_bar.bar2_limit >> 12), slot, npages);
  }
  spinlock_release_irqrestore(&g_bar.lock, fl);
}

void nv_bar2_flush(void) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->bar2) return;
  __asm__ volatile("sfence" ::: "memory");
  (void)*(volatile const uint32_t *)hw->bar2;
}

int nv_bar1_alloc_map(uint64_t vram_phys, uint64_t size,
                      uint64_t *bar1_off_out, uint64_t *cpu_phys_out) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->ready || !hw->bar1_phys || size == 0)
    return -ENODEV;

  uint64_t aligned_off = vram_phys & (NV_PAGE_64K - 1ULL);
  uint64_t pa_base = vram_phys - aligned_off;
  uint64_t total_sz = (size + aligned_off + NV_PAGE_64K - 1ULL) & ~(NV_PAGE_64K - 1ULL);
  uint32_t nchunks = (uint32_t)(total_sz >> 16);

  uint64_t fl = spinlock_acquire_irqsave(&g_bar.lock);
  if (!g_bar.initialized || !g_bar.bar1_vmm.used) {
    spinlock_release_irqrestore(&g_bar.lock, fl);
    return -ENODEV;
  }

  /* Reserve chunk 0 [0, 64 KiB) for BAR1 selftest/flush readback, and map
   * 4K SPT pages with kind=6 so pre-existing RM SPTs are cleanly updated. */
  if (g_bar.bar1_bmp[0] == 0) g_bar.bar1_bmp[0] |= 1ULL;
  uint32_t max_chunks = (uint32_t)(g_bar.bar1_limit >> 16);
  uint32_t start_chunk = 0;
  if (bmp_alloc_run(g_bar.bar1_bmp, max_chunks, nchunks, &start_chunk) != 0) {
    spinlock_release_irqrestore(&g_bar.lock, fl);
    return -ENOSPC;
  }

  uint64_t bar1_off = (uint64_t)start_chunk << 16;
  int rc = nv_mmu_map_range(&g_bar.bar1_vmm, bar1_off, total_sz, NV_PAGE_4K,
                            NV_MEM_TARGET_VRAM, pa_base, 0, 0, 6, 0, 0);
  if (rc != 0) {
    bmp_free_run(g_bar.bar1_bmp, max_chunks, start_chunk, nchunks);
    spinlock_release_irqrestore(&g_bar.lock, fl);
    return rc;
  }
  nv_mmu_hw_flush_pdb(g_bar.bar1_vmm.pdb_phys, 0, 1);
  spinlock_release_irqrestore(&g_bar.lock, fl);

  if (bar1_off_out) *bar1_off_out = bar1_off;
  if (cpu_phys_out) *cpu_phys_out = hw->bar1_phys + bar1_off + aligned_off;
  return 0;
}

void nv_bar1_free_unmap(uint64_t bar1_off, uint64_t size) {
  if (size == 0) return;
  uint64_t total_sz = (size + NV_PAGE_64K - 1ULL) & ~(NV_PAGE_64K - 1ULL);
  uint32_t start_chunk = (uint32_t)(bar1_off >> 16);
  uint32_t nchunks = (uint32_t)(total_sz >> 16);

  uint64_t fl = spinlock_acquire_irqsave(&g_bar.lock);
  if (g_bar.initialized && g_bar.bar1_vmm.used && start_chunk > 0) {
    nv_mmu_unmap_range(&g_bar.bar1_vmm, (uint64_t)start_chunk << 16, total_sz);
    nv_mmu_hw_flush_pdb(g_bar.bar1_vmm.pdb_phys, 0, 1);
    bmp_free_run(g_bar.bar1_bmp, (uint32_t)(g_bar.bar1_limit >> 16),
                 start_chunk, nchunks);
  }
  spinlock_release_irqrestore(&g_bar.lock, fl);
}

int nv_bar1_user_map(struct process *grp, uint64_t cpu_phys, uint64_t size,
                     int cache_mode, uint64_t hint_va, uint32_t map_flags,
                     uint64_t *va_out) {
  if (!grp || !grp->as || grp->as->ver != AS_V2 || !va_out || size == 0)
    return -EINVAL;

  struct addr_space *as = grp->as;
  uint64_t rlen = (size + 0xFFFULL) & ~0xFFFULL;
  uint64_t base = 0;

  if (map_flags & VM_MAP_FIXED) {
    if (!hint_va || (hint_va & 0xFFFULL) || !vm_range_is_user(as, hint_va, rlen))
      return -EINVAL;
    (void)vm_munmap_range(grp, hint_va, rlen);
    if (vm_region_insert(as, hint_va, rlen, VM_PROT_READ | VM_PROT_WRITE,
                         VMK_FB, VM_MAP_SHARED, 0, 0) != 0)
      return -ENOMEM;
    base = hint_va;
  } else {
    uint64_t lo = USER_MMAP_BASE_V2, hi = USER_MMAP_LIMIT_V2;
    if (as->layout == VM_LAYOUT_COMPAT) {
      lo = 0x700000000000ULL;
      hi = 0x7f0000000000ULL;
    }
    if (vm_region_alloc_hole(as, lo, hi, rlen, VM_PROT_READ | VM_PROT_WRITE,
                             VMK_FB, VM_MAP_SHARED, 0, 0, &base) != 0)
      return -ENOMEM;
  }

  for (uint64_t off = 0; off < rlen; off += 4096ULL) {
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
