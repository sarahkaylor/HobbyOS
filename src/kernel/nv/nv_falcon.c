#ifdef __x86_64__

#include "nv_priv.h"
#include "nv_internal.h"

/* Negative errno values returned by Falcon reset, DMA, and HS boot helpers. */
static constexpr int NV_ERR_IO       = -5;
static constexpr int NV_ERR_INVAL    = -22;
static constexpr int NV_ERR_TIMEDOUT = -110;

/* Falcon core register offsets relative to engine `base` (GSP or SEC2). */
static constexpr uint32_t NV_FLCN_IRQMCLR_OFF      = 0x014U;
static constexpr uint32_t NV_FLCN_MAILBOX0_OFF     = 0x040U;
static constexpr uint32_t NV_FLCN_MAILBOX1_OFF     = 0x044U;
static constexpr uint32_t NV_FLCN_ITFEN_OFF        = 0x048U;
static constexpr uint32_t NV_FLCN_OS_OFF           = 0x084U;
static constexpr uint32_t NV_FLCN_HWCFG2_OFF       = 0x0F4U;
static constexpr uint32_t NV_FLCN_CPUCTL_OFF       = 0x100U;
static constexpr uint32_t NV_FLCN_BOOTVEC_OFF      = 0x104U;
static constexpr uint32_t NV_FLCN_DMATRFBASE_OFF   = 0x110U;
static constexpr uint32_t NV_FLCN_DMATRFMOFFS_OFF  = 0x114U;
static constexpr uint32_t NV_FLCN_DMATRFCMD_OFF    = 0x118U;
static constexpr uint32_t NV_FLCN_DMATRFFBOFFS_OFF = 0x11CU;
static constexpr uint32_t NV_FLCN_DMATRFBASE1_OFF  = 0x128U;
static constexpr uint32_t NV_FLCN_ENGINE_RESET_OFF = 0x3C0U;

/* GA102/AD102 secondary (RISC-V / BROM) register bank offsets (`base + addr2_off`). */
static constexpr uint32_t NV_FLCN_ADDR2_OFF          = 0x1000U;
static constexpr uint32_t NV_FLCN_BROM_MOD_SEL_OFF   = 0x180U;
static constexpr uint32_t NV_FLCN_BROM_UCODE_ID_OFF  = 0x198U;
static constexpr uint32_t NV_FLCN_BROM_ENGIDMASK_OFF = 0x19CU;
static constexpr uint32_t NV_FLCN_BROM_PARAADDR0_OFF = 0x210U;
static constexpr uint32_t NV_RISCV_CPUCTL_OFF        = 0x388U;
static constexpr uint32_t NV_RISCV_BCR_CTRL_OFF      = 0x668U;

/* Control bits, masks, and DMA transfer parameters. */
static constexpr uint32_t NV_RISCV_BCR_CORE_FALCON     = 0x00000000U;
static constexpr uint32_t NV_RISCV_BCR_VALID           = 0x00000001U;
static constexpr uint32_t NV_RISCV_BCR_CORE_RISCV      = 0x00000010U;
static constexpr uint32_t NV_RISCV_CPUCTL_HALTED       = 0x00000010U;
static constexpr uint32_t NV_RISCV_CPUCTL_ACTIVE_STAT  = 0x00000080U;

static constexpr uint32_t NV_FLCN_HWCFG2_MEM_SCRUBBING = 0x00001000U;
static constexpr uint32_t NV_FLCN_HWCFG2_RESET_READY   = 0x80000000U;
static constexpr uint32_t NV_FLCN_ENGINE_RESET_BIT     = 0x00000001U;
static constexpr uint32_t NV_FLCN_ITFEN_ENABLE_MASK    = 0x00000003U;
static constexpr uint32_t NV_FLCN_IRQMCLR_ALL          = 0xFFFFFFFFU;
static constexpr uint32_t NV_FLCN_BROM_MOD_SEL_RSA3K   = 0x00000001U;
static constexpr uint32_t NV_FLCN_CPUCTL_STARTCPU      = 0x00000002U;
static constexpr uint32_t NV_FLCN_CPUCTL_HALTED        = 0x00000010U;

