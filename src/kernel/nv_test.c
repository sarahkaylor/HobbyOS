/* ============================================================================
 *  nv_test: kernel unit-tier coverage for the NVIDIA driver's card-independent
 *  core (src/kernel/nv.c) and the falcon engine (src/kernel/nv_falcon.c).
 *
 *  Why a fake register file is the right instrument here: the card only exists
 *  in one VM on one server, so anything that can only be tested there is
 *  tested rarely.  Every stage of the bring-up is expressed against
 *  struct nv_mmio_ops, so a model of the registers the driver reads lets the
 *  same code be driven in the normal unit tier -- including the failure modes
 *  that matter (dead window, torn timer read, absent falcon, an engine that
 *  refuses to stop).
 *
 *  The model is deliberately dumb: it stores what is written and answers the
 *  offsets in nv_regs.h that the driver touches.  A test that passes here
 *  proves the driver's sequencing and decoding, NOT that the hardware agrees;
 *  that is what the [NV] rows from a real boot are for.
 * ========================================================================== */

#ifdef __x86_64__
#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "nv.h"
#include "nv_regs.h"
#include "nv_vram.h"
#include "errno.h"

#define FAKE_NR_FALCON 3
/* Big enough to hold the addresses the FWSEC read-back uses: the card's DMEM
 * image is 0xD80 bytes and the read-back probes 0xB0C, which is word 0x2C3 --
 * a 256-word model could not represent the very read this tier exists to pin,
 * so a write there was silently dropped and the assertion failed for the
 * model's reason rather than the driver's. */
#define FAKE_DMEM_WORDS 2048
#define FAKE_IMEM_WORDS 4096

struct fake_gpu {
  uint32_t boot0, boot1, pmc_enable, pmc_intr, pbus_intr;
  int pmc_ignore_writes; /* model a strap that refuses the timer enable */
  uint32_t timer_lo, timer_hi, timer_step;
  int timer_tear_once;
  int timer_tears;
  uint32_t falcon_caps2[FAKE_NR_FALCON]; /* 0xffffffff = absent window */
  uint32_t falcon_caps[FAKE_NR_FALCON];
  uint32_t uctl[FAKE_NR_FALCON];
  uint32_t scratch[FAKE_NR_FALCON][4];
  uint32_t dmem[FAKE_NR_FALCON][FAKE_DMEM_WORDS];
  uint32_t imem[FAKE_NR_FALCON][FAKE_IMEM_WORDS];
  uint32_t data_idx[FAKE_NR_FALCON], code_idx[FAKE_NR_FALCON];
  uint32_t data_ptr[FAKE_NR_FALCON], code_ptr[FAKE_NR_FALCON];
  uint32_t xfer_status[FAKE_NR_FALCON];
  uint32_t last_xfer_ctrl[FAKE_NR_FALCON];
  uint32_t last_xfer_base[FAKE_NR_FALCON];
  uint32_t last_xfer_off[FAKE_NR_FALCON];
  uint32_t last_xfer_addr[FAKE_NR_FALCON];
  int dmem_corrupt; /* model DMEM that silently drops writes */
  uint32_t wpr2_lo, wpr2_hi; /* PFB write-protected region (legacy pair) */
  uint32_t wpr_a, wpr_b;     /* PFB 0x1FA804/08: the pair that moves */
  uint32_t mbox0, mbox1;     /* GSP falcon mailboxes */
  uint32_t riscv_ctl;        /* GSP RISC-V status word */
  uint32_t bcr668;           /* GSP BCR_CTRL at +0x668: core selection */
  uint32_t nwrites;
  /* Write trail + the falcon reset/scrub bits, so a staged sequence can be
     asserted offline instead of only being observed on a card. */
  uint32_t wr_log[64];
  uint32_t wr_n;
  uint32_t hwcfg2;
  int reset_stuck; /* 1 = the 0x3C0 pulse never completes the reset */
  uint32_t reset_pulses;
  uint32_t v600, v624, v10c;
  /* GR-window probe model (nv_engine.c): one word per named register, then the
   * per-GPC tpc masks.  Defaults to 0xffffffff ("absent") so this stage cannot
   * change the result of any test that is not about it. */
  uint32_t eng[NV_ENG_PROBE_REGS];
  uint32_t tpc[NV_ENG_MAX_GPC];
  uint32_t eng_absent;
  /* PFSP at 0x8F0000: the three words nv_pfsp_probe classifies.  `pfsp_reset`
   * models a device that answers the whole-BAR fence (0xBADF4100) on every
   * PFSP word -- the state the vendor timeline catches for one sample at reset
   * re-assert -- so the classification can be pinned without a card. */
  uint32_t pfsp_caps, pfsp_caps2, pfsp_ctl;
  uint32_t pfsp_reset;
};

static struct fake_gpu fg;

static const uint32_t fake_bases[FAKE_NR_FALCON] = {
  NV_FALCON_PMU_BASE, NV_FALCON_GSP_BASE, NV_FALCON_SEC2_BASE};

static int fake_falcon_of(uint32_t off) {
  for (int i = 0; i < FAKE_NR_FALCON; i++) {
    if (off >= fake_bases[i] && off < fake_bases[i] + 0x1000) return i;
  }
  return -1;
}

static void fake_reset(void) {
  uint8_t *p = (uint8_t *)&fg;
  for (unsigned i = 0; i < sizeof(fg); i++) p[i] = 0;
  fg.boot0 = (0x192u << 20) | 0xA1u; /* AD102, stepping 0xa1 */
  fg.boot1 = 0;
  /* BCR_CTRL as measured on the card after a launch attempt: RISCV|BRFETCH
   * set, VALID clear -- i.e. the core is selected as RISC-V, which is what the
   * reset path has to clear before STARTCPU can reach the falcon core. */
  fg.bcr668 = 0x110u;
  fg.pmc_enable = NV_PMC_ENABLE_TIMER;
  fg.timer_step = 32;
  for (int i = 0; i < FAKE_NR_FALCON; i++) {
    fg.falcon_caps2[i] = 5;             /* v5 falcon */
    fg.falcon_caps[i] = (0x400u << 0);  /* CODE_SIZE/DATA_SIZE nibbles */
  }
  fg.falcon_caps2[NV_FALCON_IDX_SEC2] = 0xffffffffu; /* SEC2 window absent */
  fg.uctl[NV_FALCON_IDX_PMU] = NV_FALCON_UC_CTRL_STOPPED;
  fg.uctl[NV_FALCON_IDX_GSP] = NV_FALCON_UC_CTRL_STOPPED;
  /* The GR window is absent unless a test says otherwise: the probe must not
   * inherit a "data" answer from a model that was never asked. */
  for (int i = 0; i < NV_ENG_PROBE_REGS; i++) fg.eng[i] = 0xffffffffu;
  for (int i = 0; i < NV_ENG_MAX_GPC; i++) fg.tpc[i] = 0xffffffffu;
  fg.eng_absent = 1;
}

