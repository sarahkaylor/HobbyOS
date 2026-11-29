#ifdef __x86_64__

#include "nv_priv.h"
#include "nv_internal.h"
#include "kmem.h"
#include "frame.h"
#include "lock.h"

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
static uint32_t g_nonstall_mask[8];
static nv_msi_sync_cb_t g_msi_sync_cb;
static uint8_t g_pcie_cap_off;
static uint32_t g_pcie_link_cap;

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
  return (1U << 31) | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
         ((uint32_t)func << 8) | ((uint32_t)off & 0xFCU);
}

static uint32_t nv_pci_rd32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
  spinlock_acquire(&nv_pci_cfg_lock);
  outl(0xCF8, nv_pci_addr(bus, slot, func, off));
  uint32_t v = inl(0xCFC);
  spinlock_release(&nv_pci_cfg_lock);
  return v;
}

static void nv_pci_wr32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off,
                        uint32_t val) {
  spinlock_acquire(&nv_pci_cfg_lock);
  outl(0xCF8, nv_pci_addr(bus, slot, func, off));
  outl(0xCFC, val);
  spinlock_release(&nv_pci_cfg_lock);
}

static uint16_t nv_pci_rd16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
  uint32_t v = nv_pci_rd32(bus, slot, func, off & ~3U);
  return (uint16_t)((v >> ((off & 2U) * 8U)) & 0xFFFFU);
}

static void nv_pci_wr16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off,
                        uint16_t val) {
  uint8_t reg = off & ~3U;
  uint32_t shift = (uint32_t)(off & 2U) * 8U;
  spinlock_acquire(&nv_pci_cfg_lock);
  outl(0xCF8, nv_pci_addr(bus, slot, func, reg));
  uint32_t v = inl(0xCFC);
  v = (v & ~(0xFFFFU << shift)) | ((uint32_t)val << shift);
  outl(0xCF8, nv_pci_addr(bus, slot, func, reg));
  outl(0xCFC, v);
  spinlock_release(&nv_pci_cfg_lock);
}

static uint8_t nv_pci_rd8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
  uint32_t v = nv_pci_rd32(bus, slot, func, off & ~3U);
  return (uint8_t)((v >> ((off & 3U) * 8U)) & 0xFFU);
}

int nv_dma_alloc(struct nv_dma_buf *buf, uint32_t size) {
  if (!buf || size == 0)
    return -22;
  uint32_t pages = (size + FRAME_SIZE - 1U) / FRAME_SIZE;
  uint64_t phys = (pages == 1) ? frame_alloc() : frame_alloc_contig((int)pages);
  if (!phys)
    return -12;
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
    return 0xFFFFFFFFU;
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
  uint32_t hi = nv_rd32(reg + 4U);
  return ((uint64_t)hi << 32) | lo;
}

void nv_wr64(uint32_t reg, uint64_t val) {
  nv_wr32(reg, (uint32_t)(val & 0xFFFFFFFFULL));
  nv_wr32(reg + 4U, (uint32_t)(val >> 32));
}

uint64_t nv_ptimer_read(void) {
  uint32_t hi0, lo, hi1;
  do {
    hi0 = nv_rd32(NV_PTIMER_TIME_1);
    lo = nv_rd32(NV_PTIMER_TIME_0);
    hi1 = nv_rd32(NV_PTIMER_TIME_1);
  } while (hi0 != hi1);
  return ((uint64_t)hi1 << 32) | lo;
}

