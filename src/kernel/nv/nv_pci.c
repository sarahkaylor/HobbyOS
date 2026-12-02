#ifdef __x86_64__

#include "nv_priv.h"
#include "nv_internal.h"
#include "kmem.h"
#include "frame.h"
#include "lock.h"
#include "gic.h"

/* Negative errno values returned by probe/allocation helpers. */
static constexpr int NV_ERR_IO    = -5;
static constexpr int NV_ERR_NOMEM = -12;
static constexpr int NV_ERR_NODEV = -19;
static constexpr int NV_ERR_INVAL = -22;

/* Common bit-width and alignment constants for register/byte-lane packing. */
static constexpr uint32_t BITS_PER_BYTE    = 8U;
static constexpr uint32_t BYTE_SHIFT_1     = 8U;
static constexpr uint32_t BYTE_SHIFT_2     = 16U;
static constexpr uint32_t BYTE_SHIFT_3     = 24U;
static constexpr uint32_t DWORD_BITS       = 32U;
static constexpr uint32_t DWORD_BYTES      = 4U;
static constexpr uint32_t DWORD_ALIGN_MASK = 3U;
static constexpr uint32_t WORD_ALIGN_MASK  = 2U;
static constexpr uint32_t MASK_U8          = 0xFFU;
static constexpr uint32_t MASK_U16         = 0xFFFFU;
static constexpr uint32_t MASK_U32         = 0xFFFFFFFFU;
static constexpr uint32_t NV_MIB_SHIFT     = 20U;

/* Legacy x86 PCI Configuration Mechanism #1 (I/O ports 0xCF8/0xCFC). */
static constexpr uint16_t PCI_CFG_ADDR_PORT   = 0x0CF8U;
static constexpr uint16_t PCI_CFG_DATA_PORT   = 0x0CFCU;
static constexpr uint32_t PCI_CFG_ADDR_ENABLE = 1U << 31;
static constexpr uint32_t PCI_CFG_BUS_SHIFT   = 16U;
static constexpr uint32_t PCI_CFG_SLOT_SHIFT  = 11U;
static constexpr uint32_t PCI_CFG_FUNC_SHIFT  = 8U;
static constexpr uint32_t PCI_CFG_REG_MASK    = 0xFCU;

/* Standard PCI configuration space offsets, scan bounds, and header bits. */
static constexpr int      PCI_MAX_BUS          = 256;
static constexpr int      PCI_MAX_SLOT         = 32;
static constexpr int      PCI_MAX_FUNC         = 8;
static constexpr uint16_t PCI_VENDOR_INVALID   = 0xFFFFU;
static constexpr uint32_t PCI_DEV_ID_SHIFT     = 16U;
static constexpr uint8_t  PCI_CFG_VENDOR_ID    = 0x00U;
static constexpr uint8_t  PCI_CFG_COMMAND      = 0x04U;
static constexpr uint8_t  PCI_CFG_STATUS       = 0x06U;
static constexpr uint8_t  PCI_CFG_REVISION_ID  = 0x08U;
static constexpr uint8_t  PCI_CFG_CLASS_REV    = 0x08U;
static constexpr uint8_t  PCI_CFG_HEADER_TYPE  = 0x0EU;
static constexpr uint8_t  PCI_CFG_BAR0         = 0x10U;
static constexpr uint8_t  PCI_CFG_BAR4         = 0x20U;
static constexpr uint8_t  PCI_CFG_BAR5         = 0x24U;
static constexpr uint8_t  PCI_CFG_SUBSYS_VID   = 0x2CU;
static constexpr uint8_t  PCI_CFG_CAP_PTR      = 0x34U;
static constexpr uint8_t  PCI_HDR_MULTIFUNC    = 0x80U;
static constexpr uint32_t PCI_CLASS_BASE_SHIFT = 24U;
static constexpr uint32_t PCI_CLASS_SUB_SHIFT  = 16U;
static constexpr uint8_t  PCI_CLASS_DISPLAY    = 0x03U;
static constexpr uint8_t  PCI_SUBCLASS_VGA     = 0x00U;
static constexpr uint8_t  PCI_SUBCLASS_3D      = 0x02U;
static constexpr uint16_t PCI_CMD_IO_SPACE     = 0x0001U;
static constexpr uint16_t PCI_CMD_MEM_SPACE    = 0x0002U;
static constexpr uint16_t PCI_CMD_BUS_MASTER   = 0x0004U;
static constexpr uint16_t PCI_CMD_DECODE_MASK  = PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE;
static constexpr uint16_t PCI_CMD_INTX_DISABLE = 1U << 10;
static constexpr uint16_t PCI_STATUS_CAP_LIST  = 1U << 4;

/* PCI BAR decoding and sizing fields. */
static constexpr uint32_t PCI_BAR_IO_SPACE_BIT  = 0x01U;
static constexpr uint32_t PCI_BAR_TYPE_MASK     = 0x06U;
static constexpr uint32_t PCI_BAR_TYPE_64BIT    = 0x04U;
static constexpr uint64_t PCI_BAR_MEM_ADDR_MASK = ~0xFULL;
static constexpr uint8_t  PCI_BAR_STRIDE_32     = 4U;
static constexpr uint8_t  PCI_BAR_STRIDE_64     = 8U;

/* PCI capability list traversal and capability-specific offsets/bits. */
static constexpr int      PCI_CAP_WALK_LIMIT  = 64;
static constexpr uint8_t  PCI_CAP_MIN_OFFSET  = 0x40U;
static constexpr uint8_t  PCI_CAP_NEXT_OFF    = 1U;
static constexpr uint8_t  PCI_CAP_ID_PM       = 0x01U;
static constexpr uint8_t  PCI_CAP_ID_MSI      = 0x05U;
static constexpr uint8_t  PCI_CAP_ID_PCIE     = 0x10U;
static constexpr uint8_t  PCI_CAP_ID_MSIX     = 0x11U;

static constexpr uint8_t  PCI_PM_CSR_OFF      = 4U;
static constexpr uint16_t PCI_PM_STATE_MASK   = 0x0003U;
static constexpr uint64_t PCI_PM_D0_SETTLE_MS = 10ULL;

static constexpr uint8_t  PCI_MSIX_CTL_OFF    = 2U;
static constexpr uint16_t PCI_MSIX_CTL_ENABLE = 0x8000U;

static constexpr uint8_t  PCI_MSI_CTL_OFF      = 2U;
static constexpr uint8_t  PCI_MSI_ADDR_LO_OFF  = 4U;
static constexpr uint8_t  PCI_MSI_ADDR_HI_OFF  = 8U;
static constexpr uint8_t  PCI_MSI_DATA_32_OFF  = 8U;
static constexpr uint8_t  PCI_MSI_DATA_64_OFF  = 12U;
static constexpr uint8_t  PCI_MSI_MASK_32_OFF  = 12U;
static constexpr uint8_t  PCI_MSI_MASK_64_OFF  = 16U;
static constexpr uint16_t PCI_MSI_CTL_ENABLE        = 1U;
static constexpr uint16_t PCI_MSI_CTL_MME_MASK      = 7U << 4;
static constexpr uint16_t PCI_MSI_CTL_64BIT         = 1U << 7;
static constexpr uint16_t PCI_MSI_CTL_PVM           = 1U << 8;
/* Per-vector mask: bit 0 = 0 (vector 0 unmasked), bits 1..31 = 1 (unused vectors masked). */
static constexpr uint32_t PCI_MSI_PVM_VEC0_UNMASKED = 0xFFFFFFFEU;

static constexpr uint8_t  PCI_EXP_LNKCAP_OFF        = 0x0CU;
static constexpr uint32_t PCI_EXP_LNKCTL_LNKSTA_OFF = 0x10U;
static constexpr uint8_t  PCI_EXP_LNKSTA_OFF        = 0x12U;
static constexpr uint32_t PCI_EXP_LNKSTA_SHIFT      = 16U;

/* x86_64 Local APIC MSI message address encoding targeting the BSP. */
static constexpr uint32_t X64_MSI_ADDR_BASE       = 0xFEE00000U;
static constexpr uint32_t X64_MSI_ADDR_DEST_SHIFT = 12U;