static constexpr uint32_t NV_FLCN_DMA_CHUNK_BYTES   = 256U;
/* DMATRFCMD size field encodes (ilog2(chunk_bytes) - 2) << 8 = 6 << 8 (0x600) for 256 B. */
static constexpr uint32_t NV_FLCN_DMA_CMD_SIZE_256  = 6U << 8;
static constexpr uint32_t NV_FLCN_DMA_CMD_IMEM      = 0x00000010U;
static constexpr uint32_t NV_FLCN_DMA_CMD_SEC       = 0x00000004U;
static constexpr uint32_t NV_FLCN_DMA_CMD_IDLE      = 0x00000002U;
static constexpr uint32_t NV_FLCN_DMA_BASE_LO_SHIFT = 8U;
static constexpr uint32_t NV_FLCN_DMA_BASE_HI_SHIFT = 40U;

/* Polling limits and delay intervals. */
static constexpr int      NV_FLCN_SELECT_POLL_MAX     = 10000;
static constexpr int      NV_FLCN_RESET_PREP_POLL_MAX = 150;
static constexpr int      NV_FLCN_SCRUB_POLL_MAX      = 20000;
static constexpr int      NV_FLCN_DMA_POLL_MAX        = 200000;
static constexpr uint64_t NV_FLCN_POLL_STEP_SHORT_US  = 1ULL;
static constexpr uint64_t NV_FLCN_POLL_STEP_LONG_US   = 10ULL;
static constexpr uint64_t NV_FLCN_RESET_PULSE_US      = 10ULL;
static constexpr uint64_t NV_FLCN_HS_POLLS_PER_MS     = 100ULL;

/*
 * Switch a dual-core (Falcon + RISC-V) engine from RISC-V back to Falcon mode
 * via BCR_CTRL (`base + addr2_off + 0x668`) and wait for VALID to latch.
 */
static int falcon_select(uint32_t base, uint32_t addr2_off) {
  uint32_t reg = base + addr2_off + NV_RISCV_BCR_CTRL_OFF;
  if ((nv_rd32(reg) & NV_RISCV_BCR_CORE_RISCV) != 0U) {
    nv_wr32(reg, NV_RISCV_BCR_CORE_FALCON);
    for (int i = 0; i < NV_FLCN_SELECT_POLL_MAX; i++) {
      if (nv_rd32(reg) & NV_RISCV_BCR_VALID)
        return 0;
      nv_udelay(NV_FLCN_POLL_STEP_SHORT_US);
    }
    uart_puts("[NV] FAIL: falcon select timeout\n");
    return NV_ERR_TIMEDOUT;
  }
  return 0;
}

static int falcon_reset_prep(uint32_t base) {
  (void)nv_rd32(base + NV_FLCN_HWCFG2_OFF);
  for (int i = 0; i < NV_FLCN_RESET_PREP_POLL_MAX; i++) {
    if (nv_rd32(base + NV_FLCN_HWCFG2_OFF) & NV_FLCN_HWCFG2_RESET_READY)
      return 0;
    nv_udelay(NV_FLCN_POLL_STEP_SHORT_US);
  }
  return 0;
}

static int falcon_wait_mem_scrubbing(uint32_t base) {
  nv_mask32(base + NV_FLCN_MAILBOX0_OFF, 0U, 0U);
  for (int i = 0; i < NV_FLCN_SCRUB_POLL_MAX; i++) {
    if (!(nv_rd32(base + NV_FLCN_HWCFG2_OFF) & NV_FLCN_HWCFG2_MEM_SCRUBBING))
      return 0;
    nv_udelay(NV_FLCN_POLL_STEP_SHORT_US);
  }
  uart_puts("[NV] FAIL: falcon mem scrubbing timeout\n");
  return NV_ERR_TIMEDOUT;
}