void nv_pramin_write(uint64_t fb_offset, const void *src, uint32_t len) {
  const uint8_t *p = (const uint8_t *)src;
  spinlock_acquire(&nv_pramin_lock);
  uint32_t saved_win = nv_rd32(NV_PBUS_BAR0_WINDOW);
  uint64_t cur_win = ~0ULL;
  uint32_t pos = 0;

  while (pos < len) {
    uint64_t off = fb_offset + pos;
    uint64_t win = off >> 16;
    uint32_t woff = (uint32_t)(off & 0xFFFFULL);
    if (win != cur_win) {
      nv_wr32(NV_PBUS_BAR0_WINDOW, (uint32_t)(win & 0x00FFFFFFULL));
      (void)nv_rd32(NV_PBUS_BAR0_WINDOW);
      cur_win = win;
    }
    if ((woff & 3U) == 0 && (len - pos) >= 4U) {
      uint32_t v = (uint32_t)p[pos] | ((uint32_t)p[pos + 1] << 8) |
                   ((uint32_t)p[pos + 2] << 16) | ((uint32_t)p[pos + 3] << 24);
      nv_wr32(NV_PRAMIN_BASE + woff, v);
      pos += 4U;
    } else {
      uint32_t aligned = woff & ~3U;
      uint32_t shift = (woff & 3U) * 8U;
      uint32_t v = nv_rd32(NV_PRAMIN_BASE + aligned);
      v = (v & ~(0xFFU << shift)) | ((uint32_t)p[pos] << shift);
      nv_wr32(NV_PRAMIN_BASE + aligned, v);
      pos++;
    }
  }

  nv_wr32(NV_PBUS_BAR0_WINDOW, saved_win);
  spinlock_release(&nv_pramin_lock);
}

void nv_pramin_read(uint64_t fb_offset, void *dst, uint32_t len) {
  uint8_t *p = (uint8_t *)dst;
  spinlock_acquire(&nv_pramin_lock);
  uint32_t saved_win = nv_rd32(NV_PBUS_BAR0_WINDOW);
  uint64_t cur_win = ~0ULL;
  uint32_t pos = 0;

  while (pos < len) {
    uint64_t off = fb_offset + pos;
    uint64_t win = off >> 16;
    uint32_t woff = (uint32_t)(off & 0xFFFFULL);
    if (win != cur_win) {
      nv_wr32(NV_PBUS_BAR0_WINDOW, (uint32_t)(win & 0x00FFFFFFULL));
      (void)nv_rd32(NV_PBUS_BAR0_WINDOW);
      cur_win = win;
    }
    if ((woff & 3U) == 0 && (len - pos) >= 4U) {
      uint32_t v = nv_rd32(NV_PRAMIN_BASE + woff);
      p[pos] = (uint8_t)(v & 0xFFU);
      p[pos + 1] = (uint8_t)((v >> 8) & 0xFFU);
      p[pos + 2] = (uint8_t)((v >> 16) & 0xFFU);
      p[pos + 3] = (uint8_t)((v >> 24) & 0xFFU);
      pos += 4U;
    } else {
      uint32_t v = nv_rd32(NV_PRAMIN_BASE + (woff & ~3U));
      p[pos] = (uint8_t)((v >> ((woff & 3U) * 8U)) & 0xFFU);
      pos++;
    }
  }

  nv_wr32(NV_PBUS_BAR0_WINDOW, saved_win);
  spinlock_release(&nv_pramin_lock);
}

void nv_pramin_zero(uint64_t fb_offset, uint64_t len) {
  spinlock_acquire(&nv_pramin_lock);
  uint32_t saved_win = nv_rd32(NV_PBUS_BAR0_WINDOW);
  uint64_t cur_win = ~0ULL;
  uint64_t pos = 0;

  while (pos < len) {
    uint64_t off = fb_offset + pos;
    uint64_t win = off >> 16;
    uint32_t woff = (uint32_t)(off & 0xFFFFULL);
    if (win != cur_win) {
      nv_wr32(NV_PBUS_BAR0_WINDOW, (uint32_t)(win & 0x00FFFFFFULL));
      (void)nv_rd32(NV_PBUS_BAR0_WINDOW);
      cur_win = win;
    }
    if ((woff & 3U) == 0 && (len - pos) >= 4U) {
      nv_wr32(NV_PRAMIN_BASE + woff, 0);
      pos += 4U;
    } else {
      uint32_t aligned = woff & ~3U;
      uint32_t shift = (woff & 3U) * 8U;
      uint32_t v = nv_rd32(NV_PRAMIN_BASE + aligned);
      v &= ~(0xFFU << shift);
      nv_wr32(NV_PRAMIN_BASE + aligned, v);
      pos++;
    }
  }

  nv_wr32(NV_PBUS_BAR0_WINDOW, saved_win);
  spinlock_release(&nv_pramin_lock);
}