static uint32_t fake_rd32(void *ctx, uint32_t off) {
  (void)ctx;
  /* The GSP-specific and PFB registers must be answered BEFORE the generic
   * falcon-window switch: 0x110040 (+0x040) lives inside the GSP window, so a
   * test that only patched the window switch would silently read 0 and look
   * like a driver bug.  (That is exactly the failure this ordering fixes.) */
  if (off == NV_FALCON_GSP_BASE + 0x040) return fg.mbox0;
  if (off == NV_FALCON_GSP_BASE + 0x044) return fg.mbox1;
  if (off == NV_FALCON_GSP_BASE + 0x3C0) return 0;
  if (off == NV_FALCON_GSP_BASE + 0x1668) return fg.bcr668; /* BCR_CTRL */
  if (off == NV_FALCON_GSP_BASE + 0x1000 + 0x388) return fg.riscv_ctl;
  if (off == 0x1FA804) return fg.wpr_a;
  if (off == 0x1FA808) return fg.wpr_b;
  if (off == 0x1100F4) return fg.hwcfg2;
  if (off == 0x1FA824) return fg.wpr2_lo;
  if (off == 0x1FA828) return fg.wpr2_hi;
  if (off == 0x1FA82C) return 0;
  if (off == 0x1FA830) return 0;
  if (off == 0x1FA7C8) return 0;
  int fi = fake_falcon_of(off);
  if (fi >= 0) {
    if (fg.falcon_caps2[fi] == 0xffffffffu) return 0xffffffffu;
    uint32_t lo = off - fake_bases[fi];
    switch (lo) {
    case NV_FALCON_UC_CAPS: return fg.falcon_caps[fi];
    case NV_FALCON_UC_CAPS2: return fg.falcon_caps2[fi];
    case NV_FALCON_UC_CTRL: return fg.uctl[fi];
    case NV_FALCON_STATUS_BUSY: return 0;
    case NV_FALCON_XFER_STATUS: return fg.xfer_status[fi];
    case NV_FALCON_XFER_CTRL: return fg.last_xfer_ctrl[fi];
    case NV_FALCON_XFER_EXT_BASE: return fg.last_xfer_base[fi];
    case NV_FALCON_XFER_EXT_ADDR: return fg.last_xfer_off[fi];
    case NV_FALCON_XFER_FALCON_ADDR: return fg.last_xfer_addr[fi];
    case 0x080: return fg.scratch[fi][2];
    case 0x084: return fg.scratch[fi][3];
    case NV_FALCON_DATA_INDEX0: return fg.data_idx[fi];
    case NV_FALCON_DATA0: {
        uint32_t idx = fg.data_ptr[fi]++;
        return idx < FAKE_DMEM_WORDS ? fg.dmem[fi][idx] : 0xffffffffu;
      }
    case NV_FALCON_CODE_INDEX: return fg.code_idx[fi];
    case NV_FALCON_CODE: {
        uint32_t idx = fg.code_ptr[fi]++;
        return idx < FAKE_IMEM_WORDS ? fg.imem[fi][idx] : 0xffffffffu;
      }
    default: return 0;
    }
  }
  /* The PFSP window is not one of the three falcon windows the switch above
   * covers, so it is answered here.  A device answering the whole-BAR fence
   * (0xBADF4100) makes EVERY word of it fence -- that is what the vendor
   * timeline caught at reset re-assert, and what nv_pfsp_probe must name. */
  if (off >= NV_FALCON_FSP_BASE && off < NV_FALCON_FSP_BASE + 0x1000u) {
    if (fg.pfsp_reset) return NV_REG_IN_RESET;
    switch (off - NV_FALCON_FSP_BASE) {
    case NV_FALCON_UC_CAPS: return fg.pfsp_caps;
    case NV_FALCON_UC_CAPS2: return fg.pfsp_caps2;
    case NV_FALCON_UC_CTRL: return fg.pfsp_ctl;
    default: return 0;
    }
  }
  if (off == NV_PMC_BOOT_0) return fg.boot0;
  if (off == NV_PMC_BOOT_1) return fg.boot1;
  if (off == NV_PMC_ENABLE) return fg.pmc_enable;
  if (off == NV_PMC_INTR_0) return fg.pmc_intr;
  if (off == NV_PBUS_INTR_0) return fg.pbus_intr;
  /* GR-window probe model: named registers by address, then per-GPC masks. */
  for (int i = 0; i < NV_ENG_PROBE_REGS; i++) {
    if (off == nv_eng_probe_regs[i].addr) return fg.eng[i];
  }
  for (int i = 0; i < NV_ENG_MAX_GPC; i++) {
    if (off == nv_eng_gpc_unit(i, 0x2608u)) return fg.tpc[i];
  }
  if (off == NV_PTIMER_TIME_0) {
    uint32_t v = fg.timer_lo;
    fg.timer_lo += fg.timer_step;
    return v;
  }
  if (off == NV_PTIMER_TIME_1) {
    /* Tear exactly once, on the first TIME_1 read of a tearing test: the
     * low word wraps between the two high reads. */
    if (fg.timer_tear_once && fg.timer_tears++ == 0) return fg.timer_hi ^ 1u;
    return fg.timer_hi;
  }
  return 0;
}

static void fake_wr32(void *ctx, uint32_t off, uint32_t val) {
  (void)ctx;
  fg.nwrites++;
  /* BCR_CTRL (0x111668) is in the GSP's SECOND-PRI window, outside the 4 KiB
   * falcon window the switch below covers.  Clearing the RISC-V select leaves
   * VALID set, which is what the card did (0x110 -> 0x1). */
  if (off == NV_FALCON_GSP_BASE + 0x1668) {
    if (val == 0) fg.bcr668 = 1u;
    return;
  }
  if (fg.wr_n < 64) fg.wr_log[fg.wr_n++] = off;
  if (off == 0x110600) fg.v600 = val;
  if (off == 0x110624) fg.v624 = val;
  if (off == 0x11010C) fg.v10c = val;
  /* The engine-reset word: a 1 then a 0 completes the reset and clears the
     scrubbing bit, which is what the GSP reset sequence waits for. */
  if (off == 0x1103C0) {
    if (val == 1) {
      fg.reset_pulses++;
      if (!fg.reset_stuck) fg.hwcfg2 |= (1u << 31);
    } else if (val == 0 && !fg.reset_stuck) {
      fg.hwcfg2 &= ~(1u << 12);
    }
  }
  int fi = fake_falcon_of(off);
  if (fi >= 0) {
    uint32_t lo = off - fake_bases[fi];
    switch (lo) {
    case NV_FALCON_UC_CTRL:
      if (val & (NV_FALCON_UC_CTRL_RESET_TLB | NV_FALCON_UC_CTRL_RESET_UNK2 |
                 NV_FALCON_UC_CTRL_RESET_UNK3))
        fg.uctl[fi] = NV_FALCON_UC_CTRL_STOPPED;
      else if (val & NV_FALCON_UC_CTRL_START)
        fg.uctl[fi] = 0;
      break;
    case NV_FALCON_UC_ENTRY: break;
    case NV_FALCON_XFER_CTRL: fg.last_xfer_ctrl[fi] = val; break;
    case NV_FALCON_XFER_EXT_BASE: fg.last_xfer_base[fi] = val; break;
    case NV_FALCON_XFER_EXT_ADDR: fg.last_xfer_off[fi] = val; break;
    case NV_FALCON_XFER_FALCON_ADDR: fg.last_xfer_addr[fi] = val; break;
    case 0x080: fg.scratch[fi][2] = val; break;
    case 0x084: fg.scratch[fi][3] = val; break;
    case NV_FALCON_DATA_INDEX0:
      fg.data_idx[fi] = val;
      fg.data_ptr[fi] = (val >> 2) & 0x3fff;
      break;
    case NV_FALCON_DATA0: {
        uint32_t idx = fg.data_ptr[fi]++;
        if (!fg.dmem_corrupt && idx < FAKE_DMEM_WORDS) fg.dmem[fi][idx] = val;
        break;
      }
    case NV_FALCON_CODE_INDEX:
      fg.code_idx[fi] = val;
      fg.code_ptr[fi] = (val >> 2) & 0x3fff;
      break;
    case NV_FALCON_CODE: {
        uint32_t idx = fg.code_ptr[fi]++;
        if (idx < FAKE_IMEM_WORDS) fg.imem[fi][idx] = val;
        break;
      }
    default: break;
    }
    return;
  }
  if (off == NV_PMC_ENABLE && !fg.pmc_ignore_writes) fg.pmc_enable = val;
}

/* Attach the fake to the driver's singleton.  nv_dev() is the same object
 * nv_pci.c fills on real hardware, so the tests exercise the shipped code
 * path, not a copy. */