/* Ada/Blackwell BAR mapping caps, MMIO sentinel, PRAMIN windowing, and chip ID fields. */
static constexpr uint32_t NV_MMIO_BAD_RD32              = 0xFFFFFFFFU;
static constexpr uint64_t NV_BAR0_MAP_CAP_BYTES         = 256ULL << NV_MIB_SHIFT;
static constexpr uint64_t NV_BAR1_MAP_CAP_BYTES         = 256ULL << NV_MIB_SHIFT;
static constexpr uint64_t NV_BAR2_MAP_CAP_BYTES         = 32ULL << NV_MIB_SHIFT;
static constexpr uint64_t NV_PRAMIN_WIN_INVALID         = ~0ULL;
static constexpr uint32_t NV_PRAMIN_WIN_SHIFT           = 16U;
static constexpr uint64_t NV_PRAMIN_WIN_OFF_MASK        = (1ULL << NV_PRAMIN_WIN_SHIFT) - 1ULL;
static constexpr uint64_t NV_PRAMIN_WIN_BASE_MASK       = 0x00FFFFFFULL;
static constexpr uint64_t NV_XAL_PRAMIN_WIN_BASE_MASK   = 0x003FFFFFULL; /* bits [21:0] */
static constexpr uint32_t NV_PBUS_PCI_CFG_MIRROR        = 0x088000U;
static constexpr uint32_t NV_PBUS_PCI_CFG_MIRROR_SIZE   = 0x001000U;
static constexpr uint32_t NV_FB_SIZE_MB_REG             = 0x1183A4U;
static constexpr uint64_t NV_PTIMER_FREQ_HZ             = 1000000000ULL;
static constexpr uint32_t NV_PMC_BOOT_42_CHIPSET_SHIFT  = 20U;
static constexpr uint32_t NV_PMC_BOOT_42_CHIPSET_MASK   = 0x1FFU;
static constexpr uint32_t NV_PMC_BOOT_42_ARCH_SHIFT     = 24U;
static constexpr uint32_t NV_PMC_BOOT_42_ARCH_MASK      = 0x1FU;
static constexpr uint32_t NV_PMC_BOOT_42_ARCH_OUT_SHIFT = 4U;

/* Hardware engine class defaults (confirmed from upstream nouveau ad10x.c & gb20x.c). */
static constexpr uint32_t NV_CLASS_KEPLER_INLINE_TO_MEM_B      = 0xA140U;
static constexpr uint32_t NV_CLASS_AMPERE_USERMODE_A           = 0xC561U;
static constexpr uint32_t NV_CLASS_AMPERE_CHANNEL_GPFIFO_A     = 0xC56FU;
static constexpr uint32_t NV_CLASS_AMPERE_DMA_COPY_B           = 0xC7B5U;
static constexpr uint32_t NV_CLASS_ADA_A                       = 0xC997U;
static constexpr uint32_t NV_CLASS_ADA_COMPUTE_A               = 0xC9C0U;

static constexpr uint32_t NV_CLASS_BLACKWELL_USERMODE_A        = 0xC761U;
static constexpr uint32_t NV_CLASS_BLACKWELL_CHANNEL_GPFIFO_A  = 0xC96FU;
static constexpr uint32_t NV_CLASS_BLACKWELL_CHANNEL_GPFIFO_B  = 0xCA6FU;
static constexpr uint32_t NV_CLASS_BLACKWELL_DMA_COPY_A        = 0xC9B5U;
static constexpr uint32_t NV_CLASS_BLACKWELL_DMA_COPY_B        = 0xCAB5U;
static constexpr uint32_t NV_CLASS_BLACKWELL_INLINE_TO_MEM_A   = 0xCD40U;
static constexpr uint32_t NV_CLASS_BLACKWELL_A                 = 0xCD97U;
static constexpr uint32_t NV_CLASS_BLACKWELL_B                 = 0xCE97U;
static constexpr uint32_t NV_CLASS_BLACKWELL_COMPUTE_A         = 0xCDC0U;
static constexpr uint32_t NV_CLASS_BLACKWELL_COMPUTE_B         = 0xCEC0U;

/*
 * VFN interrupt tree geometry and GSP Falcon/RISC-V interrupt registers.
 * Pre-Hopper (Turing/Ampere/Ada) exposes 8 leaves (256 vectors, 4 top
 * subtrees = 0x0F). Hopper and Blackwell widen the GIN tree to 16 leaves
 * (512 vectors, 8 subtrees = 0xFF), placing NVC36F_NON_STALL_INTERRUPT
 * in subtree 5 (leaves 10..11, vectors 320..383).
 */
static constexpr uint32_t NV_VFN_INTR_LEAF_COUNT_ADA = 8U;
static constexpr uint32_t NV_VFN_INTR_LEAF_COUNT_MAX = 16U;
static constexpr uint32_t NV_VFN_INTR_LEAF_SHIFT     = 5U;
static constexpr uint32_t NV_VFN_INTR_BIT_MASK       = 31U;
static constexpr uint32_t NV_VFN_INTR_VEC_INVALID    = 0xFFFFFFFFU;
static constexpr uint32_t NV_VFN_INTR_TREE_MASK_ADA  = 0x0000000FU;
static constexpr uint32_t NV_VFN_INTR_TREE_MASK_HOP  = 0x000000FFU;
static constexpr uint32_t NV_VFN_INTR_LEAVES_PER_TOP = 2U;

static constexpr uint32_t NV_FLCN_IRQSCLR_OFF        = 0x0004U;
static constexpr uint32_t NV_FLCN_IRQSTAT_OFF        = 0x0008U;
static constexpr uint32_t NV_FLCN_IRQMCLR_OFF        = 0x0014U;
static constexpr uint32_t NV_FLCN_INTR_RETRIGGER_OFF = 0x03E8U;
static constexpr uint32_t NV_FLCN_RISCV_IRQMASK_OFF  = 0x1528U;
static constexpr uint32_t NV_FLCN_RISCV_IRQDEST_OFF  = 0x152CU;
static constexpr uint32_t NV_FLCN_IRQ_SWGEN0_BIT     = 0x00000040U;
static constexpr uint32_t NV_FLCN_INTR_RETRIGGER_BIT = 0x00000001U;

struct nv_hw_info g_nv_hw;

static spinlock_t nv_pci_cfg_lock;
static spinlock_t nv_pramin_lock;
static spinlock_t nv_intr_lock;

static volatile uint8_t *g_bar0;
static volatile uint8_t *g_bar1;
static volatile uint8_t *g_bar2;

static uint32_t g_gsp_leaf;
static uint32_t g_gsp_bit;
static int g_gsp_intr_armed;
static uint32_t g_nonstall_mask[NV_VFN_INTR_LEAF_COUNT_MAX];
static nv_msi_sync_cb_t g_msi_sync_cb;
static uint8_t g_msi_cap_off;
static uint8_t g_pcie_cap_off;
static uint32_t g_pcie_link_cap;
static struct nv_dma_buf g_fb_flush_page;
static uint64_t g_msi_total;
static uint64_t g_msi_gsp;
static uint64_t g_msi_nonstall;
static uint64_t g_msi_unhandled;

__attribute__((weak)) void nv_sync_on_msi_irq(void);

static inline void outl(uint16_t port, uint32_t val) {
  __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint32_t inl(uint16_t port) {
  uint32_t ret;
  __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
  return ret;
}

static uint32_t nv_pci_addr(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
  return PCI_CFG_ADDR_ENABLE | ((uint32_t)bus << PCI_CFG_BUS_SHIFT) |
         ((uint32_t)slot << PCI_CFG_SLOT_SHIFT) |
         ((uint32_t)func << PCI_CFG_FUNC_SHIFT) |
         ((uint32_t)off & PCI_CFG_REG_MASK);
}

static uint32_t nv_pci_rd32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
  spinlock_acquire(&nv_pci_cfg_lock);
  outl(PCI_CFG_ADDR_PORT, nv_pci_addr(bus, slot, func, off));
  uint32_t v = inl(PCI_CFG_DATA_PORT);
  spinlock_release(&nv_pci_cfg_lock);
  return v;
}

static void nv_pci_wr32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off,
                        uint32_t val) {
  spinlock_acquire(&nv_pci_cfg_lock);
  outl(PCI_CFG_ADDR_PORT, nv_pci_addr(bus, slot, func, off));
  outl(PCI_CFG_DATA_PORT, val);
  spinlock_release(&nv_pci_cfg_lock);
}

static uint16_t nv_pci_rd16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
  uint32_t v = nv_pci_rd32(bus, slot, func, (uint8_t)(off & PCI_CFG_REG_MASK));
  return (uint16_t)((v >> ((off & WORD_ALIGN_MASK) * BITS_PER_BYTE)) & MASK_U16);
}

static void nv_pci_wr16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off,
                        uint16_t val) {
  uint8_t reg = (uint8_t)(off & PCI_CFG_REG_MASK);
  uint32_t shift = (uint32_t)(off & WORD_ALIGN_MASK) * BITS_PER_BYTE;
  spinlock_acquire(&nv_pci_cfg_lock);
  outl(PCI_CFG_ADDR_PORT, nv_pci_addr(bus, slot, func, reg));
  uint32_t v = inl(PCI_CFG_DATA_PORT);
  v = (v & ~(MASK_U16 << shift)) | ((uint32_t)val << shift);
  outl(PCI_CFG_ADDR_PORT, nv_pci_addr(bus, slot, func, reg));
  outl(PCI_CFG_DATA_PORT, v);
  spinlock_release(&nv_pci_cfg_lock);
}

static uint8_t nv_pci_rd8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
  uint32_t v = nv_pci_rd32(bus, slot, func, (uint8_t)(off & PCI_CFG_REG_MASK));
  return (uint8_t)((v >> ((off & DWORD_ALIGN_MASK) * BITS_PER_BYTE)) & MASK_U8);
}

