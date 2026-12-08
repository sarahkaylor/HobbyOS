#include "ahci.h"

#ifdef __x86_64__

#include "blkdev.h"
#include "frame.h"
#include "kmem.h"
#include "lock.h"
#include "timer.h"
#include <stddef.h>
#include <stdint.h>

extern void uart_puts(const char *s);
extern void print_int(int val);
extern void uart_print_hex(uint64_t val);

#define AHCI_MAX_CTRLS 4
#define AHCI_MAX_PORTS 16
#define AHCI_BOUNCE_PAGES 16u /* 64 KiB = 128 sectors max per command */

/* GHC / HBA global registers */
#define AHCI_REG_CAP    0x00u
#define AHCI_REG_GHC    0x04u
#define AHCI_REG_IS     0x08u
#define AHCI_REG_PI     0x0Cu
#define AHCI_REG_VS     0x10u
#define AHCI_REG_CAP2   0x24u
#define AHCI_REG_BOHC   0x28u

#define AHCI_GHC_HR     (1u << 0)
#define AHCI_GHC_IE     (1u << 1)
#define AHCI_GHC_AE     (1u << 31)

/* Port register offsets (relative to ABAR + 0x100 + port * 0x80) */
#define AHCI_PORT_CLB   0x00u
#define AHCI_PORT_CLBU  0x04u
#define AHCI_PORT_FB    0x08u
#define AHCI_PORT_FBU   0x0Cu
#define AHCI_PORT_IS    0x10u
#define AHCI_PORT_IE    0x14u
#define AHCI_PORT_CMD   0x18u
#define AHCI_PORT_TFD   0x20u
#define AHCI_PORT_SIG   0x24u
#define AHCI_PORT_SSTS  0x28u
#define AHCI_PORT_SCTL  0x2Cu
#define AHCI_PORT_SERR  0x30u
#define AHCI_PORT_SACT  0x34u
#define AHCI_PORT_CI    0x38u

#define AHCI_PxCMD_ST   (1u << 0)
#define AHCI_PxCMD_FRE  (1u << 4)
#define AHCI_PxCMD_FR   (1u << 14)
#define AHCI_PxCMD_CR   (1u << 15)

#define AHCI_SIG_ATA    0x00000101u

#define ATA_CMD_IDENTIFY       0xECu
#define ATA_CMD_READ_DMA_EXT   0x25u
#define ATA_CMD_WRITE_DMA_EXT  0x35u
#define FIS_TYPE_REG_H2D       0x27u

struct ahci_cmd_hdr {
  uint16_t flags;   /* CFL[4:0], W(1<<6), P(1<<7) */
  uint16_t prdtl;   /* PRDT entry count */
  uint32_t prdbc;   /* byte count transferred */
  uint32_t ctba;    /* command table base low */
  uint32_t ctbau;   /* command table base high */
  uint32_t rsvd[4];
} __attribute__((packed));

struct ahci_prdt_entry {
  uint32_t dba;
  uint32_t dbau;
  uint32_t rsvd;
  uint32_t dbc; /* byte count - 1, bit 31 = interrupt */
} __attribute__((packed));

struct ahci_fis_h2d {
  uint8_t fis_type;
  uint8_t pmport_c; /* bit 7 = C (1 = command) */
  uint8_t command;
  uint8_t featurel;
  uint8_t lba0;
  uint8_t lba1;
  uint8_t lba2;
  uint8_t device;
  uint8_t lba3;
  uint8_t lba4;
  uint8_t lba5;
  uint8_t featureh;
  uint8_t countl;
  uint8_t counth;
  uint8_t icc;
  uint8_t control;
  uint8_t rsvd[4];
} __attribute__((packed));

struct ahci_port_ctx {
  int active;
  uint32_t port_num;
  volatile uint8_t *port_regs;
  volatile uint8_t *hba_regs;
  uint64_t dma_frame_pa;
  uint8_t *dma_frame_va; /* 0x000=CLB, 0x400=FB, 0x800=CTBL */
  uint64_t bounce_pa;
  uint8_t *bounce_va;
  uint32_t bounce_pages;
  uint64_t sectors;
  char model[48];
  spinlock_t lock;
};

static struct ahci_port_ctx g_ahci_ports[AHCI_MAX_PORTS];
static int g_ahci_port_count = 0;