static void probe_bar(uint8_t bus, uint8_t slot, uint8_t func, uint8_t reg,
                      uint64_t *phys_out, uint64_t *size_out) {
  uint16_t cmd = nv_pci_rd16(bus, slot, func, 0x04);
  nv_pci_wr16(bus, slot, func, 0x04, (uint16_t)(cmd & ~0x0003U));

  uint32_t orig_lo = nv_pci_rd32(bus, slot, func, reg);
  int is64 = ((orig_lo & 0x06U) == 0x04U);
  uint32_t orig_hi = is64 ? nv_pci_rd32(bus, slot, func, (uint8_t)(reg + 4U)) : 0;

  nv_pci_wr32(bus, slot, func, reg, 0xFFFFFFFFU);
  if (is64)
    nv_pci_wr32(bus, slot, func, (uint8_t)(reg + 4U), 0xFFFFFFFFU);

  uint32_t mask_lo = nv_pci_rd32(bus, slot, func, reg);
  uint32_t mask_hi = is64 ? nv_pci_rd32(bus, slot, func, (uint8_t)(reg + 4U)) : 0xFFFFFFFFU;

  nv_pci_wr32(bus, slot, func, reg, orig_lo);
  if (is64)
    nv_pci_wr32(bus, slot, func, (uint8_t)(reg + 4U), orig_hi);
  nv_pci_wr16(bus, slot, func, 0x04, cmd);

  uint64_t phys = ((uint64_t)orig_hi << 32) | (orig_lo & ~0xFULL);
  uint64_t mask = ((uint64_t)mask_hi << 32) | (mask_lo & ~0xFULL);
  uint64_t size = mask ? ((~mask) + 1ULL) : 0;

  *phys_out = phys;
  *size_out = size;
}

static uint8_t find_pci_cap(uint8_t bus, uint8_t slot, uint8_t func, uint8_t cap_id) {
  uint16_t status = nv_pci_rd16(bus, slot, func, 0x06);
  if (!(status & (1U << 4)))
    return 0;
  uint8_t ptr = nv_pci_rd8(bus, slot, func, 0x34) & 0xFCU;
  for (int guard = 0; guard < 64 && ptr >= 0x40; guard++) {
    uint8_t id = nv_pci_rd8(bus, slot, func, ptr);
    if (id == cap_id)
      return ptr;
    ptr = nv_pci_rd8(bus, slot, func, (uint8_t)(ptr + 1U)) & 0xFCU;
  }
  return 0;
}