int nv_dma_alloc(struct nv_dma_buf *buf, uint32_t size) {
  if (!buf || size == 0)
    return NV_ERR_INVAL;
  uint32_t pages = (size + FRAME_SIZE - 1U) / FRAME_SIZE;
  uint64_t phys = (pages == 1) ? frame_alloc() : frame_alloc_contig((int)pages);
  if (!phys)
    return NV_ERR_NOMEM;
  uint8_t *virt = (uint8_t *)phys_to_virt(phys);
  memset(virt, 0, (uint64_t)pages * FRAME_SIZE);
  buf->virt = virt;
  buf->phys = phys;
  buf->size = size;
  buf->pages = pages;
  return 0;
}

void nv_dma_free(struct nv_dma_buf *buf) {
  if (!buf || !buf->phys)
    return;
  for (uint32_t i = 0; i < buf->pages; i++)
    frame_free(buf->phys + (uint64_t)i * FRAME_SIZE);
  buf->virt = 0;
  buf->phys = 0;
  buf->size = 0;
  buf->pages = 0;
}

const struct nv_hw_info *nv_get_hw_info(void) {
  return &g_nv_hw;
}

uint32_t nv_rd32(uint32_t reg) {
  if (!g_bar0)
    return NV_MMIO_BAD_RD32;
  return *(volatile uint32_t *)(g_bar0 + reg);
}

void nv_wr32(uint32_t reg, uint32_t val) {
  if (!g_bar0)
    return;
  *(volatile uint32_t *)(g_bar0 + reg) = val;
}

uint32_t nv_mask32(uint32_t reg, uint32_t mask, uint32_t val) {
  uint32_t old = nv_rd32(reg);
  uint32_t next = (old & ~mask) | (val & mask);
  nv_wr32(reg, next);
  return old;
}

uint64_t nv_rd64(uint32_t reg) {
  uint32_t lo = nv_rd32(reg);
  uint32_t hi = nv_rd32(reg + DWORD_BYTES);
  return ((uint64_t)hi << DWORD_BITS) | lo;
}

void nv_wr64(uint32_t reg, uint64_t val) {
  nv_wr32(reg, (uint32_t)(val & MASK_U32));
  nv_wr32(reg + DWORD_BYTES, (uint32_t)(val >> DWORD_BITS));
}

/*
 * PTIMER is a free-running 56-bit nanosecond counter exposed as two separate
 * 32-bit BAR0 registers without an atomic 64-bit latch. Reading hi -> lo -> hi
 * and retrying if the upper word changes prevents a torn sample when TIME_0
 * wraps across a 2^32 ns (~4.29 s) boundary mid-read.
 */
uint64_t nv_ptimer_read(void) {
  uint32_t hi0, lo, hi1;
  do {
    hi0 = nv_rd32(NV_PTIMER_TIME_1);
    lo = nv_rd32(NV_PTIMER_TIME_0);
    hi1 = nv_rd32(NV_PTIMER_TIME_1);
  } while (hi0 != hi1);
  return ((uint64_t)hi1 << DWORD_BITS) | lo;
}

/*
 * PRAMIN maps a 1 MiB sliding window at BAR0 + NV_PRAMIN_BASE directly into
 * physical VRAM, stepped in 64 KiB units via NV_PBUS_BAR0_WINDOW (0x001700 on
 * Ada, bits [23:0]) or NV_XAL_EP_BAR0_WINDOW (0x10FD40 on Hopper/Blackwell,
 * bits [21:0]). After reprogramming the window we perform a flush readback so
 * subsequent BAR0 accesses target the new VRAM slice, and restore the saved
 * window before releasing the lock.
 */
static inline uint32_t nv_pramin_win_reg(void) {
  return nv_arch_is_hopper_plus(g_nv_hw.arch)
             ? NV_XAL_EP_BAR0_WINDOW
             : NV_PBUS_BAR0_WINDOW;
}

static inline uint64_t nv_pramin_win_mask(void) {
  return nv_arch_is_hopper_plus(g_nv_hw.arch)
             ? NV_XAL_PRAMIN_WIN_BASE_MASK
             : NV_PRAMIN_WIN_BASE_MASK;
}

/*
 * Legacy PCI config MSI rearm (0x088704) is required on Ada/pre-Hopper GPUs;
 * Hopper and Blackwell handle MSI rearm via the VFN top-level interrupt ACK
 * alone (gh100_pci_msi_rearm is a no-op, and 0x088000 is no longer PCFGM).
 */
static inline void nv_pci_msi_rearm_if_needed(void) {
  if (!nv_arch_is_hopper_plus(g_nv_hw.arch))
    nv_wr32(NV_PCI_MSI_REARM, 0);
}

void nv_pramin_write(uint64_t fb_offset, const void *src, uint32_t len) {
  const uint8_t *p = (const uint8_t *)src;
  uint32_t win_reg = nv_pramin_win_reg();
  uint64_t win_mask = nv_pramin_win_mask();
  spinlock_acquire(&nv_pramin_lock);
  uint32_t saved_win = nv_rd32(win_reg);
  uint64_t cur_win = NV_PRAMIN_WIN_INVALID;
  uint32_t pos = 0;

  while (pos < len) {
    uint64_t off = fb_offset + pos;
    uint64_t win = off >> NV_PRAMIN_WIN_SHIFT;
    uint32_t woff = (uint32_t)(off & NV_PRAMIN_WIN_OFF_MASK);
    if (win != cur_win) {
      nv_wr32(win_reg, (uint32_t)(win & win_mask));
      (void)nv_rd32(win_reg);
      cur_win = win;
    }
    if ((woff & DWORD_ALIGN_MASK) == 0 && (len - pos) >= DWORD_BYTES) {
      uint32_t v = (uint32_t)p[pos] |
                   ((uint32_t)p[pos + 1] << BYTE_SHIFT_1) |
                   ((uint32_t)p[pos + 2] << BYTE_SHIFT_2) |
                   ((uint32_t)p[pos + 3] << BYTE_SHIFT_3);
      nv_wr32(NV_PRAMIN_BASE + woff, v);
      pos += DWORD_BYTES;
    } else {
      uint32_t aligned = woff & ~DWORD_ALIGN_MASK;
      uint32_t shift = (woff & DWORD_ALIGN_MASK) * BITS_PER_BYTE;
      uint32_t v = nv_rd32(NV_PRAMIN_BASE + aligned);
      v = (v & ~(MASK_U8 << shift)) | ((uint32_t)p[pos] << shift);
      nv_wr32(NV_PRAMIN_BASE + aligned, v);
      pos++;
    }
  }

  nv_wr32(win_reg, saved_win);
  spinlock_release(&nv_pramin_lock);
}

void nv_pramin_read(uint64_t fb_offset, void *dst, uint32_t len) {
  uint8_t *p = (uint8_t *)dst;
  uint32_t win_reg = nv_pramin_win_reg();
  uint64_t win_mask = nv_pramin_win_mask();
  spinlock_acquire(&nv_pramin_lock);
  uint32_t saved_win = nv_rd32(win_reg);
  uint64_t cur_win = NV_PRAMIN_WIN_INVALID;
  uint32_t pos = 0;

  while (pos < len) {
    uint64_t off = fb_offset + pos;
    uint64_t win = off >> NV_PRAMIN_WIN_SHIFT;
    uint32_t woff = (uint32_t)(off & NV_PRAMIN_WIN_OFF_MASK);
    if (win != cur_win) {
      nv_wr32(win_reg, (uint32_t)(win & win_mask));
      (void)nv_rd32(win_reg);
      cur_win = win;
    }
    if ((woff & DWORD_ALIGN_MASK) == 0 && (len - pos) >= DWORD_BYTES) {
      uint32_t v = nv_rd32(NV_PRAMIN_BASE + woff);
      p[pos] = (uint8_t)(v & MASK_U8);
      p[pos + 1] = (uint8_t)((v >> BYTE_SHIFT_1) & MASK_U8);
      p[pos + 2] = (uint8_t)((v >> BYTE_SHIFT_2) & MASK_U8);
      p[pos + 3] = (uint8_t)((v >> BYTE_SHIFT_3) & MASK_U8);
      pos += DWORD_BYTES;
    } else {
      uint32_t v = nv_rd32(NV_PRAMIN_BASE + (woff & ~DWORD_ALIGN_MASK));
      p[pos] = (uint8_t)((v >> ((woff & DWORD_ALIGN_MASK) * BITS_PER_BYTE)) & MASK_U8);
      pos++;
    }
  }

  nv_wr32(win_reg, saved_win);
  spinlock_release(&nv_pramin_lock);
}

