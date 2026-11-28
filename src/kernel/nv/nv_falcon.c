#ifdef __x86_64__

#include "nv_priv.h"
#include "nv_internal.h"

static int falcon_select(uint32_t base, uint32_t addr2_off) {
  uint32_t reg = base + addr2_off + 0x668U;
  if ((nv_rd32(reg) & 0x00000010U) != 0U) {
    nv_wr32(reg, 0x00000000U);
    for (int i = 0; i < 10000; i++) {
      if (nv_rd32(reg) & 0x00000001U)
        return 0;
      nv_udelay(1);
    }
    uart_puts("[NV] FAIL: falcon select timeout\n");
    return -110;
  }
  return 0;
}

static int falcon_reset_prep(uint32_t base) {
  (void)nv_rd32(base + 0x0F4U);
  for (int i = 0; i < 150; i++) {
    if (nv_rd32(base + 0x0F4U) & 0x80000000U)
      return 0;
    nv_udelay(1);
  }
  return 0;
}

static int falcon_wait_mem_scrubbing(uint32_t base) {
  nv_mask32(base + 0x040U, 0, 0);
  for (int i = 0; i < 20000; i++) {
    if (!(nv_rd32(base + 0x0F4U) & 0x00001000U))
      return 0;
    nv_udelay(1);
  }
  uart_puts("[NV] FAIL: falcon mem scrubbing timeout\n");
  return -110;
}

int nv_falcon_reset_and_enable(uint32_t base, int is_sec2) {
  (void)is_sec2;
  int rc = falcon_reset_prep(base);
  if (rc < 0)
    return rc;

  /* Pulse engine soft reset bit (gp102_flcn_reset_eng). */
  nv_mask32(base + 0x3C0U, 0x00000001U, 0x00000001U);
  nv_udelay(10);
  nv_mask32(base + 0x3C0U, 0x00000001U, 0x00000000U);

  rc = falcon_select(base, 0x1000U);
  if (rc < 0)
    return rc;

  rc = falcon_wait_mem_scrubbing(base);
  if (rc < 0)
    return rc;

  nv_wr32(base + 0x084U, nv_rd32(NV_PMC_BOOT_0));
  return 0;
}

int nv_falcon_disable(uint32_t base, int is_sec2) {
  (void)is_sec2;
  int rc = falcon_select(base, 0x1000U);
  if (rc < 0)
    return rc;

  nv_mask32(base + 0x048U, 0x00000003U, 0x00000000U);
  nv_wr32(base + 0x014U, 0xFFFFFFFFU);

  (void)falcon_reset_prep(base);
  nv_mask32(base + 0x3C0U, 0x00000001U, 0x00000001U);
  nv_udelay(10);
  nv_mask32(base + 0x3C0U, 0x00000001U, 0x00000000U);
  return 0;
}

int nv_falcon_dma_write(uint32_t base, const void *data, uint64_t phys_base,
                        uint32_t img_off, int mem_type, uint32_t flcn_off,
                        uint32_t len, int sec) {
  (void)data;
  const uint32_t dmalen = 256U;
  if (!len || (len & (dmalen - 1U)))
    return -22;

  uint64_t dma_addr = phys_base;
  uint32_t dma_start = 0;
  if (mem_type == NV_FLCN_MEM_DMEM) {
    dma_start = img_off;
    dma_addr += img_off;
  }

  /* ga102_flcn_dma_init: 256-byte chunk -> (ilog2(256) - 2) << 8 = 0x600 */
  uint32_t cmd = (6U << 8);
  if (mem_type == NV_FLCN_MEM_IMEM)
    cmd |= 0x00000010U;
  if (sec)
    cmd |= 0x00000004U;

  nv_wr32(base + 0x110U, (uint32_t)(dma_addr >> 8));
  nv_wr32(base + 0x128U, (uint32_t)(dma_addr >> 40));

  uint32_t dst = flcn_off;
  uint32_t src = img_off;
  while (len >= dmalen) {
    nv_wr32(base + 0x114U, dst);
    nv_wr32(base + 0x11CU, src - dma_start);
    nv_wr32(base + 0x118U, cmd);

    int done = 0;
    for (int i = 0; i < 200000; i++) {
      if (nv_rd32(base + 0x118U) & 0x00000002U) {
        done = 1;
        break;
      }
      nv_udelay(10);
    }
    if (!done) {
      uart_puts("[NV] FAIL: falcon DMA xfer timeout\n");
      return -110;
    }

    src += dmalen;
    dst += dmalen;
    len -= dmalen;
  }
  return 0;
}

int nv_falcon_boot_hs(uint32_t base, uint32_t addr2_off,
                      uint32_t dmem_sign, uint16_t engine_id, uint8_t ucode_id,
                      uint32_t boot_addr, uint32_t mbox0_in, uint32_t mbox1_in,
                      uint32_t *mbox0_out, uint32_t *mbox1_out, uint32_t timeout_ms) {
  nv_wr32(base + addr2_off + 0x210U, dmem_sign);
  nv_wr32(base + addr2_off + 0x19CU, engine_id);
  nv_wr32(base + addr2_off + 0x198U, ucode_id);
  nv_wr32(base + addr2_off + 0x180U, 0x00000001U);

  nv_wr32(base + 0x040U, mbox0_in);
  nv_wr32(base + 0x044U, mbox1_in);
  nv_wr32(base + 0x104U, boot_addr);
  nv_wr32(base + 0x100U, 0x00000002U);

  int halted = 0;
  uint64_t tries = (uint64_t)timeout_ms * 100ULL;
  for (uint64_t i = 0; i < tries; i++) {
    if (nv_rd32(base + 0x100U) & 0x00000010U) {
      halted = 1;
      break;
    }
    nv_udelay(10);
  }

  uint32_t m0 = nv_rd32(base + 0x040U);
  uint32_t m1 = nv_rd32(base + 0x044U);
  if (mbox0_out)
    *mbox0_out = m0;
  if (mbox1_out)
    *mbox1_out = m1;

  if (!halted || m0 != 0) {
    uart_puts("[NV] FAIL: falcon boot_hs halted=");
    print_int(halted);
    uart_puts(" mbox0=");
    uart_print_hex(m0);
    uart_puts(" mbox1=");
    uart_print_hex(m1);
    uart_puts("\n");
    return halted ? -5 : -110;
  }
  return 0;
}

int nv_gsp_riscv_active(void) {
  return (nv_rd32(NV_FLCN_GSP_BASE + 0x1000U + 0x388U) & 0x00000080U) != 0U;
}

#endif /* __x86_64__ */
