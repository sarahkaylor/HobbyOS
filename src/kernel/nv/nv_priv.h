#ifndef NV_PRIV_H
#define NV_PRIV_H

#include <stdint.h>

/*
 * nv_priv.h - Shared kernel interface for the native NVIDIA Ada (AD102: RTX
 * 6000 Ada, RTX 4090) and Blackwell (GB202: RTX 5090) bring-up and GSP-RM
 * driver.
 *
 * Bridges the low-level PCIe/VBIOS/FSP/Falcon/GSP-RM subsystem with the upper
 * VRAM/MMU/channel/sync/DRM layer. x86_64-only at runtime; compiles cleanly
 * as inline -ENODEV stubs on ARM64.
 */

static constexpr uint16_t NV_VENDOR_NVIDIA         = 0x10DEU;
static constexpr uint16_t NV_DEV_AD102_RTX6000_ADA = 0x26B1U;
static constexpr uint16_t NV_DEV_AD102_RTX4090     = 0x2684U;
static constexpr uint16_t NV_DEV_GB202_RTX5090     = 0x2B85U;
static constexpr uint8_t  NV_MSI_VECTOR            = 0x50U;

/*
 * PMC_BOOT_42 architecture and chipset IDs.
 * Note: NVIDIA arch IDs are NOT monotonic with feature generation — Hopper
 * (0x180) < Ada (0x190) < Blackwell GB10x (0x1A0) < GB20x (0x1B0). Always use
 * nv_arch_is_hopper_plus() instead of `arch >= NV_ARCH_HOPPER`.
 */
static constexpr uint32_t NV_ARCH_HOPPER          = 0x180U;
static constexpr uint32_t NV_ARCH_ADA             = 0x190U;
static constexpr uint32_t NV_ARCH_BLACKWELL_GB100 = 0x1A0U;
static constexpr uint32_t NV_ARCH_BLACKWELL       = 0x1B0U;

static constexpr uint32_t NV_CHIPSET_AD102        = 0x192U;
static constexpr uint32_t NV_CHIPSET_GB202        = 0x1B2U;

static constexpr uint8_t  NV_MMU_VER_2            = 2U; /* Turing/Ampere/Ada 5-level 49-bit VA */
static constexpr uint8_t  NV_MMU_VER_3            = 3U; /* Hopper/Blackwell 6-level 57-bit VA */

static inline int nv_arch_is_hopper_plus(uint32_t arch) {
  return arch == NV_ARCH_HOPPER || arch >= NV_ARCH_BLACKWELL_GB100;
}

static inline int nv_arch_is_blackwell(uint32_t arch) {
  return arch >= NV_ARCH_BLACKWELL_GB100;
}

/*
 * Decode NV_PFB_PRI_MMU_LOCAL_MEM_RANGE (0x100CE0) into usable VRAM bytes
 * (matches OpenRM/nouveau ga100_fb_vidmem_size). Bits [3:0] encode scale,
 * bits [9:4] encode magnitude in MiB * 2^scale, and bit 30 indicates ECC
 * mode (1/16th of physical VRAM reserved for ECC check bits, e.g. 48 GiB
 * RTX 6000 Ada -> 45 GiB usable when ECC is active).
 */
static inline uint64_t nv_decode_local_mem_range(uint32_t reg) {
  uint32_t scale = reg & 0xFU;
  uint32_t mag   = (reg >> 4) & 0x3FU;
  uint32_t ecc   = (reg >> 30) & 0x1U;
  if (mag == 0U || scale > 15U)
    return 0ULL;
  uint64_t bytes = ((uint64_t)mag) << (scale + 20U);
  if (ecc)
    bytes = (bytes / 16ULL) * 15ULL;
  return bytes;
}

static constexpr uint32_t NV_FB_REGION_MAX = 16U;
static constexpr uint32_t NV_FW_VER_LEN    = 32U;
static constexpr uint32_t NV_GPU_NAME_LEN  = 64U;