void nv_pramin_zero(uint64_t fb_offset, uint64_t len) {
  uint32_t win_reg = nv_pramin_win_reg();
  uint64_t win_mask = nv_pramin_win_mask();
  spinlock_acquire(&nv_pramin_lock);
  uint32_t saved_win = nv_rd32(win_reg);
  uint64_t cur_win = NV_PRAMIN_WIN_INVALID;
  uint64_t pos = 0;

  while (pos < len) {
    uint64_t off = fb_offset + pos;
    uint64_t win = off >> NV_PRAMIN_WIN_SHIFT;
    uint32_t woff = (uint32_t)(off & NV_PRAMIN_WIN_OFF_MASK);
    if (win != cur_win) {
      nv_wr32(win_reg, (uint32_t)(win & win_mask));
      (void)nv_rd32(win_reg);
      cur_win = win;
    }
    if ((woff & DWORD_ALIGN_MASK) == 0 && (len - pos) >= DWORD_BYTES) {
      nv_wr32(NV_PRAMIN_BASE + woff, 0);
      pos += DWORD_BYTES;
    } else {
      uint32_t aligned = woff & ~DWORD_ALIGN_MASK;
      uint32_t shift = (woff & DWORD_ALIGN_MASK) * BITS_PER_BYTE;
      uint32_t v = nv_rd32(NV_PRAMIN_BASE + aligned);
      v &= ~(MASK_U8 << shift);
      nv_wr32(NV_PRAMIN_BASE + aligned, v);
      pos++;
    }
  }

  nv_wr32(win_reg, saved_win);
  spinlock_release(&nv_pramin_lock);
}

static void probe_bar(uint8_t bus, uint8_t slot, uint8_t func, uint8_t reg,
                      uint64_t *phys_out, uint64_t *size_out) {
  uint16_t cmd = nv_pci_rd16(bus, slot, func, PCI_CFG_COMMAND);
  nv_pci_wr16(bus, slot, func, PCI_CFG_COMMAND,
              (uint16_t)(cmd & ~(uint32_t)PCI_CMD_DECODE_MASK));

  uint32_t orig_lo = nv_pci_rd32(bus, slot, func, reg);
  int is64 = ((orig_lo & PCI_BAR_TYPE_MASK) == PCI_BAR_TYPE_64BIT);
  uint8_t hi_reg = (uint8_t)(reg + PCI_BAR_STRIDE_32);
  uint32_t orig_hi = is64 ? nv_pci_rd32(bus, slot, func, hi_reg) : 0;

  nv_pci_wr32(bus, slot, func, reg, MASK_U32);
  if (is64)
    nv_pci_wr32(bus, slot, func, hi_reg, MASK_U32);

  uint32_t mask_lo = nv_pci_rd32(bus, slot, func, reg);
  uint32_t mask_hi = is64 ? nv_pci_rd32(bus, slot, func, hi_reg) : MASK_U32;

  nv_pci_wr32(bus, slot, func, reg, orig_lo);
  if (is64)
    nv_pci_wr32(bus, slot, func, hi_reg, orig_hi);
  nv_pci_wr16(bus, slot, func, PCI_CFG_COMMAND, cmd);

  uint64_t phys = ((uint64_t)orig_hi << DWORD_BITS) | (orig_lo & PCI_BAR_MEM_ADDR_MASK);
  uint64_t mask = ((uint64_t)mask_hi << DWORD_BITS) | (mask_lo & PCI_BAR_MEM_ADDR_MASK);
  uint64_t size = mask ? ((~mask) + 1ULL) : 0;

  *phys_out = phys;
  *size_out = size;
}

static uint8_t find_pci_cap(uint8_t bus, uint8_t slot, uint8_t func, uint8_t cap_id) {
  uint16_t status = nv_pci_rd16(bus, slot, func, PCI_CFG_STATUS);
  if (!(status & PCI_STATUS_CAP_LIST))
    return 0;
  uint8_t ptr = (uint8_t)(nv_pci_rd8(bus, slot, func, PCI_CFG_CAP_PTR) & PCI_CFG_REG_MASK);
  for (int guard = 0; guard < PCI_CAP_WALK_LIMIT && ptr >= PCI_CAP_MIN_OFFSET; guard++) {
    uint8_t id = nv_pci_rd8(bus, slot, func, ptr);
    if (id == cap_id)
      return ptr;
    ptr = (uint8_t)(nv_pci_rd8(bus, slot, func, (uint8_t)(ptr + PCI_CAP_NEXT_OFF)) &
                    PCI_CFG_REG_MASK);
  }
  return 0;
}

/*
 * Configure single-vector PCI MSI (64-bit address when supported) targeting the
 * BSP LAPIC at IDT vector NV_MSI_VECTOR (0x50). MSI-X is explicitly disabled
 * first because AD102 advertises both MSI-X and MSI and leaving MSI-X enabled
 * suppresses legacy single-vector MSI delivery; INTx is also masked in PCI CMD.
 * Hardware interrupt aggregation still flows through the AD102 VFN tree
 * (NV_VFN_CPU_INTR_*), which must be rearmed alongside NV_PCI_MSI_REARM.
 */
static int setup_pci_msi(uint8_t bus, uint8_t slot, uint8_t func) {
  uint8_t msix_cap = find_pci_cap(bus, slot, func, PCI_CAP_ID_MSIX);
  if (msix_cap) {
    uint8_t msix_ctl_off = (uint8_t)(msix_cap + PCI_MSIX_CTL_OFF);
    uint16_t msix_ctl = nv_pci_rd16(bus, slot, func, msix_ctl_off);
    if (msix_ctl & PCI_MSIX_CTL_ENABLE)
      nv_pci_wr16(bus, slot, func, msix_ctl_off,
                  (uint16_t)(msix_ctl & ~(uint32_t)PCI_MSIX_CTL_ENABLE));
  }

  uint8_t msi_cap = find_pci_cap(bus, slot, func, PCI_CAP_ID_MSI);
  if (!msi_cap) {
    uart_puts("[NV] FAIL: PCI MSI capability (0x05) missing\n");
    return NV_ERR_NODEV;
  }
  g_msi_cap_off = msi_cap;

  /* Query BSP APIC ID via lapic_get_id() so both x2APIC MSR and xAPIC MMIO work. */
  uint32_t bsp_lapic_id = lapic_get_id();
  uint16_t ctl = nv_pci_rd16(bus, slot, func, (uint8_t)(msi_cap + PCI_MSI_CTL_OFF));
  int is64 = (ctl & PCI_MSI_CTL_64BIT) != 0;

  /* Target BSP LAPIC, Fixed delivery, Edge triggered, Vector 0x50. */
  uint32_t msg_addr_lo =
      X64_MSI_ADDR_BASE | ((bsp_lapic_id & MASK_U8) << X64_MSI_ADDR_DEST_SHIFT);
  nv_pci_wr32(bus, slot, func, (uint8_t)(msi_cap + PCI_MSI_ADDR_LO_OFF), msg_addr_lo);
  if (is64) {
    nv_pci_wr32(bus, slot, func, (uint8_t)(msi_cap + PCI_MSI_ADDR_HI_OFF), 0);
    nv_pci_wr16(bus, slot, func, (uint8_t)(msi_cap + PCI_MSI_DATA_64_OFF), NV_MSI_VECTOR);
  } else {
    nv_pci_wr16(bus, slot, func, (uint8_t)(msi_cap + PCI_MSI_DATA_32_OFF), NV_MSI_VECTOR);
  }

  int has_pvm = (ctl & PCI_MSI_CTL_PVM) != 0;
  uint8_t mask_off = is64 ? (uint8_t)(msi_cap + PCI_MSI_MASK_64_OFF)
                          : (uint8_t)(msi_cap + PCI_MSI_MASK_32_OFF);
  if (has_pvm)
    nv_pci_wr32(bus, slot, func, mask_off, PCI_MSI_PVM_VEC0_UNMASKED);

  /* Single MSI vector (MME=0), MSI Enable=1. */
  ctl = (uint16_t)((ctl & ~(uint32_t)PCI_MSI_CTL_MME_MASK) | PCI_MSI_CTL_ENABLE);
  nv_pci_wr16(bus, slot, func, (uint8_t)(msi_cap + PCI_MSI_CTL_OFF), ctl);

  /* Re-write PVM after setting MSI_CTL_ENABLE so QEMU vfio-pci observes vector 0
   * unmasked once the MSI irqfd is bound (matches Linux pci_msi_setup_msi_irqs). */
  uint32_t mask_rb = 0;
  if (has_pvm) {
    nv_pci_wr32(bus, slot, func, mask_off, PCI_MSI_PVM_VEC0_UNMASKED);
    mask_rb = nv_pci_rd32(bus, slot, func, mask_off);
  }
  uint16_t ctl_rb = nv_pci_rd16(bus, slot, func, (uint8_t)(msi_cap + PCI_MSI_CTL_OFF));

  uint16_t cmd = nv_pci_rd16(bus, slot, func, PCI_CFG_COMMAND);
  cmd |= PCI_CMD_INTX_DISABLE;
  nv_pci_wr16(bus, slot, func, PCI_CFG_COMMAND, cmd);

  uart_puts("[NV] MSI armed: vec=0x50 lapic=");
  print_int((int)bsp_lapic_id);
  uart_puts(is64 ? " 64-bit ctl=0x" : " 32-bit ctl=0x");
  uart_print_hex(ctl_rb);
  if (has_pvm) {
    uart_puts(" mask=0x");
    uart_print_hex(mask_rb);
  }
  uart_puts("\n");
  return 0;
}

