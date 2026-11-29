#ifndef NV_PRIV_H
#define NV_PRIV_H

#include <stdint.h>

/*
 * nv_priv.h - Shared kernel interface for the native NVIDIA AD102
 * (RTX 6000 Ada 10de:26b1, GeForce RTX 4090 10de:2684) hardware bring-up and
 * GSP-RM driver.
 *
 * Bridges the low-level PCIe/VBIOS/Falcon/GSP-RM subsystem with the upper
 * VRAM/MMU/channel/sync/DRM layer. x86_64-only at runtime; compiles cleanly
 * as inline -ENODEV stubs on ARM64.
 */

static constexpr uint16_t NV_VENDOR_NVIDIA         = 0x10DEU;
static constexpr uint16_t NV_DEV_AD102_RTX6000_ADA = 0x26B1U;
static constexpr uint16_t NV_DEV_AD102_RTX_4090    = 0x2684U;
static constexpr uint16_t NV_CHIPSET_AD102         = 0x192U;
static constexpr uint8_t  NV_MSI_VECTOR            = 0x50U;

/*
 * AD102 board table (defined in nv_pci.c).  AD102 is one chip (PMC_BOOT_42
 * chipset 0x192, read in nv_pci_probe_and_init()) shared by several boards;
 * everything that differs between them is one row here, and every field is
 * also readable at runtime so a wrong expectation is printed instead of
 * inferred:
 *
 *   device_id   PCI config space offset 0x00, bits 31:16 (10de:xxxx), the only
 *               field the probe gate uses.
 *   fb_mb       value of the FB-size register 0x1183A4 (MiB), which
 *               nv_pci_probe_and_init() reads into hw->vram_total, and the
 *               number the board's own tools report (nvidia-smi "Total").
 *               Measured, not derived: the RTX 4090 row is the 0x1183A4 read
 *               from r1 01:00 on 2026-11-29 (24564 = nvidia-smi's total).
 *               A wrong row prints MISMATCH on the next boot of that part.
 *   gpc_count / tpc_count
 *               pre-GSP fallback for NV_NOUVEAU_GETPARAM_GRAPH_UNITS.  Once
 *               GSP-RM is up hw->gpc_count/hw->tpc_count come from GSP static
 *               info (gpcInfo[].tpcMask popcount, nv_gsp.c) and win.
 *   name        pre-GSP fallback for NV_NVIF_DEVICE_V0_INFO.name; replaced by
 *               GSP static info gpuNameString as soon as GSP-RM answers.
 *
 * Keep this a table (lookup by device_id), not a chain of ifs: a new AD102
 * board is one row plus the numbers quoted from its own register read.
 */
struct nv_ad102_board {
  uint16_t    device_id;
  uint16_t    fb_mb;
  uint16_t    gpc_count;
  uint16_t    tpc_count;
  const char *name;
};

static constexpr uint32_t NV_FB_REGION_MAX = 16U;
static constexpr uint32_t NV_FW_VER_LEN    = 32U;
static constexpr uint32_t NV_GPU_NAME_LEN  = 64U;

/* Common AD102 BAR0 register offsets shared across GSP and GPU-core layers. */
static constexpr uint32_t NV_PMC_BOOT_0                  = 0x000000U;
static constexpr uint32_t NV_PMC_BOOT_42                 = 0x000A00U;
static constexpr uint32_t NV_PBUS_BAR0_WINDOW            = 0x001700U;
/* PTIMER is a 56-bit nanosecond counter split across 0x9400 (lo) and 0x9410 (hi). */
static constexpr uint32_t NV_PTIMER_TIME_0               = 0x009400U;
static constexpr uint32_t NV_PTIMER_TIME_1               = 0x009410U;
/* PRAMIN maps a 1 MiB sliding window of BAR0 directly into physical VRAM via BAR0_WINDOW. */
static constexpr uint32_t NV_PRAMIN_BASE                 = 0x700000U;
static constexpr uint32_t NV_PRAMIN_SIZE                 = 0x100000U;
static constexpr uint32_t NV_PFB_FBHUB_PCIE_FLUSH_SYSMEM = 0x100C80U;
static constexpr uint32_t NV_PFB_PRI_MMU_LOCAL_MEM_RANGE = 0x100CE0U;
static constexpr uint32_t NV_PFB_PRI_MMU_WPR2_ADDR_LO    = 0x1FA824U;
static constexpr uint32_t NV_PFB_PRI_MMU_WPR2_ADDR_HI    = 0x1FA828U;

/*
 * AD102 VFN (GA100+) virtualized interrupt controller registers (BAR0-relative).
 * Each leaf register holds 32 interrupt vectors; stride between leaf indices is 4 bytes.
 */