int nv_falcon_reset_and_enable(uint32_t base, int is_sec2) {
  (void)is_sec2;
  int rc = falcon_reset_prep(base);
  if (rc < 0)
    return rc;

  /* Pulse engine soft reset bit (gp102_flcn_reset_eng). */
  nv_mask32(base + NV_FLCN_ENGINE_RESET_OFF, NV_FLCN_ENGINE_RESET_BIT, NV_FLCN_ENGINE_RESET_BIT);
  nv_udelay(NV_FLCN_RESET_PULSE_US);
  nv_mask32(base + NV_FLCN_ENGINE_RESET_OFF, NV_FLCN_ENGINE_RESET_BIT, 0U);

  rc = falcon_select(base, NV_FLCN_ADDR2_OFF);
  if (rc < 0)
    return rc;

  rc = falcon_wait_mem_scrubbing(base);
  if (rc < 0)
    return rc;

  nv_wr32(base + NV_FLCN_OS_OFF, nv_rd32(NV_PMC_BOOT_0));
  return 0;
}

int nv_falcon_disable(uint32_t base, int is_sec2) {
  (void)is_sec2;
  int rc = falcon_select(base, NV_FLCN_ADDR2_OFF);
  if (rc < 0)
    return rc;

  nv_mask32(base + NV_FLCN_ITFEN_OFF, NV_FLCN_ITFEN_ENABLE_MASK, 0U);
  nv_wr32(base + NV_FLCN_IRQMCLR_OFF, NV_FLCN_IRQMCLR_ALL);

  (void)falcon_reset_prep(base);
  nv_mask32(base + NV_FLCN_ENGINE_RESET_OFF, NV_FLCN_ENGINE_RESET_BIT, NV_FLCN_ENGINE_RESET_BIT);
  nv_udelay(NV_FLCN_RESET_PULSE_US);
  nv_mask32(base + NV_FLCN_ENGINE_RESET_OFF, NV_FLCN_ENGINE_RESET_BIT, 0U);
  return 0;
}

/*
 * Load a 256-byte-aligned firmware segment from host physical sysmem into
 * Falcon IMEM or DMEM using the engine's internal DMA controller. The 48-bit
 * DMA base is split across DMATRFBASE (addr >> 8) and DMATRFBASE1 (addr >> 40);
 * DMEM transfers bias the base by `img_off` so DMATRFFBOFFS starts at 0. Each
 * 256 B chunk triggers DMATRFCMD (with IMEM and SEC flags as needed) and polls
 * DMATRFCMD.IDLE before advancing.
 */
int nv_falcon_dma_write(uint32_t base, const void *data, uint64_t phys_base,
                        uint32_t img_off, int mem_type, uint32_t flcn_off,
                        uint32_t len, int sec) {
  (void)data;
  if (!len || (len & (NV_FLCN_DMA_CHUNK_BYTES - 1U)))
    return NV_ERR_INVAL;

  uint64_t dma_addr = phys_base;
  uint32_t dma_start = 0;
  if (mem_type == NV_FLCN_MEM_DMEM) {
    dma_start = img_off;
    dma_addr += img_off;
  }

  uint32_t cmd = NV_FLCN_DMA_CMD_SIZE_256;
  if (mem_type == NV_FLCN_MEM_IMEM)
    cmd |= NV_FLCN_DMA_CMD_IMEM;
  if (sec)
    cmd |= NV_FLCN_DMA_CMD_SEC;

  nv_wr32(base + NV_FLCN_DMATRFBASE_OFF, (uint32_t)(dma_addr >> NV_FLCN_DMA_BASE_LO_SHIFT));
  nv_wr32(base + NV_FLCN_DMATRFBASE1_OFF, (uint32_t)(dma_addr >> NV_FLCN_DMA_BASE_HI_SHIFT));

  uint32_t dst = flcn_off;
  uint32_t src = img_off;
  while (len >= NV_FLCN_DMA_CHUNK_BYTES) {
    nv_wr32(base + NV_FLCN_DMATRFMOFFS_OFF, dst);
    nv_wr32(base + NV_FLCN_DMATRFFBOFFS_OFF, src - dma_start);
    nv_wr32(base + NV_FLCN_DMATRFCMD_OFF, cmd);

    int done = 0;
    for (int i = 0; i < NV_FLCN_DMA_POLL_MAX; i++) {
      if (nv_rd32(base + NV_FLCN_DMATRFCMD_OFF) & NV_FLCN_DMA_CMD_IDLE) {
        done = 1;
        break;
      }
      nv_udelay(NV_FLCN_POLL_STEP_LONG_US);
    }
    if (!done) {
      uart_puts("[NV] FAIL: falcon DMA xfer timeout\n");
      return NV_ERR_TIMEDOUT;
    }

    src += NV_FLCN_DMA_CHUNK_BYTES;
    dst += NV_FLCN_DMA_CHUNK_BYTES;
    len -= NV_FLCN_DMA_CHUNK_BYTES;
  }
  return 0;
}