static int nv_is_known_gpu_dev_id(uint16_t dev) {
  return dev == NV_DEV_AD102_RTX6000_ADA || dev == NV_DEV_AD102_RTX4090 ||
         dev == NV_DEV_GB202_RTX5090;
}

static void nv_init_arch_classes(void) {
  if (g_nv_hw.arch == NV_ARCH_BLACKWELL) {
    /* GB20x (e.g. RTX 5090): MMU VER3 57-bit VA + BLACKWELL_B conformant classes. */
    g_nv_hw.mmu_ver        = NV_MMU_VER_3;
    g_nv_hw.usermode_class = NV_CLASS_BLACKWELL_USERMODE_A;
    g_nv_hw.gpfifo_class   = NV_CLASS_BLACKWELL_CHANNEL_GPFIFO_B;
    g_nv_hw.ce_class       = NV_CLASS_BLACKWELL_DMA_COPY_B;
    g_nv_hw.gr_class       = NV_CLASS_BLACKWELL_B;
    g_nv_hw.comp_class     = NV_CLASS_BLACKWELL_COMPUTE_B;
    g_nv_hw.i2m_class      = NV_CLASS_BLACKWELL_INLINE_TO_MEM_A;
  } else if (g_nv_hw.arch == NV_ARCH_BLACKWELL_GB100) {
    g_nv_hw.mmu_ver        = NV_MMU_VER_3;
    g_nv_hw.usermode_class = NV_CLASS_BLACKWELL_USERMODE_A;
    g_nv_hw.gpfifo_class   = NV_CLASS_BLACKWELL_CHANNEL_GPFIFO_A;
    g_nv_hw.ce_class       = NV_CLASS_BLACKWELL_DMA_COPY_A;
    g_nv_hw.gr_class       = NV_CLASS_BLACKWELL_A;
    g_nv_hw.comp_class     = NV_CLASS_BLACKWELL_COMPUTE_A;
    g_nv_hw.i2m_class      = NV_CLASS_BLACKWELL_INLINE_TO_MEM_A;
  } else {
    /* Ada (AD102: RTX 6000 Ada, RTX 4090): MMU VER2 49-bit VA + AD10x classes. */
    g_nv_hw.mmu_ver        = NV_MMU_VER_2;
    g_nv_hw.usermode_class = NV_CLASS_AMPERE_USERMODE_A;
    g_nv_hw.gpfifo_class   = NV_CLASS_AMPERE_CHANNEL_GPFIFO_A;
    g_nv_hw.ce_class       = NV_CLASS_AMPERE_DMA_COPY_B;
    g_nv_hw.gr_class       = NV_CLASS_ADA_A;
    g_nv_hw.comp_class     = NV_CLASS_ADA_COMPUTE_A;
    g_nv_hw.i2m_class      = NV_CLASS_KEPLER_INLINE_TO_MEM_B;
  }
}