/* Common Ada/Blackwell BAR0 register offsets shared across GSP and GPU-core layers. */
static constexpr uint32_t NV_PMC_BOOT_0                  = 0x000000U;
static constexpr uint32_t NV_PMC_BOOT_42                 = 0x000A00U;
static constexpr uint32_t NV_PBUS_BAR0_WINDOW            = 0x001700U;
/* Hopper/Blackwell relocated PRAMIN BAR0 window register (bits [21:0], 64 KiB shift). */
static constexpr uint32_t NV_XAL_EP_BAR0_WINDOW          = 0x10FD40U;
/* PTIMER is a 56-bit nanosecond counter split across 0x9400 (lo) and 0x9410 (hi). */
static constexpr uint32_t NV_PTIMER_TIME_0               = 0x009400U;
static constexpr uint32_t NV_PTIMER_TIME_1               = 0x009410U;
/* Hopper/Blackwell PCI config space MMIO mirror (replaced legacy 0x088000). */
static constexpr uint32_t NV_EP_PCFGM_BASE               = 0x092000U;
static constexpr uint32_t NV_EP_PCFGM_SIZE               = 0x001000U;
/* PRAMIN maps a 1 MiB sliding window of BAR0 directly into physical VRAM. */
static constexpr uint32_t NV_PRAMIN_BASE                 = 0x700000U;
static constexpr uint32_t NV_PRAMIN_SIZE                 = 0x100000U;
static constexpr uint32_t NV_PFB_FBHUB_PCIE_FLUSH_SYSMEM = 0x100C80U;
/* GB202 FBHUB sysmem flush page physical address registers (raw unshifted 64-bit PA). */
static constexpr uint32_t NV_PFB_FBHUB0_PCIE_FLUSH_SYSMEM_ADDR_LO = 0x8A1D58U;
static constexpr uint32_t NV_PFB_FBHUB0_PCIE_FLUSH_SYSMEM_ADDR_HI = 0x8A1D5CU;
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
  uint16_t subsystem_vendor_id;
  uint16_t subsystem_device_id;
  uint32_t pci_class; /* 24-bit (base << 16 | sub << 8 | prog_if), e.g. 0x030000 */
  uint8_t revision;
  uint8_t bus;
  uint8_t slot;
  uint8_t func;
  uint8_t msi_vector;

  uint64_t bar0_phys;
  uint64_t bar0_size;
  volatile void *bar0; /* 16 MiB (Ada) or 64 MiB (Blackwell) UC register space */

  uint64_t bar1_phys;
  uint64_t bar1_size;        /* Full PCI BAR1 aperture (e.g. 256 MiB or 32 GiB ReBAR) */
  uint64_t bar1_mapped_size; /* Kernel ioremap_wc window (capped <= 256 MiB) */
  volatile void *bar1;       /* Write-Combining (PAT4 WC) kernel BAR1 window */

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

  uint32_t chipset;     /* e.g. 0x192 (AD102) or 0x1B2 (GB202) */
  uint32_t arch;        /* e.g. 0x190 (Ada) or 0x1B0 (Blackwell) */
  uint8_t  mmu_ver;     /* NV_MMU_VER_2 (Ada 49-bit) or NV_MMU_VER_3 (Blackwell 57-bit) */
  uint32_t gpc_count;
  uint32_t tpc_count;
  uint32_t fbp_count;
  uint64_t ptimer_freq; /* Hz (normally 1,000,000,000 Hz) */

  /* Engine object classes populated from architecture defaults (AD10x / GB20x) */
  uint32_t gpfifo_class;   /* 0xC56F (AD10x) / 0xCA6F (GB20x) */
  uint32_t usermode_class; /* 0xC561 (AD10x) / 0xC761 (GB20x) */
  uint32_t ce_class;       /* 0xC7B5 (AD10x) / 0xCAB5 (GB20x) */
  uint32_t gr_class;       /* 0xC997 (AD10x) / 0xCE97 (GB20x) */
  uint32_t comp_class;     /* 0xC9C0 (AD10x) / 0xCEC0 (GB20x) */
  uint32_t i2m_class;      /* 0xA140 (AD10x) / 0xCD40 (GB20x) */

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

/* Top-level driver initialization (called from main.c).
 * Safe no-op (returns -ENODEV) when no supported NVIDIA GPU is present. */
int nv_init(void);

/* Cleanly unload GSP-RM (UNLOADING_GUEST_DRIVER RPC, RISC-V halt / WPR2
 * teardown, and PCI MSI/Bus-Master quiesce) before VM shutdown or reset so
 * Blackwell/Ada GPUs never wedge on VFIO FLR. Safe idempotent no-op when no
 * GPU is initialized or already unloaded. */
int nv_gsp_unload(void);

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

/* Diagnostic LibOS log dump and async msgq event draining. */
void nv_gsp_dump_logs(void);
int  nv_gsp_has_pending_events(void);
void nv_gsp_drain_events(void);

#else /* !__x86_64__ */

static constexpr int      NV_PRIV_STUB_ENODEV   = -19;
static constexpr uint32_t NV_PRIV_STUB_BAD_RD32 = 0xFFFFFFFFU;
static constexpr uint64_t NV_PRIV_STUB_BAD_RD64 = 0xFFFFFFFFFFFFFFFFULL;

static inline int nv_init(void) { return NV_PRIV_STUB_ENODEV; }
static inline int nv_gsp_unload(void) { return 0; }
static inline const struct nv_hw_info *nv_get_hw_info(void) { return 0; }
static inline uint32_t nv_rd32(uint32_t reg) { (void)reg; return NV_PRIV_STUB_BAD_RD32; }
static inline void nv_wr32(uint32_t reg, uint32_t val) { (void)reg; (void)val; }
static inline uint64_t nv_rd64(uint32_t reg) { (void)reg; return NV_PRIV_STUB_BAD_RD64; }
static inline void nv_wr64(uint32_t reg, uint64_t val) { (void)reg; (void)val; }
static inline int nv_gsp_get_clocks(struct nv_clock_info *out) { (void)out; return NV_PRIV_STUB_ENODEV; }
static inline void nv_gsp_log_clocks(const char *tag) { (void)tag; }
static inline void nv_gsp_dump_logs(void) {}
static inline int  nv_gsp_has_pending_events(void) { return 0; }
static inline void nv_gsp_drain_events(void) {}

#endif /* __x86_64__ */

#endif /* NV_PRIV_H */