static inline void ahci_outl(uint16_t port, uint32_t val) {
  __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint32_t ahci_inl(uint16_t port) {
  uint32_t ret;
  __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
  return ret;
}

static uint32_t ahci_pci_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
  uint32_t addr = ((uint32_t)1 << 31) | ((uint32_t)bus << 16) |
                  ((uint32_t)slot << 11) | ((uint32_t)func << 8) | (off & 0xFCu);
  ahci_outl(0x0CF8, addr);
  return ahci_inl(0x0CFC);
}

static void ahci_pci_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t val) {
  uint32_t addr = ((uint32_t)1 << 31) | ((uint32_t)bus << 16) |
                  ((uint32_t)slot << 11) | ((uint32_t)func << 8) | (off & 0xFCu);
  ahci_outl(0x0CF8, addr);
  ahci_outl(0x0CFC, val);
}

static inline uint32_t ahci_rd32(volatile uint8_t *base, uint32_t off) {
  return *(volatile uint32_t *)(base + off);
}

static inline void ahci_wr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
  *(volatile uint32_t *)(base + off) = v;
}

static void ahci_zero(void *dst, size_t n) {
  uint8_t *p = (uint8_t *)dst;
  for (size_t i = 0; i < n; i++) p[i] = 0;
}

static void ahci_copy(void *dst, const void *src, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static int ahci_stop_cmd(volatile uint8_t *pr) {
  uint32_t cmd = ahci_rd32(pr, AHCI_PORT_CMD);
  cmd &= ~(AHCI_PxCMD_ST | AHCI_PxCMD_FRE);
  ahci_wr32(pr, AHCI_PORT_CMD, cmd);
  uint64_t t0 = timer_get_ms();
  for (uint32_t i = 0; i < 5000000u; i++) {
    uint32_t c = ahci_rd32(pr, AHCI_PORT_CMD);
    if ((c & (AHCI_PxCMD_FR | AHCI_PxCMD_CR)) == 0) return 0;
    if ((i & 0xFFF) == 0 && (timer_get_ms() - t0) > 500u) break;
    __asm__ volatile("pause");
  }
  return -1;
}

static int ahci_start_cmd(volatile uint8_t *pr) {
  uint64_t t0 = timer_get_ms();
  for (uint32_t i = 0; i < 5000000u; i++) {
    if ((ahci_rd32(pr, AHCI_PORT_CMD) & AHCI_PxCMD_CR) == 0) break;
    if ((i & 0xFFF) == 0 && (timer_get_ms() - t0) > 500u) return -1;
    __asm__ volatile("pause");
  }
  uint32_t cmd = ahci_rd32(pr, AHCI_PORT_CMD);
  cmd |= AHCI_PxCMD_FRE;
  ahci_wr32(pr, AHCI_PORT_CMD, cmd);
  cmd |= AHCI_PxCMD_ST;
  ahci_wr32(pr, AHCI_PORT_CMD, cmd);
  return 0;
}

static int ahci_exec_cmd(struct ahci_port_ctx *p, uint8_t ata_cmd,
                         uint64_t lba, uint32_t count, int is_write,
                         uint32_t byte_len) {
  volatile uint8_t *pr = p->port_regs;

  /* Wait for port ready (BSY=0, DRQ=0) */
  uint64_t t0 = timer_get_ms();
  for (uint32_t i = 0; i < 5000000u; i++) {
    uint32_t tfd = ahci_rd32(pr, AHCI_PORT_TFD);
    if ((tfd & 0x88u) == 0) break;
    if ((i & 0xFFF) == 0 && (timer_get_ms() - t0) > 1000u) return -1;
    __asm__ volatile("pause");
  }

  ahci_wr32(pr, AHCI_PORT_IS, 0xFFFFFFFFu);

  uint8_t *ctbl = p->dma_frame_va + 0x800;
  uint64_t ctbl_pa = p->dma_frame_pa + 0x800;
  ahci_zero(ctbl, 0x800);

  struct ahci_fis_h2d *fis = (struct ahci_fis_h2d *)ctbl;
  fis->fis_type = FIS_TYPE_REG_H2D;
  fis->pmport_c = 0x80u; /* Command */
  fis->command = ata_cmd;
  fis->device = (ata_cmd == ATA_CMD_IDENTIFY) ? 0u : (1u << 6); /* LBA mode */
  fis->lba0 = (uint8_t)(lba & 0xFFu);
  fis->lba1 = (uint8_t)((lba >> 8) & 0xFFu);
  fis->lba2 = (uint8_t)((lba >> 16) & 0xFFu);
  fis->lba3 = (uint8_t)((lba >> 24) & 0xFFu);
  fis->lba4 = (uint8_t)((lba >> 32) & 0xFFu);
  fis->lba5 = (uint8_t)((lba >> 40) & 0xFFu);
  fis->countl = (uint8_t)(count & 0xFFu);
  fis->counth = (uint8_t)((count >> 8) & 0xFFu);

  /* Build PRDT entries from bounce_pa */
  struct ahci_prdt_entry *prdt = (struct ahci_prdt_entry *)(ctbl + 0x80);
  uint32_t rem = byte_len;
  uint32_t prdt_cnt = 0;
  uint64_t dma_pa = p->bounce_pa;
  while (rem > 0 && prdt_cnt < 112u) {
    uint32_t chunk = rem > 0x400000u ? 0x400000u : rem;
    prdt[prdt_cnt].dba = (uint32_t)(dma_pa & 0xFFFFFFFFu);
    prdt[prdt_cnt].dbau = (uint32_t)(dma_pa >> 32);
    prdt[prdt_cnt].rsvd = 0;
    prdt[prdt_cnt].dbc = (chunk - 1u) | (rem == chunk ? (1u << 31) : 0u);
    dma_pa += chunk;
    rem -= chunk;
    prdt_cnt++;
  }

  struct ahci_cmd_hdr *hdr = (struct ahci_cmd_hdr *)p->dma_frame_va;
  ahci_zero(hdr, sizeof(*hdr));
  hdr->flags = (uint16_t)((sizeof(struct ahci_fis_h2d) / 4u) |
                          (is_write ? (1u << 6) : 0u));
  hdr->prdtl = (uint16_t)prdt_cnt;
  hdr->prdbc = 0;
  hdr->ctba = (uint32_t)(ctbl_pa & 0xFFFFFFFFu);
  hdr->ctbau = (uint32_t)(ctbl_pa >> 32);

  __asm__ volatile("mfence" ::: "memory");
  ahci_wr32(pr, AHCI_PORT_CI, 1u);

  t0 = timer_get_ms();
  for (uint32_t i = 0; i < 50000000u; i++) {
    uint32_t ci = ahci_rd32(pr, AHCI_PORT_CI);
    uint32_t pis = ahci_rd32(pr, AHCI_PORT_IS);
    if (pis & (1u << 30)) { /* TFES: Task File Error */
      ahci_wr32(pr, AHCI_PORT_IS, pis);
      return -1;
    }
    if ((ci & 1u) == 0) break;
    if ((i & 0xFFF) == 0 && (timer_get_ms() - t0) > 5000u) return -1;
    __asm__ volatile("pause");
  }
  if (ahci_rd32(pr, AHCI_PORT_CI) & 1u) return -1;
  uint32_t tfd = ahci_rd32(pr, AHCI_PORT_TFD);
  if (tfd & 0x01u) return -1; /* ERR bit */
  return 0;
}

static int ahci_blk_read(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  struct ahci_port_ctx *p = (struct ahci_port_ctx *)ctx;
  if (!p || !p->active || !buf || count == 0) return -1;
  if (sector >= p->sectors || (uint64_t)count > p->sectors - sector) return -1;

  uint64_t fl = spinlock_acquire_irqsave(&p->lock);
  uint32_t max_secs = p->bounce_pages * 8u;
  uint8_t *dst = (uint8_t *)buf;
  uint32_t done = 0;
  int res = 0;
  while (done < count) {
    uint32_t n = count - done;
    if (n > max_secs) n = max_secs;
    if (ahci_exec_cmd(p, ATA_CMD_READ_DMA_EXT, sector + done, n, 0, n * 512u) != 0) {
      res = -1;
      break;
    }
    ahci_copy(dst + (size_t)done * 512u, p->bounce_va, (size_t)n * 512u);
    done += n;
  }
  spinlock_release_irqrestore(&p->lock, fl);
  return res;
}

static int ahci_blk_write(void *ctx, uint64_t sector, const void *buf, uint32_t count) {
  struct ahci_port_ctx *p = (struct ahci_port_ctx *)ctx;
  if (!p || !p->active || !buf || count == 0) return -1;
  if (sector >= p->sectors || (uint64_t)count > p->sectors - sector) return -1;

  uint64_t fl = spinlock_acquire_irqsave(&p->lock);
  uint32_t max_secs = p->bounce_pages * 8u;
  const uint8_t *src = (const uint8_t *)buf;
  uint32_t done = 0;
  int res = 0;
  while (done < count) {
    uint32_t n = count - done;
    if (n > max_secs) n = max_secs;
    ahci_copy(p->bounce_va, src + (size_t)done * 512u, (size_t)n * 512u);
    if (ahci_exec_cmd(p, ATA_CMD_WRITE_DMA_EXT, sector + done, n, 1, n * 512u) != 0) {
      res = -1;
      break;
    }
    done += n;
  }
  spinlock_release_irqrestore(&p->lock, fl);
  return res;
}

static const struct blkdev_ops g_ahci_ops = {
  ahci_blk_read,
  ahci_blk_write
};

static int ahci_probe_port(volatile uint8_t *abar, uint32_t port_num) {
  if (g_ahci_port_count >= AHCI_MAX_PORTS) return -1;
  volatile uint8_t *pr = abar + 0x100u + port_num * 0x80u;
  uint32_t ssts = ahci_rd32(pr, AHCI_PORT_SSTS);
  uint8_t det = (uint8_t)(ssts & 0x0Fu);
  uint8_t ipm = (uint8_t)((ssts >> 8) & 0x0Fu);
  if (det != 3u || ipm != 1u) return -1;

  uint32_t sig = ahci_rd32(pr, AHCI_PORT_SIG);
  if (sig != AHCI_SIG_ATA) return -1;

  if (ahci_stop_cmd(pr) != 0) return -1;

  uint64_t dma_pa = frame_alloc_zeroed();
  if (!dma_pa) return -1;

  uint32_t bpages = AHCI_BOUNCE_PAGES;
  uint64_t bounce_pa = frame_alloc_contig((int)bpages);
  if (!bounce_pa) {
    bpages = 1u;
    bounce_pa = frame_alloc_zeroed();
    if (!bounce_pa) {
      frame_free(dma_pa);
      return -1;
    }
  }

  struct ahci_port_ctx *p = &g_ahci_ports[g_ahci_port_count];
  ahci_zero(p, sizeof(*p));
  spinlock_init(&p->lock);
  p->active = 1;
  p->port_num = port_num;
  p->port_regs = pr;
  p->hba_regs = abar;
  p->dma_frame_pa = dma_pa;
  p->dma_frame_va = (uint8_t *)phys_to_virt(dma_pa);
  p->bounce_pa = bounce_pa;
  p->bounce_va = (uint8_t *)phys_to_virt(bounce_pa);
  p->bounce_pages = bpages;

  ahci_wr32(pr, AHCI_PORT_CLB, (uint32_t)(dma_pa & 0xFFFFFFFFu));
  ahci_wr32(pr, AHCI_PORT_CLBU, (uint32_t)(dma_pa >> 32));
  uint64_t fb_pa = dma_pa + 0x400u;
  ahci_wr32(pr, AHCI_PORT_FB, (uint32_t)(fb_pa & 0xFFFFFFFFu));
  ahci_wr32(pr, AHCI_PORT_FBU, (uint32_t)(fb_pa >> 32));
  ahci_wr32(pr, AHCI_PORT_SERR, 0xFFFFFFFFu);
  ahci_wr32(pr, AHCI_PORT_IS, 0xFFFFFFFFu);
  ahci_wr32(pr, AHCI_PORT_IE, 0u);

  if (ahci_start_cmd(pr) != 0) {
    p->active = 0;
    return -1;
  }

  if (ahci_exec_cmd(p, ATA_CMD_IDENTIFY, 0, 0, 0, 512u) != 0) {
    ahci_stop_cmd(pr);
    p->active = 0;
    return -1;
  }

  /* Parse ATA IDENTIFY payload (byte-wise LE 16-bit words) */
  const uint8_t *id = p->bounce_va;
  uint16_t w83 = (uint16_t)id[83 * 2] | ((uint16_t)id[83 * 2 + 1] << 8);
  uint64_t sectors = 0;
  if (w83 & (1u << 10)) {
    for (int i = 3; i >= 0; i--) {
      uint16_t w = (uint16_t)id[(100 + i) * 2] |
                   ((uint16_t)id[(100 + i) * 2 + 1] << 8);
      sectors = (sectors << 16) | w;
    }
  } else {
    uint16_t lo = (uint16_t)id[60 * 2] | ((uint16_t)id[60 * 2 + 1] << 8);
    uint16_t hi = (uint16_t)id[61 * 2] | ((uint16_t)id[61 * 2 + 1] << 8);
    sectors = (uint64_t)lo | ((uint64_t)hi << 16);
  }
  if (sectors == 0) {
    ahci_stop_cmd(pr);
    p->active = 0;
    return -1;
  }
  p->sectors = sectors;

  /* Model string at words 27..46 (byte-swapped within each 16-bit word) */
  for (int i = 0; i < 20; i++) {
    p->model[i * 2] = (char)id[(27 + i) * 2 + 1];
    p->model[i * 2 + 1] = (char)id[(27 + i) * 2];
  }
  p->model[40] = '\0';

  int id_reg = blkdev_register(BLKDEV_BUS_SATA, p->model, p->sectors,
                               BLKDEV_SECTOR_SIZE, 0, 0, &g_ahci_ops, p);
  if (id_reg < 0) {
    ahci_stop_cmd(pr);
    p->active = 0;
    return -1;
  }

  g_ahci_port_count++;
  uart_puts("[AHCI] port ");
  print_int((int)port_num);
  uart_puts(" -> /dev/disk");
  print_int(id_reg);
  uart_puts(" sectors=");
  uart_print_hex(p->sectors);
  uart_puts(" model=");
  uart_puts(blkdev_get(id_reg)->model);
  uart_puts("\n");
  return 0;
}

int ahci_init(void) {
  int found_ctrls = 0;
  for (uint32_t bus = 0; bus < 256 && found_ctrls < AHCI_MAX_CTRLS; bus++) {
    for (uint32_t slot = 0; slot < 32 && found_ctrls < AHCI_MAX_CTRLS; slot++) {
      uint32_t id0 = ahci_pci_read((uint8_t)bus, (uint8_t)slot, 0, 0);
      if ((id0 & 0xFFFFu) == 0xFFFFu) continue;
      uint32_t hdr = ahci_pci_read((uint8_t)bus, (uint8_t)slot, 0, 0x0Cu);
      uint8_t nfuncs = ((hdr >> 16) & 0x80u) ? 8u : 1u;

      for (uint8_t fn = 0; fn < nfuncs; fn++) {
        uint32_t id = ahci_pci_read((uint8_t)bus, (uint8_t)slot, fn, 0);
        if ((id & 0xFFFFu) == 0xFFFFu) continue;
        uint32_t cr = ahci_pci_read((uint8_t)bus, (uint8_t)slot, fn, 0x08u);
        uint8_t base_cls = (uint8_t)((cr >> 24) & 0xFFu);
        uint8_t sub_cls = (uint8_t)((cr >> 16) & 0xFFu);
        uint8_t prog_if = (uint8_t)((cr >> 8) & 0xFFu);
        if (base_cls != 0x01u || sub_cls != 0x06u || prog_if != 0x01u) continue;

        uint32_t bar5 = ahci_pci_read((uint8_t)bus, (uint8_t)slot, fn, 0x24u);
        if (bar5 == 0 || (bar5 & 1u) != 0) continue;
        uint64_t abar_phys = (uint64_t)(bar5 & 0xFFFFFFF0u);

        uint32_t cmd = ahci_pci_read((uint8_t)bus, (uint8_t)slot, fn, 0x04u);
        ahci_pci_write((uint8_t)bus, (uint8_t)slot, fn, 0x04u, cmd | 0x06u);

        volatile uint8_t *abar = (volatile uint8_t *)ioremap(abar_phys, 0x2000u);
        if (!abar) continue;

        /* Enable AHCI mode and mask controller-wide IRQ (polled) */
        uint32_t ghc = ahci_rd32(abar, AHCI_REG_GHC);
        ghc = (ghc | AHCI_GHC_AE) & ~AHCI_GHC_IE;
        ahci_wr32(abar, AHCI_REG_GHC, ghc);

        uint32_t pi = ahci_rd32(abar, AHCI_REG_PI);
        uart_puts("[AHCI] controller abar=");
        uart_print_hex(abar_phys);
        uart_puts(" pi=");
        uart_print_hex(pi);
        uart_puts("\n");

        for (uint32_t p = 0; p < 32; p++) {
          if (pi & (1u << p)) {
            (void)ahci_probe_port(abar, p);
          }
        }
        found_ctrls++;
      }
    }
  }
  return g_ahci_port_count;
}

#else
int ahci_init(void) { return 0; }
#endif