int nv_pci_probe_and_init(void) {
  spinlock_init(&nv_pci_cfg_lock);
  spinlock_init(&nv_pramin_lock);
  spinlock_init(&nv_intr_lock);
  lock_register(&nv_pci_cfg_lock, "nv_pci_cfg", LOCK_RANK_BACKEND,
                LOCK_CLASS_PROCESS);
  lock_register(&nv_pramin_lock, "nv_pramin", LOCK_RANK_BACKEND,
                LOCK_CLASS_PROCESS);
  lock_register(&nv_intr_lock, "nv_intr", LOCK_RANK_BACKEND, LOCK_CLASS_IRQ);
  int found = 0;
  int found_known = 0;
  uint8_t fbus = 0, fslot = 0, ffunc = 0;
  uint16_t fdev = 0;

  /*
   * Scan PCI for an NVIDIA display controller (Base Class 0x03, Subclass VGA
   * 0x00 or 3D 0x02) so companion HDA audio/USB functions are ignored. Prefer
   * explicitly known Ada/Blackwell IDs (6000 Ada, 4090, 5090), falling back to
   * the first NVIDIA display controller whose PMC_BOOT_42 arch is supported.
   */
  for (int bus = 0; bus < PCI_MAX_BUS && !found_known; bus++) {
    for (int slot = 0; slot < PCI_MAX_SLOT && !found_known; slot++) {
      uint32_t id0 = nv_pci_rd32((uint8_t)bus, (uint8_t)slot, 0, PCI_CFG_VENDOR_ID);
      uint16_t ven0 = (uint16_t)(id0 & MASK_U16);
      if (ven0 == PCI_VENDOR_INVALID)
        continue;
      uint8_t hdr0 = nv_pci_rd8((uint8_t)bus, (uint8_t)slot, 0, PCI_CFG_HEADER_TYPE);
      int max_func = (hdr0 & PCI_HDR_MULTIFUNC) ? PCI_MAX_FUNC : 1;
      for (int func = 0; func < max_func; func++) {
        uint32_t id = (func == 0)
                          ? id0
                          : nv_pci_rd32((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                                        PCI_CFG_VENDOR_ID);
        uint16_t ven = (uint16_t)(id & MASK_U16);
        uint16_t dev = (uint16_t)(id >> PCI_DEV_ID_SHIFT);
        if (ven != NV_VENDOR_NVIDIA)
          continue;

        uint32_t class_rev = nv_pci_rd32((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                                         PCI_CFG_CLASS_REV);
        uint8_t base_cls = (uint8_t)((class_rev >> PCI_CLASS_BASE_SHIFT) & MASK_U8);
        uint8_t sub_cls  = (uint8_t)((class_rev >> PCI_CLASS_SUB_SHIFT) & MASK_U8);
        if (base_cls != PCI_CLASS_DISPLAY ||
            (sub_cls != PCI_SUBCLASS_VGA && sub_cls != PCI_SUBCLASS_3D))
          continue;

        uart_puts("[NV] PCI GPU candidate ");
        uart_print_hex(((uint64_t)bus << BYTE_SHIFT_2) |
                       ((uint64_t)slot << BYTE_SHIFT_1) | (uint64_t)func);
        uart_puts(" dev=0x");
        uart_print_hex(dev);
        uart_puts(" cls=0x");
        uart_print_hex(((uint64_t)base_cls << BYTE_SHIFT_1) | sub_cls);
        uart_puts("\n");

        if (!found || nv_is_known_gpu_dev_id(dev)) {
          fbus = (uint8_t)bus;
          fslot = (uint8_t)slot;
          ffunc = (uint8_t)func;
          fdev = dev;
          found = 1;
          if (nv_is_known_gpu_dev_id(dev)) {
            found_known = 1;
            break;
          }
        }
      }
    }
  }

  if (!found)
    return NV_ERR_NODEV;

  memset(&g_nv_hw, 0, sizeof(g_nv_hw));
  g_nv_hw.vendor_id = NV_VENDOR_NVIDIA;
  g_nv_hw.device_id = fdev;
  {
    uint32_t subsys = nv_pci_rd32(fbus, fslot, ffunc, PCI_CFG_SUBSYS_VID);
    g_nv_hw.subsystem_vendor_id = (uint16_t)(subsys & MASK_U16);
    g_nv_hw.subsystem_device_id = (uint16_t)(subsys >> PCI_DEV_ID_SHIFT);
    uint32_t cls_rev = nv_pci_rd32(fbus, fslot, ffunc, PCI_CFG_CLASS_REV);
    g_nv_hw.pci_class = (cls_rev >> BYTE_SHIFT_1) & 0x00FFFFFFU;
    g_nv_hw.revision = (uint8_t)(cls_rev & MASK_U8);
  }
  g_nv_hw.bus = fbus;
  g_nv_hw.slot = fslot;
  g_nv_hw.func = ffunc;
  g_nv_hw.msi_vector = NV_MSI_VECTOR;

  /* Transition to D0 if PCI Power Management cap is present. */
  uint8_t pm_cap = find_pci_cap(fbus, fslot, ffunc, PCI_CAP_ID_PM);
  if (pm_cap) {
    uint8_t pmcsr_off = (uint8_t)(pm_cap + PCI_PM_CSR_OFF);
    uint16_t pmcsr = nv_pci_rd16(fbus, fslot, ffunc, pmcsr_off);
    if ((pmcsr & PCI_PM_STATE_MASK) != 0) {
      nv_pci_wr16(fbus, fslot, ffunc, pmcsr_off,
                  (uint16_t)(pmcsr & ~(uint32_t)PCI_PM_STATE_MASK));
      nv_mdelay(PCI_PM_D0_SETTLE_MS);
    }
  }

  /* Enable Memory Space + Bus Master. */
  uint16_t cmd = nv_pci_rd16(fbus, fslot, ffunc, PCI_CFG_COMMAND);
  cmd |= (uint16_t)(PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER);
  nv_pci_wr16(fbus, fslot, ffunc, PCI_CFG_COMMAND, cmd);

  /*
   * Walk PCI BARs (0x10..0x24): BAR0 (16 MiB on AD102, 64 MiB on GB202) is
   * 32-bit MMIO at 0x10; the two 64-bit VRAM apertures land at PCI BAR1
   * (0x14..0x18, stored in bar1_*, 256 MiB or 32 GiB with ReBAR) and PCI BAR3
   * (0x1C..0x20, conventionally named bar2_* for the 32 MiB kernel window).
   */
  for (uint8_t reg = PCI_CFG_BAR0; reg <= PCI_CFG_BAR5;) {
    uint32_t orig_lo = nv_pci_rd32(fbus, fslot, ffunc, reg);
    if (orig_lo & PCI_BAR_IO_SPACE_BIT) {
      reg = (uint8_t)(reg + PCI_BAR_STRIDE_32);
      continue;
    }
    int is64 = ((orig_lo & PCI_BAR_TYPE_MASK) == PCI_BAR_TYPE_64BIT);
    if (is64 && reg > PCI_CFG_BAR4)
      break;
    uint64_t bphys = 0, bsize = 0;
    probe_bar(fbus, fslot, ffunc, reg, &bphys, &bsize);
    if (reg == PCI_CFG_BAR0) {
      g_nv_hw.bar0_phys = bphys;
      g_nv_hw.bar0_size = bsize;
    } else if (bphys && !g_nv_hw.bar1_phys) {
      g_nv_hw.bar1_phys = bphys;
      g_nv_hw.bar1_size = bsize;
    } else if (bphys && !g_nv_hw.bar2_phys) {
      g_nv_hw.bar2_phys = bphys;
      g_nv_hw.bar2_size = bsize;
    }
    reg = (uint8_t)(reg + (is64 ? PCI_BAR_STRIDE_64 : PCI_BAR_STRIDE_32));
  }

  if (!g_nv_hw.bar0_phys || !g_nv_hw.bar0_size ||
      g_nv_hw.bar0_size > NV_BAR0_MAP_CAP_BYTES) {
    uart_puts("[NV] FAIL: BAR0 missing or out of bounds\n");
    return NV_ERR_NODEV;
  }

  g_bar0 = (volatile uint8_t *)ioremap(g_nv_hw.bar0_phys, g_nv_hw.bar0_size);
  g_nv_hw.bar0 = (volatile void *)g_bar0;
  if (!g_bar0) {
    uart_puts("[NV] FAIL: ioremap BAR0 failed\n");
    return NV_ERR_NOMEM;
  }

  if (g_nv_hw.bar1_phys && g_nv_hw.bar1_size) {
    /* Cap kernel ioremap_wc to 256 MiB even when ReBAR exposes a 32 GiB BAR1. */
    uint64_t map_sz = g_nv_hw.bar1_size > NV_BAR1_MAP_CAP_BYTES
                          ? NV_BAR1_MAP_CAP_BYTES
                          : g_nv_hw.bar1_size;
    g_bar1 = (volatile uint8_t *)ioremap_wc(g_nv_hw.bar1_phys, map_sz);
    g_nv_hw.bar1 = (volatile void *)g_bar1;
    g_nv_hw.bar1_mapped_size = map_sz;
    if (!g_bar1) {
      uart_puts("[NV] FAIL: ioremap_wc BAR1 failed\n");
      return NV_ERR_NOMEM;
    }
  }

  if (g_nv_hw.bar2_phys && g_nv_hw.bar2_size) {
    uint64_t map_sz = g_nv_hw.bar2_size > NV_BAR2_MAP_CAP_BYTES
                          ? NV_BAR2_MAP_CAP_BYTES
                          : g_nv_hw.bar2_size;
    g_bar2 = (volatile uint8_t *)ioremap_wc(g_nv_hw.bar2_phys, map_sz);
    g_nv_hw.bar2 = (volatile void *)g_bar2;
    if (!g_bar2) {
      uart_puts("[NV] FAIL: ioremap_wc BAR2(3) failed\n");
      return NV_ERR_NOMEM;
    }
  }

  uint32_t boot0 = nv_rd32(NV_PMC_BOOT_0);
  uint32_t boot42 = nv_rd32(NV_PMC_BOOT_42);
  if (boot0 == NV_MMIO_BAD_RD32 || boot0 == 0) {
    uart_puts("[NV] FAIL: BAR0 PMC_BOOT_0 read returned ");
    uart_print_hex(boot0);
    uart_puts("\n");
    return NV_ERR_IO;
  }

  g_nv_hw.chipset = (boot42 >> NV_PMC_BOOT_42_CHIPSET_SHIFT) & NV_PMC_BOOT_42_CHIPSET_MASK;
  g_nv_hw.arch =
      ((boot42 >> NV_PMC_BOOT_42_ARCH_SHIFT) & NV_PMC_BOOT_42_ARCH_MASK)
      << NV_PMC_BOOT_42_ARCH_OUT_SHIFT;
  if (g_nv_hw.arch != NV_ARCH_ADA && g_nv_hw.arch != NV_ARCH_BLACKWELL &&
      g_nv_hw.arch != NV_ARCH_BLACKWELL_GB100) {
    uart_puts("[NV] Unsupported NVIDIA GPU arch=0x");
    uart_print_hex(g_nv_hw.arch);
    uart_puts(" chipset=0x");
    uart_print_hex(g_nv_hw.chipset);
    uart_puts("\n");
    return NV_ERR_NODEV;
  }

  uint32_t fb_mb = nv_rd32(NV_FB_SIZE_MB_REG);
  if (fb_mb != 0U && fb_mb != NV_MMIO_BAD_RD32) {
    g_nv_hw.vram_total = (uint64_t)fb_mb << NV_MIB_SHIFT;
  } else {
    g_nv_hw.vram_total =
        nv_decode_local_mem_range(nv_rd32(NV_PFB_PRI_MMU_LOCAL_MEM_RANGE));
  }
  g_nv_hw.ptimer_freq = NV_PTIMER_FREQ_HZ;
  nv_init_arch_classes();

  /*
   * On Blackwell GB20x, initialize the FBHUB PCIe sysmem flush page before
   * FSP/GSP bring-up (mirrors Linux nouveau gb202_fb_sysmem_flush_page_init).
   * Unlike GH100, GB202 takes the raw unshifted 64-bit physical address.
   */
  if (g_nv_hw.arch == NV_ARCH_BLACKWELL) {
    if (nv_dma_alloc(&g_fb_flush_page, FRAME_SIZE) < 0) {
      uart_puts("[NV] FAIL: could not allocate GB202 FB sysmem flush page\n");
      return NV_ERR_NOMEM;
    }
    nv_clflush_range(g_fb_flush_page.virt, FRAME_SIZE);
    nv_wr32(NV_PFB_FBHUB0_PCIE_FLUSH_SYSMEM_ADDR_HI,
            (uint32_t)(g_fb_flush_page.phys >> DWORD_BITS));
    nv_wr32(NV_PFB_FBHUB0_PCIE_FLUSH_SYSMEM_ADDR_LO,
            (uint32_t)(g_fb_flush_page.phys & MASK_U32));
  }

  int rc = setup_pci_msi(fbus, fslot, ffunc);
  if (rc < 0)
    return rc;

  g_pcie_cap_off = find_pci_cap(fbus, fslot, ffunc, PCI_CAP_ID_PCIE);
  if (g_pcie_cap_off)
    g_pcie_link_cap =
        nv_pci_rd32(fbus, fslot, ffunc, (uint8_t)(g_pcie_cap_off + PCI_EXP_LNKCAP_OFF));

  /* Quiesce all VFN leaves at probe and keep the tree unarmed until GSP/nonstall
   * vectors are explicitly registered so the first REARM produces a clean 0->1 edge. */
  uint32_t vfn_leaves = nv_vfn_leaf_count();
  uint32_t vfn_trees = nv_vfn_tree_mask();
  nv_wr32(NV_VFN_CPU_INTR_UNARM, vfn_trees);
  for (uint32_t i = 0; i < vfn_leaves; i++) {
    nv_wr32(NV_VFN_CPU_INTR_LEAF_EN_CLR(i), MASK_U32);
    nv_wr32(NV_VFN_CPU_INTR_LEAF(i), MASK_U32);
  }
  nv_pci_msi_rearm_if_needed();

  uart_puts("[NV] GPU mapped: dev=0x");
  uart_print_hex(g_nv_hw.device_id);
  uart_puts(" subsys=0x");
  uart_print_hex(g_nv_hw.subsystem_vendor_id);
  uart_puts(":0x");
  uart_print_hex(g_nv_hw.subsystem_device_id);
  uart_puts(" arch=0x");
  uart_print_hex(g_nv_hw.arch);
  uart_puts(" chipset=0x");
  uart_print_hex(g_nv_hw.chipset);
  uart_puts(" mmu=v");
  print_int((int)g_nv_hw.mmu_ver);
  uart_puts(" BAR0=");
  uart_print_hex(g_nv_hw.bar0_phys);
  uart_puts("(");
  print_int((int)(g_nv_hw.bar0_size >> NV_MIB_SHIFT));
  uart_puts("M) BAR1=");
  uart_print_hex(g_nv_hw.bar1_phys);
  uart_puts("(");
  print_int((int)(g_nv_hw.bar1_size >> NV_MIB_SHIFT));
  uart_puts("M,map=");
  print_int((int)(g_nv_hw.bar1_mapped_size >> NV_MIB_SHIFT));
  uart_puts("M) BAR3=");
  uart_print_hex(g_nv_hw.bar2_phys);
  uart_puts(" VRAM=");
  print_int((int)(g_nv_hw.vram_total >> NV_MIB_SHIFT));
  uart_puts(" MiB\n");

  return 0;
}

uint32_t nv_pci_read_cfg32(uint8_t off) {
  if (!g_nv_hw.vendor_id)
    return 0;
  return nv_pci_rd32(g_nv_hw.bus, g_nv_hw.slot, g_nv_hw.func, off);
}

uint32_t nv_pci_pcie_link_cap(void) {
  return g_pcie_link_cap;
}

uint32_t nv_pci_cfg_mirror_base(void) {
  return nv_arch_is_hopper_plus(g_nv_hw.arch)
             ? NV_EP_PCFGM_BASE
             : NV_PBUS_PCI_CFG_MIRROR;
}

uint32_t nv_pci_cfg_mirror_size(void) {
  return nv_arch_is_hopper_plus(g_nv_hw.arch)
             ? NV_EP_PCFGM_SIZE
             : NV_PBUS_PCI_CFG_MIRROR_SIZE;
}

/*
 * BAR0 + pci_cfg_mirror (0x088000 on Ada, 0x092000 NV_EP_PCFGM on Blackwell)
 * mirrors the GPU's PCI configuration space into MMIO. Reading Link Status via
 * this mirror avoids acquiring nv_pci_cfg_lock and slow 0xCF8/0xCFC port I/O
 * once BAR0 is live; we validate the mirrored Vendor ID at +0x00 before
 * trusting it and fall back to legacy PCI config reads otherwise.
 */
uint16_t nv_pci_pcie_link_sta(void) {
  if (!g_pcie_cap_off)
    return 0;
  uint32_t cfg_base = nv_pci_cfg_mirror_base();
  if (g_bar0 && (nv_rd32(cfg_base) & MASK_U16) == NV_VENDOR_NVIDIA) {
    uint32_t lcs =
        nv_rd32(cfg_base + (uint32_t)g_pcie_cap_off + PCI_EXP_LNKCTL_LNKSTA_OFF);
    return (uint16_t)(lcs >> PCI_EXP_LNKSTA_SHIFT);
  }
  if (!g_nv_hw.vendor_id)
    return 0;
  return nv_pci_rd16(g_nv_hw.bus, g_nv_hw.slot, g_nv_hw.func,
                     (uint8_t)(g_pcie_cap_off + PCI_EXP_LNKSTA_OFF));
}

uint32_t nv_vfn_leaf_count(void) {
  return nv_arch_is_hopper_plus(g_nv_hw.arch) ? NV_VFN_INTR_LEAF_COUNT_MAX
                                              : NV_VFN_INTR_LEAF_COUNT_ADA;
}

uint32_t nv_vfn_tree_mask(void) {
  return nv_arch_is_hopper_plus(g_nv_hw.arch) ? NV_VFN_INTR_TREE_MASK_HOP
                                              : NV_VFN_INTR_TREE_MASK_ADA;
}

/*
 * Compute the VFN top-subtree mask to arm in NV_VFN_CPU_INTR_REARM.
 * Always arms subtrees 0..3 (0x0F, leaves 0..7, matching Linux 7.0 nouveau
 * tu102_vfn_intr on Ada and Blackwell GB202 where nonStall is in leaf 0 and
 * gsp_stall=155 is in leaf 4), and widens into subtrees 4..7 only when a
 * registered GSP or non-stall vector actually resides in leaves 8..15.
 */
static uint32_t nv_vfn_active_tree_mask(void) {
  uint32_t mask = NV_VFN_INTR_TREE_MASK_ADA;
  uint32_t leaf_cnt = nv_vfn_leaf_count();
  if (g_gsp_intr_armed && g_gsp_leaf < leaf_cnt)
    mask |= 1U << (g_gsp_leaf / NV_VFN_INTR_LEAVES_PER_TOP);
  for (uint32_t i = NV_VFN_INTR_LEAF_COUNT_ADA; i < leaf_cnt; i++) {
    if (g_nonstall_mask[i])
      mask |= 1U << (i / NV_VFN_INTR_LEAVES_PER_TOP);
  }
  return mask & nv_vfn_tree_mask();
}

void nv_intr_register_gsp(uint32_t gsp_stall_vec) {
  uint32_t leaf_cnt = nv_vfn_leaf_count();
  if (gsp_stall_vec == NV_VFN_INTR_VEC_INVALID ||
      gsp_stall_vec >= leaf_cnt * DWORD_BITS)
    return;
  uint32_t all_trees = nv_vfn_tree_mask();
  uint64_t f = spinlock_acquire_irqsave(&nv_intr_lock);
  g_gsp_leaf = gsp_stall_vec >> NV_VFN_INTR_LEAF_SHIFT;
  g_gsp_bit = 1U << (gsp_stall_vec & NV_VFN_INTR_BIT_MASK);
  g_gsp_intr_armed = 1;
  /* Unarm, clear stale pending status before enabling (matches Linux
   * nvkm_intr_allow_locked), then rearm active subtrees for a 0->1 edge. */
  nv_wr32(NV_VFN_CPU_INTR_UNARM, all_trees);
  nv_wr32(NV_VFN_CPU_INTR_LEAF(g_gsp_leaf), g_gsp_bit);
  nv_wr32(NV_VFN_CPU_INTR_LEAF_EN_SET(g_gsp_leaf), g_gsp_bit);
  nv_wr32(NV_VFN_CPU_INTR_REARM, nv_vfn_active_tree_mask());
  nv_pci_msi_rearm_if_needed();
  spinlock_release_irqrestore(&nv_intr_lock, f);
}

void nv_intr_register_nonstall_vecs(const uint32_t *vecs, uint32_t count) {
  uint32_t vec_max = nv_vfn_leaf_count() * DWORD_BITS;
  uint64_t f = spinlock_acquire_irqsave(&nv_intr_lock);
  for (uint32_t i = 0; i < count; i++) {
    uint32_t v = vecs[i];
    if (v == NV_VFN_INTR_VEC_INVALID || v >= vec_max)
      continue;
    uint32_t leaf = v >> NV_VFN_INTR_LEAF_SHIFT;
    uint32_t bit = 1U << (v & NV_VFN_INTR_BIT_MASK);
    g_nonstall_mask[leaf] |= bit;
  }
  spinlock_release_irqrestore(&nv_intr_lock, f);
}

int nv_intr_enable_nonstall(void) {
  uint32_t leaf_cnt = nv_vfn_leaf_count();
  uint32_t all_trees = nv_vfn_tree_mask();
  uint64_t f = spinlock_acquire_irqsave(&nv_intr_lock);
  nv_wr32(NV_VFN_CPU_INTR_UNARM, all_trees);
  for (uint32_t i = 0; i < leaf_cnt; i++) {
    uint32_t keep = g_nonstall_mask[i];
    if (g_gsp_intr_armed && i == g_gsp_leaf)
      keep |= g_gsp_bit;
    /* Mask and clear any stray/unregistered leaf bits left by VBIOS or GSP-RM
     * so an unhandled bit cannot latch NV_VFN_CPU_INTR_TOP high permanently. */
    uint32_t drop = ~keep;
    if (drop) {
      nv_wr32(NV_VFN_CPU_INTR_LEAF_EN_CLR(i), drop);
      nv_wr32(NV_VFN_CPU_INTR_LEAF(i), drop);
    }
    if (g_nonstall_mask[i]) {
      nv_wr32(NV_VFN_CPU_INTR_LEAF(i), g_nonstall_mask[i]);
      nv_wr32(NV_VFN_CPU_INTR_LEAF_EN_SET(i), g_nonstall_mask[i]);
    }
  }
  uint32_t rearm = nv_vfn_active_tree_mask();
  nv_wr32(NV_VFN_CPU_INTR_REARM, rearm);
  nv_pci_msi_rearm_if_needed();
  uint32_t ns0 = g_nonstall_mask[0];
  uint32_t gleaf = g_gsp_leaf;
  uint64_t tot = __atomic_load_n(&g_msi_total, __ATOMIC_RELAXED);
  uint64_t gsp = __atomic_load_n(&g_msi_gsp, __ATOMIC_RELAXED);
  uint64_t nsc = __atomic_load_n(&g_msi_nonstall, __ATOMIC_RELAXED);
  spinlock_release_irqrestore(&nv_intr_lock, f);

  uart_puts("[NV] INTR armed: rearm=0x");
  uart_print_hex(rearm);
  uart_puts(" gsp_leaf=");
  print_int((int)gleaf);
  uart_puts(" ns0=0x");
  uart_print_hex(ns0);
  uart_puts(" msi_so_far=");
  print_int((int)tot);
  uart_puts(" (gsp=");
  print_int((int)gsp);
  uart_puts(" ns=");
  print_int((int)nsc);
  uart_puts(")\n");
  return 0;
}

void nv_msi_register_sync_cb(nv_msi_sync_cb_t cb) {
  uint64_t f = spinlock_acquire_irqsave(&nv_intr_lock);
  g_msi_sync_cb = cb;
  spinlock_release_irqrestore(&nv_intr_lock, f);
}

/*
 * Quiesce the GPU's VFN interrupt tree, disable PCI MSI delivery, and clear
 * PCI Bus Master so the device emits no stray DMA or MSI writes while the VM
 * tears down after nv_gsp_unload(). Leaves BAR0 MMIO decode enabled for final
 * register diagnostics.
 */
void nv_pci_quiesce(void) {
  if (!g_bar0)
    return;

  uint32_t leaf_cnt = nv_vfn_leaf_count();
  uint32_t tree_mask = nv_vfn_tree_mask();
  uint64_t f = spinlock_acquire_irqsave(&nv_intr_lock);
  g_gsp_intr_armed = 0;
  g_msi_sync_cb = 0;
  for (uint32_t i = 0; i < NV_VFN_INTR_LEAF_COUNT_MAX; i++)
    g_nonstall_mask[i] = 0;

  nv_wr32(NV_VFN_CPU_INTR_UNARM, tree_mask);
  for (uint32_t i = 0; i < leaf_cnt; i++) {
    nv_wr32(NV_VFN_CPU_INTR_LEAF_EN_CLR(i), MASK_U32);
    nv_wr32(NV_VFN_CPU_INTR_LEAF(i), MASK_U32);
  }
  spinlock_release_irqrestore(&nv_intr_lock, f);

  if (g_msi_cap_off) {
    uint8_t ctl_off = (uint8_t)(g_msi_cap_off + PCI_MSI_CTL_OFF);
    uint16_t ctl = nv_pci_rd16(g_nv_hw.bus, g_nv_hw.slot, g_nv_hw.func, ctl_off);
    if (ctl & PCI_MSI_CTL_ENABLE)
      nv_pci_wr16(g_nv_hw.bus, g_nv_hw.slot, g_nv_hw.func, ctl_off,
                  (uint16_t)(ctl & ~(uint32_t)PCI_MSI_CTL_ENABLE));
  }

  uint16_t cmd = nv_pci_rd16(g_nv_hw.bus, g_nv_hw.slot, g_nv_hw.func, PCI_CFG_COMMAND);
  if (cmd & PCI_CMD_BUS_MASTER) {
    cmd = (uint16_t)((cmd & ~(uint32_t)PCI_CMD_BUS_MASTER) | PCI_CMD_INTX_DISABLE);
    nv_pci_wr16(g_nv_hw.bus, g_nv_hw.slot, g_nv_hw.func, PCI_CFG_COMMAND, cmd);
  }
}

/*
 * Top-half MSI handler for IDT vector 0x50. Unarms the arch-appropriate VFN
 * top subtrees (4 pre-Hopper, 8 on Hopper/Blackwell), checks each pair of VFN
 * leaf registers flagged in NV_VFN_CPU_INTR_TOP, acknowledges GSP stall
 * interrupts (SWGEN0 for RPC completions, plus GSP INTR_RETRIGGER so racing
 * edges re-assert) and non-stall engine fence interrupts, then rearms both
 * VFN and the PCI MSI mirror before invoking the completion callback once.
 */
void nv_msi_irq_handler(void) {
  if (!g_bar0)
    return;

  uint64_t tot = __atomic_add_fetch(&g_msi_total, 1ULL, __ATOMIC_RELAXED);
  uint32_t leaf_cnt = nv_vfn_leaf_count();
  uint32_t all_trees = nv_vfn_tree_mask();
  nv_wr32(NV_VFN_CPU_INTR_UNARM, all_trees);
  uint32_t top = nv_rd32(NV_VFN_CPU_INTR_TOP);
  int gsp_event = 0;
  int nonstall_event = 0;
  int unh_event = 0;

  for (uint32_t leaf = 0; leaf < leaf_cnt; leaf++) {
    if (!(top & (1U << (leaf / NV_VFN_INTR_LEAVES_PER_TOP))))
      continue;
    uint32_t pending = nv_rd32(NV_VFN_CPU_INTR_LEAF(leaf));
    if (!pending)
      continue;

    if (g_gsp_intr_armed && leaf == g_gsp_leaf && (pending & g_gsp_bit)) {
      nv_wr32(NV_VFN_CPU_INTR_LEAF(leaf), g_gsp_bit);
      uint32_t flcn_intr = nv_rd32(NV_FLCN_GSP_BASE + NV_FLCN_IRQSTAT_OFF);
      uint32_t flcn_mask = nv_rd32(NV_FLCN_GSP_BASE + NV_FLCN_RISCV_IRQMASK_OFF);
      uint32_t flcn_dest = nv_rd32(NV_FLCN_GSP_BASE + NV_FLCN_RISCV_IRQDEST_OFF);
      uint32_t stat = flcn_intr & flcn_mask & flcn_dest;
      if (stat & NV_FLCN_IRQ_SWGEN0_BIT) {
        nv_wr32(NV_FLCN_GSP_BASE + NV_FLCN_IRQSCLR_OFF, NV_FLCN_IRQ_SWGEN0_BIT);
        gsp_event = 1;
        stat &= ~NV_FLCN_IRQ_SWGEN0_BIT;
      }
      if (stat) {
        nv_wr32(NV_FLCN_GSP_BASE + NV_FLCN_IRQMCLR_OFF, stat);
        nv_wr32(NV_FLCN_GSP_BASE + NV_FLCN_IRQSCLR_OFF, stat);
      }
      nv_wr32(NV_FLCN_GSP_BASE + NV_FLCN_INTR_RETRIGGER_OFF, NV_FLCN_INTR_RETRIGGER_BIT);
      pending &= ~g_gsp_bit;
    }

    uint32_t ns = pending & g_nonstall_mask[leaf];
    if (ns) {
      nv_wr32(NV_VFN_CPU_INTR_LEAF(leaf), ns);
      nonstall_event = 1;
      pending &= ~ns;
    }

    /* Storm/latch guard (matches Linux nvkm_intr): clear and disable any
     * unhandled pending leaf bits so TOP cannot remain stuck asserted. */
    if (pending) {
      nv_wr32(NV_VFN_CPU_INTR_LEAF_EN_CLR(leaf), pending);
      nv_wr32(NV_VFN_CPU_INTR_LEAF(leaf), pending);
      unh_event = 1;
    }
  }

  uint64_t gsp_cnt = gsp_event
                         ? __atomic_add_fetch(&g_msi_gsp, 1ULL, __ATOMIC_RELAXED)
                         : __atomic_load_n(&g_msi_gsp, __ATOMIC_RELAXED);
  uint64_t ns_cnt = nonstall_event
                        ? __atomic_add_fetch(&g_msi_nonstall, 1ULL, __ATOMIC_RELAXED)
                        : __atomic_load_n(&g_msi_nonstall, __ATOMIC_RELAXED);
  uint64_t unh_cnt = unh_event
                         ? __atomic_add_fetch(&g_msi_unhandled, 1ULL, __ATOMIC_RELAXED)
                         : __atomic_load_n(&g_msi_unhandled, __ATOMIC_RELAXED);

  nv_wr32(NV_VFN_CPU_INTR_REARM, nv_vfn_active_tree_mask());
  nv_pci_msi_rearm_if_needed();

  if (gsp_event)
    nv_gsp_irq_notify();

  if (nonstall_event) {
    nv_msi_sync_cb_t cb = g_msi_sync_cb;
    if (cb)
      cb();
    else if (nv_sync_on_msi_irq)
      nv_sync_on_msi_irq();
  }

  /* Log at most twice (first IDT 0x50 entry ever + first non-stall MSI) so
   * Boot #7 proves live hardware MSI delivery without spamming serial. */
  if (tot == 1ULL || (nonstall_event && ns_cnt == 1ULL)) {
    uart_puts("[NV] INTR MSI fired: total=");
    print_int((int)tot);
    uart_puts(" gsp=");
    print_int((int)gsp_cnt);
    uart_puts(" ns=");
    print_int((int)ns_cnt);
    uart_puts(" unh=");
    print_int((int)unh_cnt);
    uart_puts(" top=0x");
    uart_print_hex(top);
    uart_puts("\n");
  }
}

#endif /* __x86_64__ */