static constexpr uint32_t NV_VFN_INTR_BASE             = 0xB80000U;
static constexpr uint32_t NV_VFN_CPU_INTR_LEAF_BASE    = 0xB81000U;
static constexpr uint32_t NV_VFN_CPU_INTR_EN_SET_BASE  = 0xB81200U;
static constexpr uint32_t NV_VFN_CPU_INTR_EN_CLR_BASE  = 0xB81400U;
static constexpr uint32_t NV_VFN_CPU_INTR_LEAF_STRIDE  = 4U;
static constexpr uint32_t NV_VFN_CPU_INTR_TOP          = 0xB81600U;
static constexpr uint32_t NV_VFN_CPU_INTR_REARM        = 0xB81608U;
static constexpr uint32_t NV_VFN_CPU_INTR_UNARM        = 0xB81610U;
/* Legacy PCI config mirror register written after servicing an MSI on Ada. */
static constexpr uint32_t NV_PCI_MSI_REARM             = 0x088704U;

static inline uint32_t NV_VFN_CPU_INTR_LEAF(uint32_t i) {
  return NV_VFN_CPU_INTR_LEAF_BASE + NV_VFN_CPU_INTR_LEAF_STRIDE * i;
}
static inline uint32_t NV_VFN_CPU_INTR_LEAF_EN_SET(uint32_t i) {
  return NV_VFN_CPU_INTR_EN_SET_BASE + NV_VFN_CPU_INTR_LEAF_STRIDE * i;
}
static inline uint32_t NV_VFN_CPU_INTR_LEAF_EN_CLR(uint32_t i) {
  return NV_VFN_CPU_INTR_EN_CLR_BASE + NV_VFN_CPU_INTR_LEAF_STRIDE * i;
}

struct nv_fb_region {
  uint64_t base;
  uint64_t size;
};

struct nv_hw_info {
  int ready;       /* 1 once PCIe + BARs + MSI + VBIOS + WPR2 (M1) succeeded */
  int gsp_ready;   /* 1 once GSP-RM RPC + static info + P-state (M2) succeeded */

  uint16_t vendor_id;
  uint16_t device_id;
  uint8_t revision;
  uint8_t bus;
  uint8_t slot;
  uint8_t func;
  uint8_t msi_vector;

  uint64_t bar0_phys;
  uint64_t bar0_size;
  volatile void *bar0; /* 16 MiB Uncacheable (UC) register space via ioremap() */

  uint64_t bar1_phys;
  uint64_t bar1_size;
  volatile void *bar1; /* 256 MiB Write-Combining (PAT4 WC) VRAM aperture */

  uint64_t bar2_phys;  /* 64-bit BAR3 at PCI config offsets 0x1C..0x20 */
  uint64_t bar2_size;
  volatile void *bar2; /* 32 MiB Write-Combining (PAT4 WC) kernel VRAM/instmem window */

  uint64_t vram_total;
  uint64_t vram_usable_base;
  uint64_t vram_usable_size;
  uint32_t fb_region_nr;
  struct nv_fb_region fb_regions[NV_FB_REGION_MAX];

  uint64_t bar1_pde_base;
  uint64_t bar2_pde_base;

  uint32_t chipset;     /* e.g. 0x192 for AD102 */
  uint32_t arch;        /* e.g. 0x190 for Ada */
  uint32_t gpc_count;
  uint32_t tpc_count;
  uint32_t fbp_count;
  uint64_t ptimer_freq; /* Hz (normally 1,000,000,000 Hz) */

  /* Engine object classes populated from static info / AD10x defaults */
  uint32_t gpfifo_class;   /* 0xC56F (AMPERE_CHANNEL_GPFIFO_A) */
  uint32_t usermode_class; /* 0xC561 (AMPERE_USERMODE_A) */
  uint32_t ce_class;       /* 0xC7B5 (AMPERE_DMA_COPY_B) */
  uint32_t gr_class;       /* 0xC997 (ADA_A 3D graphics) */
  uint32_t comp_class;     /* 0xC9C0 (ADA_COMPUTE_A) */

  /* Internal GSP-RM root handles allocated during M2 boot */
  uint32_t internal_client;
  uint32_t internal_device;
  uint32_t internal_subdevice;

  /* Reserved FB WPR2/GSP firmware heap span near the top of VRAM */
  uint64_t fw_heap_base;
  uint64_t fw_heap_size;

  char fw_ver[NV_FW_VER_LEN];
  char gpu_name[NV_GPU_NAME_LEN];
};

typedef void (*nv_msi_sync_cb_t)(void);