static int setup_pci_msi(uint8_t bus, uint8_t slot, uint8_t func) {
  /* Ensure MSI-X is disabled if capability exists. */
  uint8_t msix_cap = find_pci_cap(bus, slot, func, 0x11);
  if (msix_cap) {
    uint16_t msix_ctl = nv_pci_rd16(bus, slot, func, (uint8_t)(msix_cap + 2U));
    if (msix_ctl & 0x8000U)
      nv_pci_wr16(bus, slot, func, (uint8_t)(msix_cap + 2U),
                  (uint16_t)(msix_ctl & ~0x8000U));
  }

  uint8_t msi_cap = find_pci_cap(bus, slot, func, 0x05);
  if (!msi_cap) {
    uart_puts("[NV] FAIL: PCI MSI capability (0x05) missing\n");
    return -19;
  }

  uint32_t bsp_lapic_id = (*(volatile uint32_t *)phys_to_virt(0xFEE00020ULL)) >> 24;
  uint16_t ctl = nv_pci_rd16(bus, slot, func, (uint8_t)(msi_cap + 2U));
  int is64 = (ctl & (1U << 7)) != 0;

  /* Target BSP LAPIC, Fixed delivery, Edge triggered, Vector 0x50. */
  uint32_t msg_addr_lo = 0xFEE00000U | ((bsp_lapic_id & 0xFFU) << 12);
  nv_pci_wr32(bus, slot, func, (uint8_t)(msi_cap + 4U), msg_addr_lo);
  if (is64) {
    nv_pci_wr32(bus, slot, func, (uint8_t)(msi_cap + 8U), 0);
    nv_pci_wr16(bus, slot, func, (uint8_t)(msi_cap + 12U), NV_MSI_VECTOR);
  } else {
    nv_pci_wr16(bus, slot, func, (uint8_t)(msi_cap + 8U), NV_MSI_VECTOR);
  }

  /* If per-vector masking supported, unmask vector 0. */
  if (ctl & (1U << 8)) {
    uint8_t mask_off = is64 ? (uint8_t)(msi_cap + 16U) : (uint8_t)(msi_cap + 12U);
    nv_pci_wr32(bus, slot, func, mask_off, 0);
  }

  /* Single MSI vector (MME=0), MSI Enable=1. */
  ctl = (uint16_t)((ctl & ~(7U << 4)) | 1U);
  nv_pci_wr16(bus, slot, func, (uint8_t)(msi_cap + 2U), ctl);

  /* Disable legacy INTx in PCI Command. */
  uint16_t cmd = nv_pci_rd16(bus, slot, func, 0x04);
  cmd |= (1U << 10);
  nv_pci_wr16(bus, slot, func, 0x04, cmd);

  uart_puts("[NV] MSI armed: vec=0x50 lapic=");
  print_int((int)bsp_lapic_id);
  uart_puts(is64 ? " 64-bit\n" : " 32-bit\n");
  return 0;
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
  uint8_t fbus = 0, fslot = 0, ffunc = 0;
  uint16_t fdev = 0;

  for (int bus = 0; bus < 256 && !found; bus++) {
    for (int slot = 0; slot < 32 && !found; slot++) {
      uint32_t id0 = nv_pci_rd32((uint8_t)bus, (uint8_t)slot, 0, 0x00);
      uint16_t ven0 = (uint16_t)(id0 & 0xFFFFU);
      if (ven0 == 0xFFFFU)
        continue;
      uint8_t hdr0 = nv_pci_rd8((uint8_t)bus, (uint8_t)slot, 0, 0x0E);
      int max_func = (hdr0 & 0x80U) ? 8 : 1;
      for (int func = 0; func < max_func; func++) {
        uint32_t id = (func == 0) ? id0 : nv_pci_rd32((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0x00);
        uint16_t ven = (uint16_t)(id & 0xFFFFU);
        uint16_t dev = (uint16_t)(id >> 16);
        if (ven == NV_VENDOR_NVIDIA) {
          uart_puts("[NV] PCI GPU candidate ");
          uart_print_hex(((uint64_t)bus << 16) | ((uint64_t)slot << 8) | (uint64_t)func);
          uart_puts(" dev=0x");
          uart_print_hex(dev);
          uart_puts("\n");
          if (dev == NV_DEV_AD102_RTX6000_ADA) {
            fbus = (uint8_t)bus;
            fslot = (uint8_t)slot;
            ffunc = (uint8_t)func;
            fdev = dev;
            found = 1;
            break;
          }
        }
      }
    }
  }

  if (!found)
    return -19; /* -ENODEV */

  memset(&g_nv_hw, 0, sizeof(g_nv_hw));
  g_nv_hw.vendor_id = NV_VENDOR_NVIDIA;
  g_nv_hw.device_id = fdev;
  g_nv_hw.revision = nv_pci_rd8(fbus, fslot, ffunc, 0x08);
  g_nv_hw.bus = fbus;
  g_nv_hw.slot = fslot;
  g_nv_hw.func = ffunc;
  g_nv_hw.msi_vector = NV_MSI_VECTOR;

  /* Transition to D0 if PCI Power Management cap is present. */
  uint8_t pm_cap = find_pci_cap(fbus, fslot, ffunc, 0x01);
  if (pm_cap) {
    uint16_t pmcsr = nv_pci_rd16(fbus, fslot, ffunc, (uint8_t)(pm_cap + 4U));
    if ((pmcsr & 0x0003U) != 0) {
      nv_pci_wr16(fbus, fslot, ffunc, (uint8_t)(pm_cap + 4U), (uint16_t)(pmcsr & ~0x0003U));
      nv_mdelay(10);
    }
  }

  /* Enable Memory Space + Bus Master. */
  uint16_t cmd = nv_pci_rd16(fbus, fslot, ffunc, 0x04);
  cmd |= 0x0006U;
  nv_pci_wr16(fbus, fslot, ffunc, 0x04, cmd);

  /* Walk PCI BARs (0x10..0x24) handling both 32-bit and 64-bit MMIO BARs. */
  for (uint8_t reg = 0x10U; reg <= 0x24U;) {
    uint32_t orig_lo = nv_pci_rd32(fbus, fslot, ffunc, reg);
    if (orig_lo & 1U) {
      reg = (uint8_t)(reg + 4U);
      continue;
    }
    int is64 = ((orig_lo & 0x06U) == 0x04U);
    if (is64 && reg > 0x20U)
      break;
    uint64_t bphys = 0, bsize = 0;
    probe_bar(fbus, fslot, ffunc, reg, &bphys, &bsize);
    if (reg == 0x10U) {
      g_nv_hw.bar0_phys = bphys;
      g_nv_hw.bar0_size = bsize;
    } else if (bphys && !g_nv_hw.bar1_phys) {
      g_nv_hw.bar1_phys = bphys;
      g_nv_hw.bar1_size = bsize;
    } else if (bphys && !g_nv_hw.bar2_phys) {
      g_nv_hw.bar2_phys = bphys;
      g_nv_hw.bar2_size = bsize;
    }
    reg = (uint8_t)(reg + (is64 ? 8U : 4U));
  }

  if (!g_nv_hw.bar0_phys || !g_nv_hw.bar0_size) {
    uart_puts("[NV] FAIL: BAR0 missing\n");
    return -19;
  }

  g_bar0 = (volatile uint8_t *)ioremap(g_nv_hw.bar0_phys, g_nv_hw.bar0_size);
  g_nv_hw.bar0 = (volatile void *)g_bar0;
  if (!g_bar0) {
    uart_puts("[NV] FAIL: ioremap BAR0 failed\n");
    return -12;
  }

  if (g_nv_hw.bar1_phys && g_nv_hw.bar1_size) {
    uint64_t map_sz = g_nv_hw.bar1_size > (256ULL << 20)
                          ? (256ULL << 20)
                          : g_nv_hw.bar1_size;
    g_bar1 = (volatile uint8_t *)ioremap_wc(g_nv_hw.bar1_phys, map_sz);
    g_nv_hw.bar1 = (volatile void *)g_bar1;
    if (!g_bar1) {
      uart_puts("[NV] FAIL: ioremap_wc BAR1 failed\n");
      return -12;
    }
  }

  if (g_nv_hw.bar2_phys && g_nv_hw.bar2_size) {
    uint64_t map_sz = g_nv_hw.bar2_size > (32ULL << 20)
                          ? (32ULL << 20)
                          : g_nv_hw.bar2_size;
    g_bar2 = (volatile uint8_t *)ioremap_wc(g_nv_hw.bar2_phys, map_sz);
    g_nv_hw.bar2 = (volatile void *)g_bar2;
    if (!g_bar2) {
      uart_puts("[NV] FAIL: ioremap_wc BAR2(3) failed\n");
      return -12;
    }
  }

  uint32_t boot0 = nv_rd32(NV_PMC_BOOT_0);
  uint32_t boot42 = nv_rd32(NV_PMC_BOOT_42);
  if (boot0 == 0xFFFFFFFFU || boot0 == 0) {
    uart_puts("[NV] FAIL: BAR0 PMC_BOOT_0 read returned ");
    uart_print_hex(boot0);
    uart_puts("\n");
    return -5;
  }

  g_nv_hw.chipset = (boot42 >> 20) & 0x1FFU;
  g_nv_hw.arch = ((boot42 >> 24) & 0x1FU) << 4;
  g_nv_hw.vram_total = (uint64_t)nv_rd32(0x1183A4U) << 20;
  g_nv_hw.ptimer_freq = 1000000000ULL;

  /* AD10x hardware class defaults (confirmed from open-gpu / nouveau ad10x.c). */
  g_nv_hw.usermode_class = 0xC561U;
  g_nv_hw.gpfifo_class = 0xC56FU;
  g_nv_hw.ce_class = 0xC7B5U;
  g_nv_hw.gr_class = 0xC997U;
  g_nv_hw.comp_class = 0xC9C0U;

  int rc = setup_pci_msi(fbus, fslot, ffunc);
  if (rc < 0)
    return rc;

  g_pcie_cap_off = find_pci_cap(fbus, fslot, ffunc, 0x10U);
  if (g_pcie_cap_off)
    g_pcie_link_cap =
        nv_pci_rd32(fbus, fslot, ffunc, (uint8_t)(g_pcie_cap_off + 0x0CU));

  /* Arm VFN interrupt tree cleanly at base level and rearm PCI MSI. */
  nv_wr32(NV_VFN_CPU_INTR_UNARM, 0x0000000FU);
  for (uint32_t i = 0; i < 8; i++) {
    nv_wr32(NV_VFN_CPU_INTR_LEAF_EN_CLR(i), 0xFFFFFFFFU);
    nv_wr32(NV_VFN_CPU_INTR_LEAF(i), 0xFFFFFFFFU);
  }
  nv_wr32(NV_VFN_CPU_INTR_REARM, 0x0000000FU);
  nv_wr32(NV_PCI_MSI_REARM, 0);

  uart_puts("[NV] AD102 mapped: BAR0=");
  uart_print_hex(g_nv_hw.bar0_phys);
  uart_puts(" BAR1=");
  uart_print_hex(g_nv_hw.bar1_phys);
  uart_puts(" BAR3=");
  uart_print_hex(g_nv_hw.bar2_phys);
  uart_puts(" chipset=0x");
  uart_print_hex(g_nv_hw.chipset);
  uart_puts(" VRAM=");
  print_int((int)(g_nv_hw.vram_total >> 20));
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

uint16_t nv_pci_pcie_link_sta(void) {
  if (!g_pcie_cap_off)
    return 0;
  if (g_bar0 && (nv_rd32(0x088000U) & 0xFFFFU) == NV_VENDOR_NVIDIA) {
    uint32_t lcs = nv_rd32(0x088000U + (uint32_t)g_pcie_cap_off + 0x10U);
    return (uint16_t)(lcs >> 16);
  }
  if (!g_nv_hw.vendor_id)
    return 0;
  return nv_pci_rd16(g_nv_hw.bus, g_nv_hw.slot, g_nv_hw.func,
                     (uint8_t)(g_pcie_cap_off + 0x12U));
}

void nv_intr_register_gsp(uint32_t gsp_stall_vec) {
  uint64_t f = spinlock_acquire_irqsave(&nv_intr_lock);
  g_gsp_leaf = (gsp_stall_vec >> 5) & 7U;
  g_gsp_bit = 1U << (gsp_stall_vec & 31U);
  g_gsp_intr_armed = 1;
  nv_wr32(NV_VFN_CPU_INTR_LEAF_EN_SET(g_gsp_leaf), g_gsp_bit);
  nv_wr32(NV_VFN_CPU_INTR_REARM, 0x0000000FU);
  nv_wr32(NV_PCI_MSI_REARM, 0);
  spinlock_release_irqrestore(&nv_intr_lock, f);
}

void nv_intr_register_nonstall_vecs(const uint32_t *vecs, uint32_t count) {
  uint64_t f = spinlock_acquire_irqsave(&nv_intr_lock);
  for (uint32_t i = 0; i < count; i++) {
    uint32_t v = vecs[i];
    if (v == 0xFFFFFFFFU || v >= 256U)
      continue;
    uint32_t leaf = v >> 5;
    uint32_t bit = 1U << (v & 31U);
    g_nonstall_mask[leaf] |= bit;
  }
  spinlock_release_irqrestore(&nv_intr_lock, f);
}

int nv_intr_enable_nonstall(void) {
  uint64_t f = spinlock_acquire_irqsave(&nv_intr_lock);
  for (uint32_t i = 0; i < 8; i++) {
    if (g_nonstall_mask[i])
      nv_wr32(NV_VFN_CPU_INTR_LEAF_EN_SET(i), g_nonstall_mask[i]);
  }
  nv_wr32(NV_VFN_CPU_INTR_REARM, 0x0000000FU);
  nv_wr32(NV_PCI_MSI_REARM, 0);
  spinlock_release_irqrestore(&nv_intr_lock, f);
  return 0;
}

void nv_msi_register_sync_cb(nv_msi_sync_cb_t cb) {
  uint64_t f = spinlock_acquire_irqsave(&nv_intr_lock);
  g_msi_sync_cb = cb;
  spinlock_release_irqrestore(&nv_intr_lock, f);
}

void nv_msi_irq_handler(void) {
  if (!g_bar0)
    return;

  nv_wr32(NV_VFN_CPU_INTR_UNARM, 0x0000000FU);
  uint32_t top = nv_rd32(NV_VFN_CPU_INTR_TOP);
  int gsp_event = 0;
  int nonstall_event = 0;

  for (uint32_t leaf = 0; leaf < 8; leaf++) {
    if (!(top & (1U << (leaf / 2U))))
      continue;
    uint32_t pending = nv_rd32(NV_VFN_CPU_INTR_LEAF(leaf));
    if (!pending)
      continue;

    if (g_gsp_intr_armed && leaf == g_gsp_leaf && (pending & g_gsp_bit)) {
      nv_wr32(NV_VFN_CPU_INTR_LEAF(leaf), g_gsp_bit);
      uint32_t flcn_intr = nv_rd32(NV_FLCN_GSP_BASE + 0x0008U);
      uint32_t flcn_mask = nv_rd32(NV_FLCN_GSP_BASE + 0x1528U);
      uint32_t flcn_dest = nv_rd32(NV_FLCN_GSP_BASE + 0x152CU);
      uint32_t stat = flcn_intr & flcn_mask & flcn_dest;
      if (stat & 0x00000040U) {
        nv_wr32(NV_FLCN_GSP_BASE + 0x0004U, 0x00000040U);
        gsp_event = 1;
        stat &= ~0x00000040U;
      }
      if (stat) {
        nv_wr32(NV_FLCN_GSP_BASE + 0x0014U, stat);
        nv_wr32(NV_FLCN_GSP_BASE + 0x0004U, stat);
      }
      nv_wr32(NV_FLCN_GSP_BASE + 0x03E8U, 0x00000001U);
      pending &= ~g_gsp_bit;
    }

    uint32_t ns = pending & g_nonstall_mask[leaf];
    if (ns) {
      nv_wr32(NV_VFN_CPU_INTR_LEAF(leaf), ns);
      nonstall_event = 1;
    }
  }

  nv_wr32(NV_VFN_CPU_INTR_REARM, 0x0000000FU);
  nv_wr32(NV_PCI_MSI_REARM, 0);

  if (gsp_event)
    nv_gsp_irq_notify();

  if (nonstall_event) {
    nv_msi_sync_cb_t cb = g_msi_sync_cb;
    if (cb)
      cb();
    if (nv_sync_on_msi_irq)
      nv_sync_on_msi_irq();
  }
}

#endif /* __x86_64__ */