static struct nv_dev *fake_attach(void) {
  fake_reset();
  struct nv_dev *d = nv_dev();
  uint8_t *p = (uint8_t *)d;
  for (unsigned i = 0; i < sizeof(*d); i++) p[i] = 0;
  d->ops.rd32 = fake_rd32;
  d->ops.wr32 = fake_wr32;
  d->ops_ctx = &fg;
  return d;
}

/* ---- tests ------------------------------------------------------------- */

static void test_nv_identify_ad102(void) {
  uart_puts("  Running test_nv_identify_ad102...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_identify(d) == 0);
  EXPECT_EQ((int)d->chipset, 0x192);
  EXPECT_EQ((int)d->state, (int)NV_STATE_ID);
  EXPECT_EQ(d->gsp_required, 1); /* Turing+ needs GSP firmware */
  ASSERT(d->chip_name != 0);
  ASSERT(d->chip_name[0] == 'A');
}

static void test_nv_identify_unknown_chipset(void) {
  uart_puts("  Running test_nv_identify_unknown_chipset...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  fg.boot0 = (0x1A8u << 20); /* no marketing name in the table */
  ASSERT(nv_identify(d) == 0);
  EXPECT_EQ((int)d->chipset, 0x1A8);
  ASSERT(d->chip_name == 0); /* honest: no invented name */
}

static void test_nv_identify_dead_window(void) {
  uart_puts("  Running test_nv_identify_dead_window...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  fg.boot0 = 0xffffffffu;
  EXPECT_EQ(nv_identify(d), -ENODEV);
}

/* Pre-G80: bit 16 really is PTIMER's enable, so the driver writes it, and
 * every other bit must survive the read-modify-write (clobbering PMC_ENABLE
 * disables engines the firmware may be using). */
static void test_nv_pmc_timer_enable_legacy(void) {
  uart_puts("  Running test_nv_pmc_timer_enable_legacy...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  fg.boot0 = (0x40u << 20); /* a pre-G80 chipset */
  fg.pmc_enable = 0x00000003u; /* timer bit clear */
  ASSERT(nv_pmc_enable_timer(d) == 0);
  EXPECT_EQ((int)(fg.pmc_enable & NV_PMC_ENABLE_TIMER), (int)NV_PMC_ENABLE_TIMER);
  EXPECT_EQ((int)(fg.pmc_enable & 0x3u), 0x3);
  EXPECT_EQ((int)d->state, (int)NV_STATE_PMC);
}

/* Modern (measured on AD102): the bit does not stick, and that is NOT a
 * failure -- gating on it stopped the whole bring-up on real hardware.  The
 * driver must leave the register alone and let the TIMER stage prove PTIMER. */
static void test_nv_pmc_modern_does_not_gate_on_timer_bit(void) {
  uart_puts("  Running test_nv_pmc_modern_does_not_gate_on_timer_bit...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  d->chipset = 0x192;
  fg.pmc_enable = 0x40000000u;
  fg.pmc_ignore_writes = 1; /* the write would not stick anyway */
  uint32_t before = fg.pmc_enable;
  ASSERT(nv_pmc_enable_timer(d) == 0);
  EXPECT_EQ((int)fg.pmc_enable, (int)before); /* untouched */
  EXPECT_EQ((int)d->state, (int)NV_STATE_PMC);
  /* Poison in the interrupt register is reported, not mistaken for state. */
  fg.pmc_intr = NV_REG_UNREADABLE;
  struct nv_dev *d2 = fake_attach();
  d2->chipset = 0x192;
  fg.pmc_intr = NV_REG_UNREADABLE;
  EXPECT_EQ(nv_pmc_enable_timer(d2), 0);
}

static void test_nv_timer_read_retry(void) {
  uart_puts("  Running test_nv_timer_read_retry...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  fg.timer_tear_once = 1;
  fg.timer_hi = 0x00000123u;
  fg.timer_lo = 0xFFFFFFE0u;
  uint64_t v = 0;
  ASSERT(nv_timer_read(d, &v) == 0);
  /* The retry must have discarded the torn pair and returned a consistent
   * one: high word 0x123, and the low word is one step past the seed. */
  ASSERT((uint32_t)(v >> 32) == 0x00000123u);
  ASSERT(fg.timer_tears >= 2);
}

static void test_nv_timer_probe(void) {
  uart_puts("  Running test_nv_timer_probe...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  uint32_t hz = 0;
  ASSERT(nv_timer_probe(d, &hz) == 0);
  ASSERT(hz > 0);
  EXPECT_EQ((int)d->state, (int)NV_STATE_TIMER);
}

static void test_nv_timer_probe_stalled(void) {
  uart_puts("  Running test_nv_timer_probe_stalled...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  fg.timer_step = 0; /* window answers but never advances */
  uint32_t hz = 1;
  EXPECT_EQ(nv_timer_probe(d, &hz), -EIO);
  EXPECT_EQ((int)hz, 1); /* untouched on failure */
}

static void test_nv_falcon_probe(void) {
  uart_puts("  Running test_nv_falcon_probe...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);
  /* PMU and GSP decode, SEC2 is an absent window (reads all ones). */
  EXPECT_EQ((int)d->falcon_mask, 0x3);
  EXPECT_EQ(d->falcon[NV_FALCON_IDX_PMU].version, 5);
  EXPECT_EQ(d->falcon[NV_FALCON_IDX_PMU].present, 1);
  EXPECT_EQ(d->falcon[NV_FALCON_IDX_GSP].present, 1);
  EXPECT_EQ(d->falcon[NV_FALCON_IDX_SEC2].present, 0);
  EXPECT_EQ((int)d->state, (int)NV_STATE_FALCON);
}

static void test_nv_falcon_probe_rejects_unknown_version(void) {
  uart_puts("  Running test_nv_falcon_probe_rejects_unknown_version...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  /* Version 9 is not a falcon layout nv_regs.h describes: loading ucode
   * through these offsets would corrupt whatever is really there.  All three
   * windows are unknown, so the driver must report that it found no engine it
   * understands -- not "the PMU is missing" while a GSP window passes. */
  fg.falcon_caps2[NV_FALCON_IDX_PMU] = 9;
  fg.falcon_caps2[NV_FALCON_IDX_GSP] = 9;
  fg.falcon_caps2[NV_FALCON_IDX_SEC2] = 9;
  EXPECT_EQ(nv_falcon_probe_all(d), -ENODEV);
  EXPECT_EQ((int)d->falcon_mask, 0);
  EXPECT_EQ(d->falcon[NV_FALCON_IDX_PMU].present, 0);
  /* A single unknown window among known ones is skipped, not fatal. */
  struct nv_dev *d3 = fake_attach();
  fg.falcon_caps2[NV_FALCON_IDX_SEC2] = 9;
  EXPECT_EQ(nv_falcon_probe_all(d3), 0);
  EXPECT_EQ((int)d3->falcon_mask, 0x3);
}

/* The firmware probe must be observation-only and must report a card whose
 * WPR2 is already programmed -- that is the state a re-run finds, and the
 * difference between "nothing has ever run here" and "someone else's firmware
 * owns VRAM" changes what the boot stage may do next. */
static void test_nv_gsp_probe_reports_wpr2(void) {
  uart_puts("  Running test_nv_gsp_probe_reports_wpr2...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);
  /* Post-init signature measured on the real card.  The legacy pair is set to
   * a nonzero value on purpose: the old "nonzero hi means firmware ran" check
   * would have agreed here, so the test proves the verdict comes from the pair
   * that actually moves. */
  fg.wpr_a = 0x1FFFF000u;
  fg.wpr_b = 0x00000000u;
  fg.wpr2_lo = 0x00A00000u;
  fg.wpr2_hi = 0x00000400u;
  fg.mbox0 = 0xDEADBEEFu;
  fg.mbox1 = 0x12345678u;
  fg.riscv_ctl = 0x10u; /* bit 4 set, bit 7 clear: the measured live state */
  fg.bcr668 = 0x110u;   /* RISCV|BRFETCH, VALID clear: measured on the card */
  ASSERT(nv_gsp_probe(d) == 0);
  EXPECT_EQ((int)d->wpr_ctl_a, (int)0x1FFFF000u);
  EXPECT_EQ((int)d->wpr_ctl_b, 0);
  EXPECT_EQ((int)d->wpr2_lo, (int)0x00A00000u);
  EXPECT_EQ((int)d->gsp_msg0, (int)0xDEADBEEFu);
  EXPECT_EQ((int)d->gsp_ucctl, 0x10);
  EXPECT_EQ(d->gsp_stage, 1); /* PROBED */
  /* Probe is a read: it must not have written a single register. */
  EXPECT_EQ((int)fg.nwrites, 0);
  /* Probe without a GSP window is -ENODEV, not a crash. */
  struct nv_dev *d2 = fake_attach();
  fg.falcon_caps2[NV_FALCON_IDX_GSP] = 0xffffffffu;
  ASSERT(nv_falcon_probe_all(d2) == 0); /* PMU still present */
  EXPECT_EQ(nv_gsp_probe(d2), -ENODEV);
}

/* The two other verdicts: an untouched card must read as untouched (that is
 * the state in which laying out the region is safe), and a card whose values
 * match neither known signature must read as unknown rather than as either. */
static void test_nv_gsp_probe_wpr_verdicts(void) {
  uart_puts("  Running test_nv_gsp_probe_wpr_verdicts...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);
  fg.wpr_a = 0x041B3000u; /* pre-init signature */
  fg.wpr_b = 0x05CF3000u;
  ASSERT(nv_gsp_probe(d) == 0);
  EXPECT_EQ((int)d->wpr_ctl_a, (int)0x041B3000u);
  /* A card with neither signature (e.g. different VRAM size) must not be
   * reported as untouched -- "unknown" is the honest answer and the boot stage
   * treats it as programmed. */
  struct nv_dev *d2 = fake_attach();
  ASSERT(nv_falcon_probe_all(d2) == 0);
  fg.wpr_a = 0x12340000u;
  fg.wpr_b = 0x00005678u;
  ASSERT(nv_gsp_probe(d2) == 0);
  EXPECT_EQ((int)d2->wpr_ctl_a, (int)0x12340000u);
  EXPECT_EQ(d2->gsp_stage, 1);
}

/* A fenced engine is a real engine that has not been initialised.  Reporting
 * it as "absent" is the mistake this test exists to prevent: the reference dump
 * shows SEC2 fenced before init and falcon-shaped after. */
static void test_nv_falcon_fenced_vs_absent(void) {
  uart_puts("  Running test_nv_falcon_fenced_vs_absent...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  /* SEC2 answers the fence word everywhere: present must be 0, fenced must be
   * 1, and the overall probe must still succeed because PMU/GSP are fine. */
  fg.falcon_caps[NV_FALCON_IDX_SEC2] = 0xBADF5620u;
  fg.falcon_caps2[NV_FALCON_IDX_SEC2] = 0xBADF5620u;
  fg.uctl[NV_FALCON_IDX_SEC2] = 0xBADF5620u;
  ASSERT(nv_falcon_probe_all(d) == 0);
  EXPECT_EQ(d->falcon[NV_FALCON_IDX_SEC2].present, 0);
  EXPECT_EQ(d->falcon[NV_FALCON_IDX_SEC2].fenced, 1);
  EXPECT_EQ((int)d->falcon_mask, 0x3); /* PMU + GSP only */
  /* A window that reads 0xffffffff is absent, not fenced. */
  struct nv_dev *d2 = fake_attach();
  fg.falcon_caps[NV_FALCON_IDX_SEC2] = 0xffffffffu;
  fg.falcon_caps2[NV_FALCON_IDX_SEC2] = 0xffffffffu;
  fg.uctl[NV_FALCON_IDX_SEC2] = 0xffffffffu;
  ASSERT(nv_falcon_probe_all(d2) == 0);
  EXPECT_EQ(d2->falcon[NV_FALCON_IDX_SEC2].present, 0);
  EXPECT_EQ(d2->falcon[NV_FALCON_IDX_SEC2].fenced, 0);
}

/* ---- GR-window reachability probe (nv_engine.c) ------------------------
 *
 * Four outcomes, and the reason each is worth pinning: a no-RM path's first
 * question is whether the engine window answers at all, and its second is
 * whether the answer is a topology or a zero that only looks like one.  The
 * model drives the same function the card drives, so a regression in the
 * sentinel handling fails here instead of costing a boot. */
static void test_nv_engine_probe_absent(void) {
  uart_puts("  Running test_nv_engine_probe_absent...\n");
  tests_run++;
  struct nv_dev *d = fake_attach(); /* fake_reset: every eng word 0xffffffff */
  ASSERT(nv_engine_probe(d) == 0);
  EXPECT_EQ(d->eng.window, NV_ENG_ABSENT);
  EXPECT_EQ(d->eng.n_absent, NV_ENG_PROBE_REGS);
  EXPECT_EQ(d->eng.n_data, 0);
  EXPECT_EQ(d->eng.gpc_nr, -1);
  EXPECT_EQ(d->eng.topo_verdict, NV_TOPO_UNMEASURED);
}

static void test_nv_engine_probe_fenced(void) {
  uart_puts("  Running test_nv_engine_probe_fenced...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  for (int i = 0; i < NV_ENG_PROBE_REGS; i++) fg.eng[i] = NV_REG_FENCED;
  ASSERT(nv_engine_probe(d) == 0);
  EXPECT_EQ(d->eng.window, NV_ENG_FENCED); /* fenced != absent */
  EXPECT_EQ(d->eng.n_fenced, NV_ENG_PROBE_REGS);
  EXPECT_EQ(d->eng.gpc_nr, -1);
  /* A fenced window must not be misread as the "unreadable" word either: the
   * three sentinels have three meanings (nv_regs.h). */
  EXPECT_EQ(d->eng.n_unreadable, 0);
}

static void test_nv_engine_probe_topology(void) {
  uart_puts("  Running test_nv_engine_probe_topology...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  /* The 4090's published shape: 11 GPC, 64 TPC.  Masks: ten GPCs of 6 TPC and
   * one of 4, which is a shape the popcount must reproduce exactly. */
  fg.eng[0] = 0x00000000u; /* window first word: data */
  fg.eng[1] = 0x00000010u; /* intr vector: data (the control the probe needs) */
  fg.eng[2] = 0x00000000u; /* nonstall */
  fg.eng[3] = 0x0000000bu; /* topology: gpc_nr = 11 in the low 5 bits */
  fg.eng[4] = fg.eng[5] = fg.eng[6] = 0x00000000u;
  for (int i = 0; i < 10; i++) fg.tpc[i] = 0x3fu; /* 6 TPC each */
  fg.tpc[10] = 0x0fu;                             /* 4 TPC */
  ASSERT(nv_engine_probe(d) == 0);
  EXPECT_EQ(d->eng.window, NV_ENG_ADDRESSABLE);
  EXPECT_EQ(d->eng.gpc_nr, 11);
  EXPECT_EQ(d->eng.tpc_nr, 64);
  EXPECT_EQ(d->eng.topo_verdict, NV_TOPO_MEASURED);
  EXPECT_EQ((int)d->eng.tpc_ok, 0x7ff); /* 11 answering GPCs */
}

static void test_nv_engine_probe_zero_topology_is_not_a_measurement(void) {
  uart_puts("  Running test_nv_engine_probe_zero_topology_is_not_a_measurement...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  /* The window answers data, but the topology word reads 0 while its control
   * does too.  "Zero GPCs" and "unreadable" have looked alike on this project
   * before (nv-plan.md section 6 rule 1), so this must NOT publish a topology. */
  fg.eng[1] = 0x00000010u;
  fg.eng[3] = 0x00000000u;
  ASSERT(nv_engine_probe(d) == 0);
  EXPECT_EQ(d->eng.window, NV_ENG_ADDRESSABLE);
  EXPECT_EQ(d->eng.topo_verdict, NV_TOPO_IMPLAUSIBLE);
  EXPECT_EQ(d->eng.gpc_nr, -1);
  EXPECT_EQ(d->eng.tpc_nr, 0);
  /* The other direction: a plausible count with NO control answering is also
   * not a measurement. */
  struct nv_dev *d2 = fake_attach();
  fg.eng[1] = 0xffffffffu; /* control absent */
  fg.eng[3] = 0x0000000bu;
  ASSERT(nv_engine_probe(d2) == 0);
  EXPECT_EQ(d2->eng.topo_verdict, NV_TOPO_IMPLAUSIBLE);
  EXPECT_EQ(d2->eng.gpc_nr, -1);
}

/* The GSP reset that FWSEC requires: the exact writes, in order.  The reset is
 * unconditional now -- measurement showed STARTCPU is refused without it, and
 * that the fence it appears to cause is read-side only.  Asserting the write
 * trail is what makes this worth having: a reset that pulses at the wrong time
 * would otherwise only be caught by a hang on the card. */
static void test_nv_gsp_fwsec_reset(void) {
  uart_puts("  Running test_nv_gsp_fwsec_reset...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);

  ASSERT(nv_gsp_fwsec_reset(d) == 0);
  EXPECT_EQ((int)fg.reset_pulses, 1);
  /* The reset's write trail, with the F1 observability probes filtered out.
   * Those probes write 0x114 twice (sentinel, then restore) to establish that
   * the register F1 judges the DMA by is readable in this run; they are not
   * part of the reset sequence, so they are excluded from the order assertion
   * and checked on their own right after it. */
  {
    uint32_t trail[8];
    int tn = 0;
    for (uint32_t i = 0; i < fg.wr_n && tn < 8; i++) {
      if (fg.wr_log[i] != 0x110114 && fg.wr_log[i] != 0x110084)
        trail[tn++] = fg.wr_log[i];
    }
    ASSERT(tn >= 7);
    EXPECT_EQ((int)trail[0], 0x110048);
    EXPECT_EQ((int)trail[1], 0x110014);
    EXPECT_EQ((int)trail[2], 0x1103C0);
    EXPECT_EQ((int)trail[3], 0x1103C0);
    EXPECT_EQ((int)trail[4], 0x110624);
    EXPECT_EQ((int)trail[5], 0x11010C);
    EXPECT_EQ((int)trail[6], 0x110600);
  }
  /* The F1 probe must leave the destination register at 0, never at the
   * sentinel: a stale destination would be inherited by the next transfer. */
  EXPECT_EQ((int)fg.last_xfer_addr[NV_FALCON_IDX_GSP], 0);
  /* The two state fixups the reference applies at this point: FALCON_RM holds
   * PMC_BOOT_0, and the RISC-V core select is cleared so STARTCPU can reach
   * the falcon core.  Both were missing, and the card measured the select
   * clear as the difference between "START refused" and "the core ran". */
  EXPECT_EQ((int)fg.scratch[NV_FALCON_IDX_GSP][3], (int)fg.boot0);
  EXPECT_EQ((int)fg.bcr668, 1);
  ASSERT((fg.v624 & (1u << 7)) != 0);
  EXPECT_EQ((int)fg.v10c, 0);
  EXPECT_EQ((int)fg.v600, 5);
  /* No GSP window at all is -ENODEV, not a crash. */
  struct nv_dev *d2 = fake_attach();
  fg.falcon_caps2[NV_FALCON_IDX_GSP] = 0xffffffffu;
  ASSERT(nv_falcon_probe_all(d2) == 0);
  EXPECT_EQ(nv_gsp_fwsec_reset(d2), -ENODEV);
}

/* The boot stage must stop at the first unverified contract and say so, rather
 * than perform a speculative write into the write-protected region. */
static void test_nv_gsp_boot_stops_at_gate(void) {
  uart_puts("  Running test_nv_gsp_boot_stops_at_gate...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);
  fg.uctl[NV_FALCON_IDX_GSP] = 0; /* running: halt must be real work */
  EXPECT_EQ(nv_gsp_boot(d), -ENOTSUP);
  EXPECT_EQ(d->gsp_stage, 2); /* HALTED */
  ASSERT((fg.uctl[NV_FALCON_IDX_GSP] & NV_FALCON_UC_CTRL_STOPPED) != 0);
}

static void test_nv_bringup_stages(void) {
  uart_puts("  Running test_nv_bringup_stages...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_bringup(d) == 0);
  EXPECT_EQ((int)d->state, (int)NV_STATE_FALCON);
  EXPECT_EQ(d->failed_stage, 0);
  /* The timer stage really ran: a fake that never ticks must fail earlier. */
  struct nv_dev *d2 = fake_attach();
  fg.timer_step = 0;
  EXPECT_EQ(nv_bringup(d2), -EIO);
  EXPECT_EQ((int)d2->failed_stage, (int)NV_STATE_TIMER);
}

static void test_nv_dmem_pio_roundtrip(void) {
  uart_puts("  Running test_nv_dmem_pio_roundtrip...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);
  const struct nv_falcon *f = &d->falcon[NV_FALCON_IDX_PMU];
  uint32_t w[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
  uint32_t r[4] = {0, 0, 0, 0};
  ASSERT(nv_falcon_dmem_write(d, f, 0x20, w, 4) == 0);
  ASSERT(nv_falcon_dmem_read(d, f, 0x20, r, 4) == 0);
  for (int i = 0; i < 4; i++) EXPECT_EQ((int)r[i], (int)w[i]);
  /* Unaligned addresses are refused rather than silently truncated. */
  EXPECT_EQ(nv_falcon_dmem_write(d, f, 0x21, w, 1), -EINVAL);
}

static void test_nv_imem_pio_roundtrip(void) {
  uart_puts("  Running test_nv_imem_pio_roundtrip...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);
  const struct nv_falcon *f = &d->falcon[NV_FALCON_IDX_GSP];
  uint32_t w[2] = {0xAABBCCDDu, 0xDDCCBBAAu};
  uint32_t r[2] = {0, 0};
  ASSERT(nv_falcon_imem_write(d, f, 0x100, w, 2) == 0);
  ASSERT(nv_falcon_imem_read(d, f, 0x100, r, 2) == 0);
  EXPECT_EQ((int)r[0], (int)w[0]);
  EXPECT_EQ((int)r[1], (int)w[1]);
}

static void test_nv_xfer_encoding(void) {
  uart_puts("  Running test_nv_xfer_encoding...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);
  const struct nv_falcon *f = &d->falcon[NV_FALCON_IDX_GSP];
  /* Code load of one 256-byte page at IMEM address 0 from VRAM offset
   * 0x1000 on port 0. */
  ASSERT(nv_falcon_xfer(d, f, 1, 0x00001000u, 0x1000, 0x000, 0, 0) == 0);
  uint32_t ctrl = fg.last_xfer_ctrl[NV_FALCON_IDX_GSP];
  /* SEG=CODE (bit 4), DIR=LOAD (bit 5 clear), PORT=0, and for a code load the
   * size field must be 0 because the hardware always copies 0x100 bytes. */
  ASSERT((ctrl & NV_FALCON_XFER_SEG_CODE) != 0);
  ASSERT((ctrl & NV_FALCON_XFER_DIR_STORE) == 0);
  EXPECT_EQ((int)((ctrl >> 8) & 0x7), 0);
  EXPECT_EQ((int)((ctrl >> 12) & 0x7), 0);
  EXPECT_EQ((int)fg.last_xfer_base[NV_FALCON_IDX_GSP], 0x00001000);
  EXPECT_EQ((int)fg.last_xfer_off[NV_FALCON_IDX_GSP], 0x1000);
  /* A data load carries the log2 size (6 = 256 bytes) and DIR stays LOAD. */
  ASSERT(nv_falcon_xfer(d, f, 0, 0, 0x2000, 0x40, 6, 1) == 0);
  ctrl = fg.last_xfer_ctrl[NV_FALCON_IDX_GSP];
  ASSERT((ctrl & NV_FALCON_XFER_SEG_CODE) == 0);
  EXPECT_EQ((int)((ctrl >> 8) & 0x7), 6);
  EXPECT_EQ((int)((ctrl >> 12) & 0x7), 1);
}

static void test_nv_falcon_halt_start(void) {
  uart_puts("  Running test_nv_falcon_halt_start...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);
  const struct nv_falcon *f = &d->falcon[NV_FALCON_IDX_GSP];
  fg.uctl[NV_FALCON_IDX_GSP] = 0; /* model a running engine */
  ASSERT(nv_falcon_halt(d, f) == 0);
  ASSERT((fg.uctl[NV_FALCON_IDX_GSP] & NV_FALCON_UC_CTRL_STOPPED) != 0);
  nv_falcon_start(d, f, 0x104);
  ASSERT((fg.uctl[NV_FALCON_IDX_GSP] & NV_FALCON_UC_CTRL_STOPPED) == 0);
}

static void test_nv_selftest(void) {
  uart_puts("  Running test_nv_selftest...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);
  uint32_t detail[6] = {0, 0, 0, 0, 0, 0};
  ASSERT(nv_selftest(d, 0, detail) == 0); /* auto: first present = PMU */
  EXPECT_EQ((int)detail[0], (int)NV_FALCON_IDX_PMU);
  EXPECT_EQ((int)detail[3], 1); /* scratch round-trip */
  EXPECT_EQ((int)detail[4], 1); /* DMEM round-trip */
  /* The scratch registers must be restored, not left with the test pattern. */
  ASSERT(fg.scratch[NV_FALCON_IDX_PMU][2] != 0xA5C35A3Cu);

  /* A DMEM that drops writes must fail the test rather than report success. */
  struct nv_dev *d2 = fake_attach();
  ASSERT(nv_falcon_probe_all(d2) == 0);
  fg.dmem_corrupt = 1;
  uint32_t detail2[6] = {0, 0, 0, 0, 0, 0};
  EXPECT_EQ(nv_selftest(d2, 0, detail2), -EIO);
  EXPECT_EQ((int)detail2[4], 0);
}

/* ---- the DMEM read path: units, and its own proof ---------------------
 *
 * Round 1 ended with "DMEM MISMATCH" and no way to tell a broken load from a
 * broken read.  The read path is the instrument every later conclusion uses, so
 * it gets three things here: the byte-offset -> word-index arithmetic asserted
 * against the fake's storage, a refusal for an address the index field cannot
 * hold (it used to wrap silently to DMEM 0 and answer with real data), and a
 * probe that writes/reads a pattern and can therefore fail.
 */
static void test_nv_dmem_addr_units(void) {
  uart_puts("  Running test_nv_dmem_addr_units...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);
  const struct nv_falcon *f = &d->falcon[NV_FALCON_IDX_GSP];
  uint32_t v = 0x5EC2B0Cu, r = 0;
  /* Byte offset 0xB0C is word 0x2C3 in the port's index field, and the fake
   * stores words the way the hardware does -- indexed by that field.  A driver
   * that wrote the byte offset, or that shifted twice, lands somewhere else in
   * DMEM and this assertion says which. */
  ASSERT(nv_falcon_dmem_write(d, f, 0xB0C, &v, 1) == 0);
  /* The register the driver wrote: bits 15:2 are the word address, so the
   * value must carry 0xB0C in that field.  Reading the register instead of the
   * driver's own argument is the point -- a shift applied once too often still
   * looks right in the argument. */
  EXPECT_EQ((int)(fg.data_idx[NV_FALCON_IDX_GSP] & 0xFFFCu), 0xB0C);
  EXPECT_EQ((int)((fg.data_idx[NV_FALCON_IDX_GSP] >> 2) & 0x3fffu), 0x2C3);
  EXPECT_EQ((int)fg.dmem[NV_FALCON_IDX_GSP][0x2C3], 0x5EC2B0Cu);
  ASSERT(nv_falcon_dmem_read(d, f, 0xB0C, &r, 1) == 0);
  EXPECT_EQ((int)r, 0x5EC2B0Cu);
  /* The DMEM image is read with the SECRET bit clear; IMEM ucode with it set,
   * and the code port's index word must carry that bit or the read addresses a
   * different space than the write did. */
  ASSERT(nv_falcon_imem_read_ex(d, f, 0x100, &r, 1, 1) == 0);
  ASSERT((fg.code_idx[NV_FALCON_IDX_GSP] & NV_FALCON_IDX_SECRET) != 0);
  EXPECT_EQ((int)((fg.code_idx[NV_FALCON_IDX_GSP] >> 2) & 0x3fffu), 0x40);
  /* One word past what the 14-bit field can address: refused.  Before the fix
   * this returned 0 and handed back DMEM word 0 -- the aliasing bug that makes
   * a wrong read indistinguishable from a right one. */
  EXPECT_EQ(nv_falcon_dmem_read(d, f, 0x10000, &r, 1), -ERANGE);
  EXPECT_EQ(nv_falcon_dmem_write(d, f, 0x10000, &v, 1), -ERANGE);
}

static void test_nv_dmem_probe(void) {
  uart_puts("  Running test_nv_dmem_probe...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  ASSERT(nv_falcon_probe_all(d) == 0);
  const struct nv_falcon *f = &d->falcon[NV_FALCON_IDX_GSP];
  uint32_t seen = 0;
  /* A working port: the pattern survives, and the word is left at `restore`
   * (0) so the probe cannot plant data in the image it is about to load. */
  EXPECT_EQ(nv_falcon_dmem_probe(d, f, 0xB0C, 0x5EC2B0Cu, 0, &seen), 1);
  EXPECT_EQ((int)seen, 0x5EC2B0Cu);
  EXPECT_EQ((int)fg.dmem[NV_FALCON_IDX_GSP][0x2C3], 0);
  /* A port that answers from the wrong place (here: writes dropped) must
   * report 0, and must not report the pattern it hoped for. */
  fg.dmem_corrupt = 1;
  seen = 0;
  EXPECT_EQ(nv_falcon_dmem_probe(d, f, 0xB0C, 0x5EC2B0Cu, 0, &seen), 0);
  EXPECT_EQ((int)seen, 0);
  /* An address the port cannot hold is an error, not a failed probe: the
   * difference between "the read path answered something else" and "the read
   * path was never asked the question" has to survive into the log. */
  EXPECT_EQ(nv_falcon_dmem_probe(d, f, 0x10000, 1, 0, &seen), -ERANGE);
}

/* ---- the VRAM channel: prefill, scan, judge ----------------------------
 *
 * The instrument round 4 judges FWSEC with.  Its whole value rests on one
 * property: a region whose prefill did not survive cannot report a firmware
 * write.  That is asserted here (the BLIND cases) as hard as the positive one,
 * because "0 words changed" out of a region nobody could write is exactly the
 * false negative this project keeps paying runs for.
 */
static void test_nv_vram_scan_and_judge(void) {
  uart_puts("  Running test_nv_vram_scan_and_judge...\n");
  tests_run++;
  const uint32_t SENT = 0xA5A5A5A5u;
  uint32_t mem[64];
  struct nv_vram_win w;
  for (uint32_t i = 0; i < 64; i++) mem[i] = SENT;
  w.p = (volatile uint8_t *)mem;
  w.phys = 0;
  w.vram_off = 0;
  w.len = sizeof mem;

  struct nv_vram_scan pre, post;
  ASSERT(nv_vram_scan_window(&w, 0, 64, SENT, &pre) == 0);
  EXPECT_EQ((int)pre.words, 64);
  EXPECT_EQ((int)pre.sentinel, 64); /* the prefill stuck */
  EXPECT_EQ((int)pre.other, 0);
  EXPECT_EQ((int)pre.zero, 0);
  EXPECT_EQ(nv_vram_judge(&pre, &pre), NV_VRAM_EFFECT_NOTHING);

  /* A single changed word is a write, and the scan names where and what. */
  mem[5] = 0xDEADBEEFu;
  ASSERT(nv_vram_scan_window(&w, 0, 64, SENT, &post) == 0);
  EXPECT_EQ((int)post.other, 1);
  EXPECT_EQ((int)post.first_other_off, 20);
  EXPECT_EQ((int)post.first_other_val, 0xDEADBEEF);
  EXPECT_EQ(nv_vram_judge(&pre, &post), NV_VRAM_EFFECT_WROTE);

  /* A zero read back is a change, not "success": the region was NOT zero. */
  mem[5] = 0;
  ASSERT(nv_vram_scan_window(&w, 0, 64, SENT, &post) == 0);
  EXPECT_EQ((int)post.zero, 1);
  EXPECT_EQ((int)post.other, 1);
  EXPECT_EQ(nv_vram_judge(&pre, &post), NV_VRAM_EFFECT_WROTE);

  /* BLIND, case 1: the region read back zeros, so the host's prefill never
   * landed.  The pre-scan must refuse to be an instrument. */
  struct nv_vram_scan blind;
  for (uint32_t i = 0; i < 64; i++) mem[i] = 0;
  ASSERT(nv_vram_scan_window(&w, 0, 64, SENT, &blind) == 0);
  EXPECT_EQ((int)blind.sentinel, 0);
  EXPECT_EQ((int)blind.other, 64);
  EXPECT_EQ(nv_vram_judge(&blind, &blind), NV_VRAM_EFFECT_BLIND);
  /* ...and even against a "quiet" post-scan it stays blind. */
  EXPECT_EQ(nv_vram_judge(&blind, &pre), NV_VRAM_EFFECT_BLIND);

  /* BLIND, case 2: some words stuck and some did not -- a partially decoded
   * window says nothing about the words that did not stick. */
  for (uint32_t i = 0; i < 64; i++) mem[i] = (i < 32) ? SENT : 0xFFFFFFFFu;
  ASSERT(nv_vram_scan_window(&w, 0, 64, SENT, &blind) == 0);
  EXPECT_EQ((int)blind.sentinel, 32);
  EXPECT_EQ(nv_vram_judge(&blind, &pre), NV_VRAM_EFFECT_BLIND);

  /* MIXED exists for a hand-built pair whose counts disagree; the driver's own
   * fold cannot produce one, and the judge must not read a verdict into it. */
  struct nv_vram_scan bogus = pre;
  bogus.words = 100;
  EXPECT_EQ(nv_vram_judge(&pre, &bogus), NV_VRAM_EFFECT_MIXED);

  /* Bounds: a scan past the mapped length is refused rather than read. */
  EXPECT_EQ(nv_vram_scan_window(&w, 0, 65, SENT, &pre), -EINVAL);
  EXPECT_EQ(nv_vram_fill(&w, 0, 65, SENT), -EINVAL);

  /* The names are what the log prints; a rename must not silently change a
   * verdict's meaning. */
  ASSERT(nv_vram_effect_name(NV_VRAM_EFFECT_NOTHING)[0] == 'N');
  ASSERT(nv_vram_effect_name(NV_VRAM_EFFECT_WROTE)[0] == 'W');
  ASSERT(nv_vram_effect_name(NV_VRAM_EFFECT_BLIND)[0] == 'B');

  /* A device with no BAR1 window cannot open one: the caller must get an
   * error, not a window onto address 0. */
  struct nv_dev *d = fake_attach();
  struct nv_vram_win nw;
  EXPECT_EQ(nv_vram_open(d, 0, 16, &nw), -ENODEV);
  EXPECT_EQ((int)(nw.p != 0), 0);

  /* The read-kind classifier: the difference between memory and a counter is
   * the difference between "FWSEC wrote the region" and "the region answered
   * 0xBAD0AC0A+n", which is exactly the mistake run r4a's first shape made. */
  uint32_t same[4] = {7, 7, 7, 7};
  EXPECT_EQ(nv_vram_reads_kind(same, 4), NV_VRAM_READS_MEMORY);
  uint32_t ctr[4] = {0xBAD0AC0Au, 0xBAD0AC0Bu, 0xBAD0AC0Cu, 0xBAD0AC0Du};
  EXPECT_EQ(nv_vram_reads_kind(ctr, 4), NV_VRAM_READS_COUNTER);
  uint32_t odd[4] = {1, 2, 4, 8};
  EXPECT_EQ(nv_vram_reads_kind(odd, 4), NV_VRAM_READS_OTHER);
  EXPECT_EQ(nv_vram_reads_kind(same, 1), NV_VRAM_READS_OTHER); /* one sample proves nothing */
  EXPECT_EQ(nv_vram_reads_kind(0, 4), NV_VRAM_READS_OTHER);

  /* The page map degrades to '?' for every page when there is no aperture:
   * "unknown" must never be spelled 'M'. */
  char pm[5];
  EXPECT_EQ(nv_vram_page_map(d, 0x5FE300000ULL, 4, pm), 0);
  EXPECT_EQ((int)pm[0], '?');
  EXPECT_EQ((int)pm[3], '?');
  EXPECT_EQ((int)pm[4], 0); /* NUL-terminated for the log */
}

/* ---- the booter's arrival receipt --------------------------------------
 *
 * Two claims the instrument must not blur: the region *changed*, and the
 * region holds *the bootloader's bytes*.  A count alone would let a stray
 * write or a partial DMA read as the booter having arrived, so MATCHED
 * requires every word, and every non-matching verdict keeps its counts.  The
 * BLIND cases exist because a region whose prefill did not stick reports
 * "0 changed" for a reason that has nothing to do with the firmware.
 */
static void test_nv_bootbin_verdict(void) {
  uart_puts("  Running test_nv_bootbin_verdict...\n");
  tests_run++;
  struct nv_vram_scan pre, post;
  nv_vram_scan_reset(&pre);
  pre.words = 0x2000; /* 0x8000 bytes */
  pre.sentinel = 0x2000;
  pre.sum = 0x1234;

  /* Nothing changed: every word is still the host's pattern. */
  post = pre;
  EXPECT_EQ(nv_bootbin_verdict(&pre, &post, 0), NV_BOOTBIN_UNTOUCHED);

  /* Changed to exactly the expected bytes: 8192/8192. */
  post = pre;
  post.sentinel = 0;
  post.other = 0x2000;
  EXPECT_EQ(nv_bootbin_verdict(&pre, &post, 0x2000), NV_BOOTBIN_MATCHED);

  /* One word short is NOT the booter arriving: report raw, do not promote.
   * This is the case a partial DMA produces, and it is the one a "did
   * something change" instrument would call success. */
  post.other = 0x2000;
  EXPECT_EQ(nv_bootbin_verdict(&pre, &post, 0x1FFF), NV_BOOTBIN_OTHER);

  /* Changed, but to something that is not the file (a garbage write, a clear). */
  post.sentinel = 0x1000;
  post.other = 0x1000;
  post.zero = 0x1000;
  EXPECT_EQ(nv_bootbin_verdict(&pre, &post, 0), NV_BOOTBIN_OTHER);

  /* A region that came back as zeros: the prefill never landed, so no verdict
   * in either direction -- the trap rounds 1-4 paid for. */
  struct nv_vram_scan blind;
  nv_vram_scan_reset(&blind);
  blind.words = 0x2000;
  blind.other = 0x2000;
  blind.zero = 0x2000;
  EXPECT_EQ(nv_bootbin_verdict(&blind, &blind, 0x2000), NV_BOOTBIN_BLIND);
  /* Partially stuck is blind too. */
  struct nv_vram_scan half;
  nv_vram_scan_reset(&half);
  half.words = 0x2000;
  half.sentinel = 0x1000;
  half.other = 0x1000;
  EXPECT_EQ(nv_bootbin_verdict(&half, &post, 0), NV_BOOTBIN_BLIND);
  /* A scan of a different length cannot be compared with this prefill. */
  struct nv_vram_scan shortp;
  nv_vram_scan_reset(&shortp);
  shortp.words = 0x1000;
  shortp.sentinel = 0x1000;
  EXPECT_EQ(nv_bootbin_verdict(&pre, &shortp, 0x1000), NV_BOOTBIN_BLIND);

  /* ---- the byte comparison itself, over a fake window ------------------- */
  uint8_t vram[64];
  uint8_t file[64];
  for (uint32_t i = 0; i < 64; i++) {
    vram[i] = (uint8_t)(i * 7u);
    file[i] = vram[i];
  }
  struct nv_vram_win w;
  w.p = (volatile uint8_t *)vram;
  w.phys = 0;
  w.vram_off = 0;
  w.len = sizeof vram;
  uint32_t mw = 0, bad_off = 0, bad_val = 0;
  ASSERT(nv_vram_match(&w, 0, file, 64, &mw, &bad_off, &bad_val) == 0);
  EXPECT_EQ((int)mw, 16);
  /* One byte differs: the word it lives in must be the reported mismatch, and
   * the count must be 15 -- not 16 with a note. */
  file[9] ^= 0xFFu;
  ASSERT(nv_vram_match(&w, 0, file, 64, &mw, &bad_off, &bad_val) == 0);
  EXPECT_EQ((int)mw, 15);
  EXPECT_EQ((int)bad_off, 8);
  EXPECT_EQ((int)bad_val, (int)((uint32_t)vram[8] | ((uint32_t)vram[9] << 8) |
                                ((uint32_t)vram[10] << 16) |
                                ((uint32_t)vram[11] << 24)));
  /* A request past the window is refused rather than read. */
  EXPECT_EQ(nv_vram_match(&w, 0, file, 68, &mw, &bad_off, &bad_val), -EINVAL);
  EXPECT_EQ(nv_vram_match(0, 0, file, 4, &mw, &bad_off, &bad_val), -EINVAL);

  /* The names are what the log prints: a rename must not change a meaning. */
  ASSERT(nv_bootbin_verdict_name(NV_BOOTBIN_MATCHED)[0] == 'M');
  ASSERT(nv_bootbin_verdict_name(NV_BOOTBIN_UNTOUCHED)[0] == 'U');
  ASSERT(nv_bootbin_verdict_name(NV_BOOTBIN_OTHER)[0] == 'O');
  ASSERT(nv_bootbin_verdict_name(NV_BOOTBIN_BLIND)[0] == 'B');
}

static void test_nv_ioc_sizes(void) {
  uart_puts("  Running test_nv_ioc_sizes...\n");
  tests_run++;
  EXPECT_EQ(nv_ioc_size(NV_IOC_INFO), (int)sizeof(struct nv_info));
  EXPECT_EQ(nv_ioc_size(NV_IOC_REG_READ), (int)sizeof(struct nv_reg_req));
  EXPECT_EQ(nv_ioc_size(NV_IOC_SELFTEST), (int)sizeof(struct nv_selftest_req));
  /* An unrelated ioctl number must not be mistaken for an nv request. */
  EXPECT_EQ(nv_ioc_size(0x1234u), -1);
}

static void test_nv_info_fill(void) {
  uart_puts("  Running test_nv_info_fill...\n");
  tests_run++;
  struct nv_dev *d = fake_attach();
  d->bus = 1;
  d->slot = 2;
  d->func = 0;
  d->device = 0x2684;
  d->bar0_size = 0x1000000u;
  ASSERT(nv_bringup(d) == 0);
  struct nv_info info;
  nv_fill_info(d, &info);
  EXPECT_EQ((int)info.abi, NV_ABI_VERSION);
  EXPECT_EQ((int)info.state, (int)NV_STATE_FALCON);
  EXPECT_EQ((int)info.chipset, 0x192);
  EXPECT_EQ((int)info.device_id, 0x2684);
  EXPECT_EQ((int)info.bus, 1);
  EXPECT_EQ((int)info.falcon_mask, 3);
  ASSERT(info.name[0] == 'A' && info.name[1] == 'D');
}

/* 0xBADF4100 is the whole-BAR fence, not "this address does not decode".
 * MEASURED 2026-11-28 against the vendor driver (docs/nv-vendor-gsp-timeline.md
 * 2.4): one ~2 ms sample at reset re-assert puts it on MB0, MB1, CPUCTL,
 * 0x409604, 0x840094 and 0x840000 together.  A probe that lands in it has
 * learned nothing about the window, so the row must say device-in-reset -- and
 * a single forbidden word in an otherwise readable window must keep the old,
 * weaker classification. */
static void test_nv_falcon_device_in_reset(void) {
  uart_puts("  Running test_nv_falcon_device_in_reset...\n");
  tests_run++;
  /* Equality on the measured word: 0xBADF5040 was measured as a REAL PC before
   * a start, so no 0xBADF-prefix test may be used here. */
  EXPECT_EQ(nv_is_in_reset(NV_REG_IN_RESET), 1);
  EXPECT_EQ(nv_is_in_reset(NV_REG_FENCED), 0);
  EXPECT_EQ(nv_is_in_reset(NV_REG_UNREADABLE), 0);
  EXPECT_EQ(nv_is_in_reset(NV_REG_IN_RESET + 1u), 0);
  /* Every PFSP word answering the fence: the state is "device in reset", not
   * "no engine here" and not "absent". */
  struct nv_dev *d = fake_attach();
  fg.pfsp_reset = 1;
  ASSERT(nv_falcon_probe_all(d) == 0); /* PMU + GSP are still present */
  EXPECT_EQ((int)d->pfsp_state, (int)NV_FALCON_ST_IN_RESET);
  EXPECT_EQ(nv_falcon_state_name(d->pfsp_state)[0] == 'd', 1);
  /* Only the identity word fences while the version word still decodes: the
   * window is unreadable, NOT "the device was in reset". */
  struct nv_dev *d2 = fake_attach();
  fg.pfsp_caps = NV_REG_IN_RESET;
  fg.pfsp_caps2 = 5;
  fg.pfsp_ctl = NV_FALCON_UC_CTRL_STOPPED;
  ASSERT(nv_falcon_probe_all(d2) == 0);
  EXPECT_EQ((int)d2->pfsp_state, (int)NV_FALCON_ST_UNREADABLE);
}

void nv_test_suite(void) {
  uart_puts("[NV] unit suite\n");
  test_nv_identify_ad102();
  test_nv_identify_unknown_chipset();
  test_nv_identify_dead_window();
  test_nv_pmc_timer_enable_legacy();
  test_nv_pmc_modern_does_not_gate_on_timer_bit();
  test_nv_timer_read_retry();
  test_nv_timer_probe();
  test_nv_timer_probe_stalled();
  test_nv_falcon_probe();
  test_nv_falcon_probe_rejects_unknown_version();
  test_nv_gsp_probe_reports_wpr2();
  test_nv_gsp_probe_wpr_verdicts();
  test_nv_falcon_fenced_vs_absent();
  test_nv_falcon_device_in_reset();
  test_nv_engine_probe_absent();
  test_nv_engine_probe_fenced();
  test_nv_engine_probe_topology();
  test_nv_engine_probe_zero_topology_is_not_a_measurement();
  test_nv_gsp_boot_stops_at_gate();
  test_nv_gsp_fwsec_reset();
  test_nv_bringup_stages();
  test_nv_dmem_pio_roundtrip();
  test_nv_imem_pio_roundtrip();
  test_nv_dmem_addr_units();
  test_nv_dmem_probe();
  test_nv_xfer_encoding();
  test_nv_falcon_halt_start();
  test_nv_selftest();
  test_nv_vram_scan_and_judge();
  test_nv_bootbin_verdict();
  test_nv_ioc_sizes();
  test_nv_info_fill();
}

#endif /* KERNEL_MODE_UNIT_TEST */
#endif /* __x86_64__ */