/* Live clock / P-state / power telemetry populated by GSP-RM RUSD (NV00DE). */
struct nv_clock_info {
  uint32_t valid;
  uint32_t pstate;
  uint32_t gpc_mhz;
  uint32_t mclk_mhz;
  uint32_t video_mhz;
  uint32_t sm_mhz;
  uint32_t throttle;
  uint32_t gpu_busy_pct;
  uint32_t mem_busy_pct;
  uint32_t power_mw;
  int32_t  temp_c;
  uint32_t pcie_gen;
  uint32_t pcie_width;
  uint32_t power_limit_mw;
};

#ifdef __x86_64__

/* Board row for a PCI Device ID, or NULL when the part is not an AD102 board
 * this driver knows (the probe gate then refuses it).  Defined in nv_pci.c. */
const struct nv_ad102_board *nv_board_lookup(uint16_t dev);

/* Top-level driver initialization (called from main.c).
 * Safe no-op (returns -ENODEV) when no supported NVIDIA GPU is present. */
int nv_init(void);

/* Read-only hardware descriptor snapshot. */
const struct nv_hw_info *nv_get_hw_info(void);

/* BAR0 MMIO helpers. */
uint32_t nv_rd32(uint32_t reg);
void nv_wr32(uint32_t reg, uint32_t val);
uint32_t nv_mask32(uint32_t reg, uint32_t mask, uint32_t val);
uint64_t nv_rd64(uint32_t reg);
void nv_wr64(uint32_t reg, uint64_t val);
uint64_t nv_ptimer_read(void);

/* PRAMIN (1 MiB sliding BAR0 window into FB via NV_PBUS_BAR0_WINDOW). */
void nv_pramin_write(uint64_t fb_offset, const void *src, uint32_t len);
void nv_pramin_read(uint64_t fb_offset, void *dst, uint32_t len);
void nv_pramin_zero(uint64_t fb_offset, uint64_t len);

/* GSP-RM synchronous RPC interface (returns 0 on success or -errno). */
int nv_gsp_rm_alloc(uint32_t hClient, uint32_t hParent, uint32_t hObject,
                    uint32_t hClass, void *params, uint32_t params_len);
int nv_gsp_rm_ctrl(uint32_t hClient, uint32_t hObject, uint32_t cmd,
                   void *params, uint32_t params_len);
int nv_gsp_rm_free(uint32_t hClient, uint32_t hParent, uint32_t hObject);

/*
 * Update BAR1 or BAR2 PDE entry via GSP RPC (`entry_val` = 64-bit PDBE as in
 * r535/bar.c, e.g. `(pd_phys >> 4) | 0x2`; `page_shift` = 12 if <= 1 else
 * passed value).
 */
int nv_gsp_update_bar_pde(uint32_t bar_idx, uint64_t entry_val, int page_shift);

/* Clock / P-state control (boosts out of P8 idle to active P0 clocks). */
int nv_perf_boost(int enable);
int nv_gsp_get_clocks(struct nv_clock_info *out);
void nv_gsp_log_clocks(const char *tag);

/* MSI / non-stall interrupt hook for GPU semaphore/fence wakeups. */
int nv_intr_enable_nonstall(void);
void nv_msi_register_sync_cb(nv_msi_sync_cb_t cb);
void nv_msi_irq_handler(void);

/* Diagnostic LibOS log dump (LOGINIT/LOGINTR/LOGRM put + tail qwords). */
void nv_gsp_dump_logs(void);

#else /* !__x86_64__ */

static constexpr int      NV_PRIV_STUB_ENODEV   = -19;
static constexpr uint32_t NV_PRIV_STUB_BAD_RD32 = 0xFFFFFFFFU;
static constexpr uint64_t NV_PRIV_STUB_BAD_RD64 = 0xFFFFFFFFFFFFFFFFULL;

static inline int nv_init(void) { return NV_PRIV_STUB_ENODEV; }
static inline const struct nv_hw_info *nv_get_hw_info(void) { return 0; }
static inline uint32_t nv_rd32(uint32_t reg) { (void)reg; return NV_PRIV_STUB_BAD_RD32; }
static inline void nv_wr32(uint32_t reg, uint32_t val) { (void)reg; (void)val; }
static inline uint64_t nv_rd64(uint32_t reg) { (void)reg; return NV_PRIV_STUB_BAD_RD64; }
static inline void nv_wr64(uint32_t reg, uint64_t val) { (void)reg; (void)val; }
static inline int nv_gsp_get_clocks(struct nv_clock_info *out) { (void)out; return NV_PRIV_STUB_ENODEV; }
static inline void nv_gsp_log_clocks(const char *tag) { (void)tag; }
static inline void nv_gsp_dump_logs(void) {}

#endif /* __x86_64__ */

#endif /* NV_PRIV_H */