/*
 * Boot Heavy-Secure (HS) ucode via the engine's BROM RSA-3K PKC verifier.
 * Programs the DMEM signature offset (`dmem_sign`), engine ID mask, ucode ID,
 * and RSA-3K mode in the `addr2` BROM bank, passes input arguments through
 * MAILBOX0/MAILBOX1, sets BOOTVEC, and asserts CPUCTL.STARTCPU. Polls until
 * CPUCTL.HALTED sets; by NVIDIA HS convention, MAILBOX0 == 0 indicates success
 * while non-zero MAILBOX0/MAILBOX1 report the ucode failure code.
 */
int nv_falcon_boot_hs(uint32_t base, uint32_t addr2_off,
                      uint32_t dmem_sign, uint16_t engine_id, uint8_t ucode_id,
                      uint32_t boot_addr, uint32_t mbox0_in, uint32_t mbox1_in,
                      uint32_t *mbox0_out, uint32_t *mbox1_out, uint32_t timeout_ms) {
  nv_wr32(base + addr2_off + NV_FLCN_BROM_PARAADDR0_OFF, dmem_sign);
  nv_wr32(base + addr2_off + NV_FLCN_BROM_ENGIDMASK_OFF, engine_id);
  nv_wr32(base + addr2_off + NV_FLCN_BROM_UCODE_ID_OFF, ucode_id);
  nv_wr32(base + addr2_off + NV_FLCN_BROM_MOD_SEL_OFF, NV_FLCN_BROM_MOD_SEL_RSA3K);

  nv_wr32(base + NV_FLCN_MAILBOX0_OFF, mbox0_in);
  nv_wr32(base + NV_FLCN_MAILBOX1_OFF, mbox1_in);
  nv_wr32(base + NV_FLCN_BOOTVEC_OFF, boot_addr);
  nv_wr32(base + NV_FLCN_CPUCTL_OFF, NV_FLCN_CPUCTL_STARTCPU);

  int halted = 0;
  uint64_t tries = (uint64_t)timeout_ms * NV_FLCN_HS_POLLS_PER_MS;
  for (uint64_t i = 0; i < tries; i++) {
    if (nv_rd32(base + NV_FLCN_CPUCTL_OFF) & NV_FLCN_CPUCTL_HALTED) {
      halted = 1;
      break;
    }
    nv_udelay(NV_FLCN_POLL_STEP_LONG_US);
  }

  uint32_t m0 = nv_rd32(base + NV_FLCN_MAILBOX0_OFF);
  uint32_t m1 = nv_rd32(base + NV_FLCN_MAILBOX1_OFF);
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
    return halted ? NV_ERR_IO : NV_ERR_TIMEDOUT;
  }
  return 0;
}

int nv_gsp_riscv_active(void) {
  return (nv_rd32(NV_FLCN_GSP_BASE + NV_FLCN_ADDR2_OFF + NV_RISCV_CPUCTL_OFF) &
          NV_RISCV_CPUCTL_ACTIVE_STAT) != 0U;
}

int nv_gsp_riscv_halted(void) {
  return (nv_rd32(NV_FLCN_GSP_BASE + NV_FLCN_ADDR2_OFF + NV_RISCV_CPUCTL_OFF) &
          NV_RISCV_CPUCTL_HALTED) != 0U;
}

#endif /* __x86_64__ */
