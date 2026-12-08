/* GX (docs/graphics-accel.md): x64 kernel GPU path.
 *
 * Split out of virtio_gpu.c at the GX freeze so lane G2 owns this file
 * alone (ARM lives in virtio_gpu.c).
 *
 * G2 revision — two presentation paths behind virtio_gpu_flush_rects():
 *
 *  1. virtio-pci GPU (PRIMARY).  QEMU's virtio-gpu-pci / virtio-gpu-gl-pci
 *     are modern virtio 1.0 devices (PCI 1af4:1050).  QEMU has NO
 *     transitional/legacy virtio-gpu: on QEMU 10.2.1 even
 *     `disable-modern=on,disable-legacy=off` still reports 1050 with no
 *     I/O BAR, so there is no legacy I/O-port transport to model on
 *     virtio_net.c -- the modern transport below IS the virtio path the
 *     x64 launcher devices (G3) use.  It implements: PCI capability walk
 *     (common/notify/ISR), feature negotiation (VIRTIO_F_VERSION_1),
 *     split-queue setup, 2D resource create + attach-backing + set-scanout,
 *     then per-rect TRANSFER_TO_HOST_2D + RESOURCE_FLUSH.  Completion is a
 *     bounded poll of the used ring: x64 has no generic IRQ-registration
 *     hook (trap.c is frozen and special-cases only net/input; virtio_net
 *     TX and x64 virtio_blk poll the same way).  The device's INTx is
 *     disabled via the PCI command register and the ISR is read after each
 *     batch as ack hygiene.  The 64-bit modern BAR lives at
 *     0xC000000000 on q35 (above the kernel's 0-8GiB identity map), so it
 *     is remapped through the shared kernel PD cpu_pd7[] exactly like the
 *     NVMe path in virtio_blk.c.
 *
 *  2. Bochs VGA (BGA) fallback, used when no virtio GPU is present:
 *     the existing BGA bring-up, with virtio_gpu_flush_rects() copying
 *     row-wise per clamped rect only (BGA has no partial-transfer
 *     protocol; fewer bytes copied per damage rect is the win).
 *
 * virtio_gpu_init() probes virtio-pci first, then BGA, and names the
 * active path in one serial line ("VirtIO GPU: virtio-pci" / "VirtIO
 * GPU: BGA").
 */
#ifdef __x86_64__

/* WD lane: set to 1 to re-enable the flush-path probes used in the
 * x64 white-window investigation (serial " [WD] ..." lines).  Default
 * 0 keeps the shipped kernel quiet. */
#ifndef WD_X64_FLUSH_PROBE
#define WD_X64_FLUSH_PROBE 0
#endif

#include "virtio_gpu.h"
#include "virtio_gpu_blob.h" /* P6: blob/ctx-init/async fences */
#include "display_mode.h"
#include "lock.h"
#include "arch/cpu.h"
#include "kmem.h"
#include "errno.h"
#include "hbrdp.h"

/* R6: mode constants live in display_mode.h (single shared definition). */
#define GPU_SCREEN_W DISPLAY_WIDTH
#define GPU_SCREEN_H DISPLAY_HEIGHT

/* Present-path modes (exported to the unit tests via _active_mode()). */
#define VGPU_MODE_NONE   0
#define VGPU_MODE_VIRTIO 1
#define VGPU_MODE_BGA    2
#define VGPU_MODE_GOP    3

/* Damage batches are clamped by the syscall contract (0..32 rects). */
#define VGPU_RECT_MAX 32

/* Bring-up diagnostics: prints "G2DBG ..." lines when 1.  Final form: 0
 * (development logs with these prints are quoted in GX-REPORT-G2.md). */
#define G2_VPCI_DBG 0

static int gpu_mode = VGPU_MODE_NONE;
static spinlock_t gpu_lock;

static uint32_t framebuffer[GPU_SCREEN_W * GPU_SCREEN_H] __attribute__((aligned(2097152)));

uint32_t bga_framebuffer_phys = 0;

extern void uart_puts(const char* s);
extern void print_int(int val);
extern void uart_print_hex(uint64_t val);

/* Pure helpers shared with src/kernel/virtio_gpu_test.c (x64 region). */
int virtio_gpu_x64_is_gpu_dev(uint16_t vendor, uint16_t device);
int virtio_gpu_x64_clamp_rect(int32_t x, int32_t y, int32_t w, int32_t h,
                              int32_t* ox, int32_t* oy, int32_t* ow, int32_t* oh);
uint64_t virtio_gpu_x64_rect_offset(int32_t x, int32_t y);
int virtio_gpu_x64_active_mode(void);

/* ------------------------------------------------------------------ */
/* Bochs VGA (BGA) fallback                                            */
/* ------------------------------------------------------------------ */

static inline void outw(uint16_t port, uint16_t val) {
  __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

static inline void outl(uint16_t port, uint32_t val) {
  __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint32_t inl(uint16_t port) {
  uint32_t ret;
  __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
  return ret;
}

static inline void outb(uint16_t port, uint8_t val) {
  __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port) {
  uint8_t ret;
  __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
  return ret;
}

static inline uint16_t inw(uint16_t port) {
  uint16_t ret;
  __asm__ volatile("inw %1, %0" : "=a"(ret) : "Nd"(port));
  return ret;
}

static uint32_t pci_read_config(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
  uint32_t address = ((uint32_t)1 << 31) |
                     ((uint32_t)bus << 16) |
                     ((uint32_t)slot << 11) |
                     ((uint32_t)func << 8) |
                     (offset & 0xFC);
  outl(0x0CF8, address);
  return inl(0x0CFC);
}

static void pci_write_config(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
  uint32_t address = ((uint32_t)1 << 31) |
                     ((uint32_t)bus << 16) |
                     ((uint32_t)slot << 11) |
                     ((uint32_t)func << 8) |
                     (offset & 0xFC);
  outl(0x0CF8, address);
  outl(0x0CFC, val);
}

#define VBE_DISPI_IOPORT_INDEX 0x01CE
#define VBE_DISPI_IOPORT_DATA  0x01CF

#define VBE_DISPI_INDEX_ID          0
#define VBE_DISPI_INDEX_XRES        1
#define VBE_DISPI_INDEX_YRES        2
#define VBE_DISPI_INDEX_BPP         3
#define VBE_DISPI_INDEX_ENABLE      4

#define VBE_DISPI_DISABLED          0x00
#define VBE_DISPI_ENABLED           0x01
#define VBE_DISPI_LFB               0x40

static void bga_write(uint16_t index, uint16_t data) {
  outw(VBE_DISPI_IOPORT_INDEX, index);
  outw(VBE_DISPI_IOPORT_DATA, data);
}

static uint16_t bga_read(uint16_t index) {
  outw(VBE_DISPI_IOPORT_INDEX, index);
  return inw(VBE_DISPI_IOPORT_DATA);
}

/* M6/L72: THE 8x1 FRAMEBUFFER IS A MODE, NOT A WINDOW.
 *
 * A screendump that turns 8x1 mid-run is exactly what QEMU's
 * `vga_get_text_resolution()` computes when the VGA CRTC registers are all
 * zero: width = (cr[H_DISP]+1)*8 = 8 and height = cr[V_DISP_END]+1 = 1.  That
 * is the device's state after a VGA reset with no mode set since -- no guest
 * mode, no window, no Unity involvement.  So the first question is whether the
 * guest's own mode survived: read the Bochs dispi registers (the values QEMU's
 * `vga_get_resolution()` returns in VBE mode) and the two CRTC fields the text
 * fallback uses, and print one row only when any of them changes.  If the
 * dispi trio is still 1920/1080/32 and ENABLED, the guest never lost its mode
 * and the 8x1 is the HOST's dump surface; if it is disabled or zeroed, the
 * display is ours to restore, and we restore it (the framebuffer is the
 * kernel's: a reset must not leave the machine blind). */
void virtio_gpu_health_tick(void) {
  if (gpu_mode != VGPU_MODE_BGA)
    return;
  static uint16_t l_xres, l_yres, l_bpp, l_en, l_hd, l_vd;
  static int l_rows;
  /* CRTC 0x01 (H display end) and 0x12 (V display end) are what QEMU reads in
     text mode; 0x03C4/0x03D4 are the sequencer/CRTC index ports. */
  outb(0x03D4, 0x01);
  uint16_t hd = (uint16_t)inb(0x03D5);
  outb(0x03D4, 0x12);
  uint16_t vd = (uint16_t)inb(0x03D5);
  uint16_t xres = bga_read(VBE_DISPI_INDEX_XRES);
  uint16_t yres = bga_read(VBE_DISPI_INDEX_YRES);
  uint16_t bpp = bga_read(VBE_DISPI_INDEX_BPP);
  uint16_t en = bga_read(VBE_DISPI_INDEX_ENABLE);
  int lost = (xres != GPU_SCREEN_W || yres != GPU_SCREEN_H || bpp != 32 ||
              (en & VBE_DISPI_ENABLED) == 0);
  if (!lost && xres == l_xres && yres == l_yres && bpp == l_bpp && en == l_en &&
      hd == l_hd && vd == l_vd)
    return; /* unchanged and healthy: no row */
  l_xres = xres; l_yres = yres; l_bpp = bpp; l_en = en; l_hd = hd; l_vd = vd;
  if (l_rows < 40) {
    l_rows++;
    uart_puts("[BGA] xres=");
    print_int((int)xres);
    uart_puts(" yres=");
    print_int((int)yres);
    uart_puts(" bpp=");
    print_int((int)bpp);
    uart_puts(" en=0x");
    uart_print_hex((uint64_t)en);
    uart_puts(" hdisp=");
    print_int((int)hd);
    uart_puts(" vdisp=");
    print_int((int)vd);
    uart_puts(lost ? " -> mode LOST\n" : " -> mode ok\n");
  }
  if (lost) {
    /* Same sequence bga_setup uses; the resource/backing are unchanged, so a
       mode restore is all a reset needs.  Count it (a repeat is a row, not a
       repair loop). */
    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    bga_write(VBE_DISPI_INDEX_XRES, GPU_SCREEN_W);
    bga_write(VBE_DISPI_INDEX_YRES, GPU_SCREEN_H);
    bga_write(VBE_DISPI_INDEX_BPP, 32);
    bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB);
    virtio_gpu_flush();
    uart_puts("[BGA] mode restored\n");
  }
}

static volatile uint32_t *bga_lfb_wc = 0;

/* UEFI GOP / Multiboot1 linear framebuffer fallback state */
extern uint32_t mb_boot_magic, mb_boot_info;
static volatile uint8_t *gop_lfb_wc = 0;
static uint64_t gop_phys = 0;
static uint32_t gop_pitch = 0;
static uint32_t gop_w = 0;
static uint32_t gop_h = 0;

static uint32_t mbi_rd32(const volatile uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t mbi_rd64(const volatile uint8_t *p) {
  return (uint64_t)mbi_rd32(p) | ((uint64_t)mbi_rd32(p + 4) << 32);
}

static int gop_setup(void) {
  if (mb_boot_magic != 0x2BADB002u || mb_boot_info == 0)
    return -1;
  const volatile uint8_t *mbi = (const volatile uint8_t *)phys_to_virt(mb_boot_info);
  uint32_t flags = mbi_rd32(mbi);
  if (!(flags & (1u << 12)))
    return -1;
  uint64_t fb_addr = mbi_rd64(mbi + 88);
  uint32_t fb_pitch = mbi_rd32(mbi + 96);
  uint32_t fb_w = mbi_rd32(mbi + 100);
  uint32_t fb_h = mbi_rd32(mbi + 104);
  uint8_t fb_bpp = mbi[108];
  uint8_t fb_type = mbi[109];
  if (fb_addr == 0 || fb_w == 0 || fb_h == 0 || fb_pitch < fb_w * 4u)
    return -1;
  if (fb_bpp != 32u || fb_type != 1u)
    return -1;
  uint64_t map_sz = (uint64_t)fb_pitch * (uint64_t)fb_h;
  volatile uint8_t *wc = (volatile uint8_t *)ioremap_wc(fb_addr, map_sz);
  if (!wc)
    return -1;
  gop_phys = fb_addr;
  gop_pitch = fb_pitch;
  gop_w = fb_w;
  gop_h = fb_h;
  gop_lfb_wc = wc;
  return 0;
}

extern void vm_arch_tlb_poll(void);

/* 64-bit aligned row copy into the BGA linear framebuffer (WC BAR). */
static inline void bga_copy_row_u32(volatile uint32_t *d, const uint32_t *s,
                                    int32_t w) {
  if (w <= 0) return;
  if (((uintptr_t)d & 7u) != 0) {
    *d++ = *s++;
    w--;
  }
  uint64_t qwords = (uint64_t)(w >> 1);
  if (qwords > 0) {
    void *di = (void *)d;
    const void *si = (const void *)s;
    __asm__ volatile("rep movsq"
                     : "+D"(di), "+S"(si), "+c"(qwords)
                     :
                     : "memory");
    d = (volatile uint32_t *)di;
    s = (const uint32_t *)si;
  }
  if (w & 1) *d = *s;
}

static void gop_present_rect(int32_t x, int32_t y, int32_t w, int32_t h) {
  if (!gop_lfb_wc) return;
  int32_t max_w = (int32_t)(gop_w < GPU_SCREEN_W ? gop_w : GPU_SCREEN_W);
  int32_t max_h = (int32_t)(gop_h < GPU_SCREEN_H ? gop_h : GPU_SCREEN_H);
  int64_t x0 = x, y0 = y;
  int64_t x1 = (int64_t)x + (int64_t)w;
  int64_t y1 = (int64_t)y + (int64_t)h;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > max_w) x1 = max_w;
  if (y1 > max_h) y1 = max_h;
  if (x1 <= x0 || y1 <= y0) return;
  int32_t cw = (int32_t)(x1 - x0);
  int32_t ch = (int32_t)(y1 - y0);
  for (int32_t row = 0; row < ch; row++) {
    if ((row & 63) == 0 && row != 0) vm_arch_tlb_poll();
    const uint32_t *s = framebuffer + (uint64_t)(y0 + row) * GPU_SCREEN_W + (uint64_t)x0;
    volatile uint32_t *d =
        (volatile uint32_t *)(gop_lfb_wc + (uint64_t)(y0 + row) * gop_pitch) +
        (uint64_t)x0;
    bga_copy_row_u32(d, s, cw);
  }
  __asm__ volatile("sfence" ::: "memory");
}

/* Probe + program the Bochs VGA (PCI 1234:1111) at the shared desktop
 * mode (GPU_SCREEN_W x GPU_SCREEN_H x 32, display_mode.h) with LFB.
 * Returns 0 on success. */
static int bga_setup(void) {
  int found = 0;
  for (uint32_t bus = 0; bus < 256 && !found; bus++) {
    for (uint32_t slot = 0; slot < 32; slot++) {
      uint32_t id = pci_read_config(bus, slot, 0, 0);
      if ((id & 0xFFFF) == 0x1234 && ((id >> 16) & 0xFFFF) == 0x1111) {
        uint32_t bar0 = pci_read_config(bus, slot, 0, 0x10);
        bga_framebuffer_phys = bar0 & 0xFFFFFFF0;
        uint32_t cmd = pci_read_config(bus, slot, 0, 0x04);
        pci_write_config(bus, slot, 0, 0x04, cmd | 0x02);
        found = 1;
        break;
      }
    }
  }

  if (!found || bga_framebuffer_phys == 0) return -1;

  bga_lfb_wc = (volatile uint32_t *)ioremap_wc(
      (uint64_t)bga_framebuffer_phys,
      (uint64_t)GPU_SCREEN_W * (uint64_t)GPU_SCREEN_H * 4ULL);

  bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
  bga_write(VBE_DISPI_INDEX_XRES, GPU_SCREEN_W);
  bga_write(VBE_DISPI_INDEX_YRES, GPU_SCREEN_H);
  bga_write(VBE_DISPI_INDEX_BPP, 32);
  bga_write(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB);
  return 0;
}

/* Row-wise copy of one clamped rect into the BGA linear framebuffer. */
static void bga_present_rect(int32_t x, int32_t y, int32_t w, int32_t h) {
  volatile uint32_t* dst = bga_lfb_wc ? bga_lfb_wc : (volatile uint32_t*)phys_to_virt(bga_framebuffer_phys);
  for (int32_t row = 0; row < h; row++) {
    if ((row & 63) == 0 && row != 0) vm_arch_tlb_poll();
    const uint32_t* s = framebuffer + (uint64_t)(y + row) * GPU_SCREEN_W + (uint64_t)x;
    volatile uint32_t* d = dst + (uint64_t)(y + row) * GPU_SCREEN_W + (uint64_t)x;
    bga_copy_row_u32(d, s, w);
  }
  if (bga_lfb_wc)
    __asm__ volatile("sfence" ::: "memory");
}

/* ------------------------------------------------------------------ */
/* virtio-pci GPU (modern virtio 1.0 transport)                        */
/* ------------------------------------------------------------------ */

#define VIRTIO_PCI_VENDOR         0x1AF4
#define VIRTIO_PCI_DEV_GPU_MODERN 0x1050
#define VIRTIO_PCI_DEV_GPU_LEGACY 0x1010

#define VIRTIO_PCI_CAP_COMMON_CFG 1
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2
#define VIRTIO_PCI_CAP_ISR_CFG    3
/* P6 (docs/gpu-abi.md §10): struct virtio_pci_cap64, cfg_type 8.  QEMU's
 * virtio-gpu with hostmem= exposes the host-visible window this way, with
 * shmid VIRTIO_GPU_SHM_ID_HOST_VISIBLE (1). */
#define VIRTIO_PCI_CAP_SHARED_MEMORY_CFG 8

/* PCI command register (offset 0x04) bits used here. */
#define PCI_CMD_MEM_SPACE  0x0002u
#define PCI_CMD_BUS_MASTER 0x0004u
#define PCI_CMD_INTX_DIS   0x0400u

/* Common configuration field offsets (virtio 1.0 spec 4.1.4.3). */
#define VPCI_CC_DEV_FEAT_SEL     0x00u
#define VPCI_CC_DEV_FEAT         0x04u
#define VPCI_CC_DRV_FEAT_SEL     0x08u
#define VPCI_CC_DRV_FEAT         0x0Cu
#define VPCI_CC_DEVICE_STATUS    0x14u
#define VPCI_CC_QUEUE_SEL        0x16u
#define VPCI_CC_QUEUE_SIZE       0x18u
#define VPCI_CC_QUEUE_MSIX_VEC   0x1Au
#define VPCI_CC_QUEUE_ENABLE     0x1Cu
#define VPCI_CC_QUEUE_NOTIFY_OFF 0x1Eu
#define VPCI_CC_QUEUE_DESC       0x20u
#define VPCI_CC_QUEUE_DRIVER     0x28u
#define VPCI_CC_QUEUE_DEVICE     0x30u

#define VPCI_STATUS_ACK         1
#define VPCI_STATUS_DRIVER      2
#define VPCI_STATUS_DRIVER_OK   4
#define VPCI_STATUS_FEATURES_OK 8

#define VPCI_F_VERSION_1 0x1u /* feature bit 32 = high-word bit 0 */

#define VGPU_QUEUE_ID 0
/* P6: 128 (was 64).  Descriptors 0..2 carry the one synchronous command;
 * 3..66 carry the 32 async fence slots (two each, virtio_gpu_blob.h). */
#define VGPU_QDESC    128
#define VGPU_ASYNC_DESC0 3

/* Descriptor flags. */
#define VQ_DESC_F_NEXT  1
#define VQ_DESC_F_WRITE 2

/* Completion spin bound: each iteration is a pause; a healthy QEMU
 * completes a control command in well under this (measured at bring-up). */
#define VGPU_CMD_SPIN_LIMIT 400000000ull

struct vpci_desc {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;
  uint16_t next;
} __attribute__((packed));

struct vpci_used_elem {
  uint32_t id;
  uint32_t len;
} __attribute__((packed));

/* Split virtqueue: separate desc/avail/used buffers (allowed by the
 * modern transport; no single-page PFN constraint). */
static struct vpci_desc gpu_desc[VGPU_QDESC] __attribute__((aligned(16)));

static struct {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[VGPU_QDESC];
  uint16_t used_event;
} __attribute__((packed)) gpu_avail __attribute__((aligned(16)));

static struct {
  uint16_t flags;
  uint16_t idx;
  struct vpci_used_elem ring[VGPU_QDESC];
  uint16_t avail_event;
} __attribute__((packed)) gpu_used __attribute__((aligned(16)));

static volatile uint8_t* gpu_cc = 0;     /* common config */
static volatile uint8_t* gpu_notify = 0; /* notify base */
static volatile uint8_t* gpu_isr = 0;    /* isr status */
static uint32_t gpu_notify_mult = 4;
static uint16_t gpu_notify_off = 0;
static uint16_t gpu_qsize = 0;
static uint16_t gpu_avail_next = 0;
static uint16_t gpu_used_ack = 0;
static uint32_t gpu_timeouts = 0;
static int gpu_failed = 0;
static uint64_t gpu_mmio_win = 0; /* BAR phys base mapped at gpu_mmio_base */

/* DMA-stable request/response buffers for the control queue. */
static struct virtio_gpu_resource_create_2d gpu_req_create;
static struct virtio_gpu_resource_attach_backing gpu_req_attach;
static struct virtio_gpu_mem_entry gpu_req_mem;
static struct virtio_gpu_set_scanout gpu_req_scanout;
static struct virtio_gpu_transfer_to_host_2d gpu_req_transfer;
static struct virtio_gpu_resource_flush gpu_req_flush;
static struct virtio_gpu_ctrl_hdr gpu_resp;

/* M1: VIRTIO_GPU_F_VIRGL was offered by the device and is in our accepted
 * driver-feature set.  virtio_gpu_3d.c reads these (the 2D path never does). */
int virtio_gpu_x64_virgl_offered = 0;
int virtio_gpu_x64_virgl_negotiated = 0;
/* P6 (docs/gpu-abi.md §10): the device's low feature word as offered, and the
 * host-visible shared-memory window (shmid 1), 0 when absent.  Read by
 * virtio_gpu_3d.c only. */
uint32_t virtio_gpu_x64_feat_offered = 0;
uint64_t virtio_gpu_x64_shm_phys = 0;
uint64_t virtio_gpu_x64_shm_len = 0;
int virtio_gpu_x64_blob_negotiated = 0;
int virtio_gpu_x64_ctxinit_negotiated = 0;
int virtio_gpu_x64_irq_vector = -1;

/* P6: used-ring bookkeeping shared by the synchronous path, the async fence
 * slots and the interrupt handler (all under gpu_lock). */
static volatile int gpu_sync_done = 0;
static uint32_t gpu_sync_len = 0;
static int gpu_sync_orphan = 0; /* a timed-out sync command still in flight */
static void* gpu_async_resp[VGPU_ASYNC_SLOTS];
static int gpu_async_inflight = 0;

#if G2_VPCI_DBG
static int gpu_dbg_cmds = 0;
#endif

static inline uint32_t gpu_cc_r32(uint32_t off) { return *(volatile uint32_t*)(gpu_cc + off); }
static inline void gpu_cc_w32(uint32_t off, uint32_t v) { *(volatile uint32_t*)(gpu_cc + off) = v; }
static inline uint16_t gpu_cc_r16(uint32_t off) { return *(volatile uint16_t*)(gpu_cc + off); }
static inline void gpu_cc_w16(uint32_t off, uint16_t v) { *(volatile uint16_t*)(gpu_cc + off) = v; }
static inline uint8_t gpu_cc_r8(uint32_t off) { return *(volatile uint8_t*)(gpu_cc + off); }
static inline void gpu_cc_w8(uint32_t off, uint8_t v) { *(volatile uint8_t*)(gpu_cc + off) = v; }

static inline void gpu_cc_w64(uint32_t off, uint64_t v) {
  gpu_cc_w32(off, (uint32_t)v);
  gpu_cc_w32(off + 4, (uint32_t)(v >> 32));
}

/* --- MMIO window -----------------------------------------------------
 * The q35 modern virtio BARs are 64-bit windows far above RAM (observed:
 * BAR4 at 0xC000000000).  P1 (S4): mapped through the kernel's ioremap
 * area (PML4[257], uncached, shared by every root).  It used to re-point the
 * identity PD7[496..497] at VA 0x1FE000000, which hid the RAM at that
 * physical address and needed the identity map in every root. */
static volatile uint8_t *gpu_mmio_base;

static int gpu_map_bar(uint64_t bar_phys, uint64_t size) {
  uint64_t end = bar_phys + size;
  if (end <= bar_phys) return -1;
  volatile void *va = ioremap(bar_phys, size);
  if (!va) return -1;
  gpu_mmio_base = (volatile uint8_t *)va;
  gpu_mmio_win = bar_phys;
  return 0;
}

static inline volatile uint8_t* gpu_mmio_va(uint64_t phys) {
  return gpu_mmio_base + (phys - gpu_mmio_win);
}

/* --- PCI capability walk --------------------------------------------- */

struct vpci_cap {
  uint8_t kind; /* cfg_type */
  uint8_t bar;
  uint8_t id;   /* shared-memory cap: shmid (P6) */
  uint32_t offset;
  uint32_t length;
  uint32_t mult; /* notify-offset multiplier (notify cap only) */
  uint32_t offset_hi; /* struct virtio_pci_cap64 (shared-memory cap only) */
  uint32_t length_hi;
};

static int vpci_collect_caps(uint8_t bus, uint8_t slot, struct vpci_cap* caps, int max_caps) {
  uint32_t st = pci_read_config(bus, slot, 0, 0x04) >> 16;
  if (!(st & (1u << 4))) return 0; /* no capability list */

  uint8_t ptr = pci_read_config(bus, slot, 0, 0x34) & 0xFC;
  int n = 0, guard = 0;
  while (ptr && guard++ < 64 && n < max_caps) {
    uint32_t d0 = pci_read_config(bus, slot, 0, ptr);
    if ((d0 & 0xFF) == 0x09) { /* vendor-specific: virtio structure */
      uint32_t d1 = pci_read_config(bus, slot, 0, ptr + 4);
      caps[n].kind = (d0 >> 24) & 0xFF;
      caps[n].bar = d1 & 0xFF;
      caps[n].id = (d1 >> 8) & 0xFF;
      caps[n].offset = pci_read_config(bus, slot, 0, ptr + 8);
      caps[n].length = pci_read_config(bus, slot, 0, ptr + 12);
      caps[n].mult = 0;
      caps[n].offset_hi = 0;
      caps[n].length_hi = 0;
      if (caps[n].kind == VIRTIO_PCI_CAP_NOTIFY_CFG)
        caps[n].mult = pci_read_config(bus, slot, 0, ptr + 16);
      if (caps[n].kind == VIRTIO_PCI_CAP_SHARED_MEMORY_CFG) {
        caps[n].offset_hi = pci_read_config(bus, slot, 0, ptr + 16);
        caps[n].length_hi = pci_read_config(bus, slot, 0, ptr + 20);
      }
      n++;
    }
    ptr = (d0 >> 8) & 0xFC;
  }
  return n;
}

static uint64_t vpci_bar_phys(uint8_t bus, uint8_t slot, uint8_t bar) {
  if (bar > 5) return 0;
  uint32_t lo = pci_read_config(bus, slot, 0, 0x10 + bar * 4);
  uint64_t base = lo & 0xFFFFFFF0u;
  if ((lo & 0x6) == 0x4 && bar < 5) { /* 64-bit BAR */
    uint32_t hi = pci_read_config(bus, slot, 0, 0x10 + (bar + 1) * 4);
    base |= ((uint64_t)hi) << 32;
  }
  return base;
}

/* --- control queue command submission -------------------------------- */

/* P6 (docs/gpu-abi.md §10.5): consume every used-ring entry the device has
 * published.  Head 0 is the synchronous command; heads 3+2k are async fence
 * slot k, whose completion is the host's fence retirement.  Caller holds
 * gpu_lock. */
static void vgpu_drain_locked(void) {
  if (gpu_qsize == 0) return;
  uint16_t idx = *(volatile uint16_t*)&gpu_used.idx;
  while (gpu_used_ack != idx) {
    arch_memory_barrier();
    uint32_t id = gpu_used.ring[gpu_used_ack % gpu_qsize].id;
    uint32_t len = gpu_used.ring[gpu_used_ack % gpu_qsize].len;
    gpu_used_ack++;
    if (id == 0) {
      if (gpu_sync_orphan) {
        gpu_sync_orphan = 0;
      } else {
        gpu_sync_len = len;
        gpu_sync_done = 1;
      }
    } else if (id >= VGPU_ASYNC_DESC0 && ((id - VGPU_ASYNC_DESC0) & 1u) == 0 &&
               (id - VGPU_ASYNC_DESC0) / 2 < VGPU_ASYNC_SLOTS) {
      int slot = (int)((id - VGPU_ASYNC_DESC0) / 2);
      uint32_t rt = gpu_async_resp[slot] ? *(volatile uint32_t*)gpu_async_resp[slot] : 0;
      gpu_async_resp[slot] = 0;
      if (gpu_async_inflight > 0) gpu_async_inflight--;
      virtio_gpu_3d_async_done(slot, rt);
    }
    idx = *(volatile uint16_t*)&gpu_used.idx;
  }
  /* No async command in flight: ask the device not to interrupt for the
   * synchronous ones (which are polled).  Cleared again by post_async. */
  if (gpu_async_inflight == 0 && virtio_gpu_x64_irq_vector >= 0) gpu_avail.flags = 1;
}

void virtio_gpu_x64_drain(void) { vgpu_drain_locked(); }

/* P6: notify the control queue with nothing new in it.  QEMU's virgl device
 * retires fences when it handles a queue notification (and otherwise only
 * from a 10 ms poll timer), so a waiter that kicks sees a finished GPU fence
 * without waiting for the timer.  Caller holds gpu_lock. */
void virtio_gpu_x64_kick(void) {
  if (gpu_failed || gpu_qsize == 0 || !gpu_notify) return;
  arch_memory_barrier();
  *(volatile uint16_t*)(gpu_notify + (uint64_t)gpu_notify_off * gpu_notify_mult) =
      (uint16_t)VGPU_QUEUE_ID;
}

/* P6: queue one fenced command on slot `slot` without waiting.  The request
 * and response buffers belong to the slot until virtio_gpu_3d_async_done().
 * Caller holds gpu_lock. */
int virtio_gpu_x64_post_async(int slot, const void* req, uint32_t req_len, void* resp,
                              uint32_t resp_len) {
  if (gpu_failed || gpu_qsize == 0 || !gpu_cc) return -1;
  if (slot < 0 || slot >= VGPU_ASYNC_SLOTS || !req || !resp || req_len == 0 ||
      resp_len < sizeof(struct virtio_gpu_ctrl_hdr))
    return -1;
  uint16_t h = (uint16_t)(VGPU_ASYNC_DESC0 + 2 * slot);
  if ((uint32_t)h + 1 >= gpu_qsize) return -1;
  gpu_desc[h].addr = virt_to_phys(req);
  gpu_desc[h].len = req_len;
  gpu_desc[h].flags = VQ_DESC_F_NEXT;
  gpu_desc[h].next = (uint16_t)(h + 1);
  gpu_desc[h + 1].addr = virt_to_phys(resp);
  gpu_desc[h + 1].len = resp_len;
  gpu_desc[h + 1].flags = VQ_DESC_F_WRITE;
  gpu_desc[h + 1].next = 0;
  *(volatile uint32_t*)resp = 0;
  gpu_async_resp[slot] = resp;
  gpu_async_inflight++;
  gpu_avail.flags = 0; /* completions must interrupt now */
  gpu_avail.ring[gpu_avail_next % gpu_qsize] = h;
  arch_memory_barrier();
  gpu_avail.idx = (uint16_t)(gpu_avail_next + 1);
  gpu_avail_next++;
  arch_memory_barrier();
  *(volatile uint16_t*)(gpu_notify + (uint64_t)gpu_notify_off * gpu_notify_mult) =
      (uint16_t)VGPU_QUEUE_ID;
  return 0;
}


/* M1: generic transaction with a caller-supplied response buffer.  The 3D
 * commands need two things the 2D helper never did:
 *   - a response larger than the 24-byte header (GET_CAPSET's capset blob),
 *   - the used-ring length + the device's response type, so a rejected 3D
 *     command can be reported verbatim instead of a bare "failed".
 * `data` is an optional second readable descriptor (attach-backing entry
 * list, command stream); when NULL the chain is req -> resp. */
int virtio_gpu_x64_transact_ex(const void* req, uint32_t req_len,
                               const void* data, uint32_t data_len,
                               void* resp, uint32_t resp_cap,
                               uint32_t* resp_len, uint32_t* resp_type) {
  if (gpu_failed || gpu_qsize == 0 || !gpu_cc) return -1;
  if (!req || req_len == 0 || !resp || resp_cap < sizeof(struct virtio_gpu_ctrl_hdr))
    return -1;
  if (data_len && !data) return -1;
  if (!data) data_len = 0;

  gpu_desc[0].addr = virt_to_phys(req);
  gpu_desc[0].len = req_len;
  gpu_desc[0].flags = VQ_DESC_F_NEXT;
  gpu_desc[0].next = 1;

  uint16_t last = 1;
  if (data_len) {
    gpu_desc[1].addr = virt_to_phys(data);
    gpu_desc[1].len = data_len;
    gpu_desc[1].flags = VQ_DESC_F_NEXT;
    gpu_desc[1].next = 2;
    last = 2;
  }

  gpu_desc[last].addr = virt_to_phys(resp);
  gpu_desc[last].len = resp_cap;
  gpu_desc[last].flags = VQ_DESC_F_WRITE;
  gpu_desc[last].next = 0;
  *(volatile uint32_t*)resp = 0; /* resp.type, cleared before the kick */

  gpu_sync_done = 0;
  gpu_avail.ring[gpu_avail_next % gpu_qsize] = 0; /* head descriptor */
  arch_memory_barrier();
  gpu_avail.idx = (uint16_t)(gpu_avail_next + 1);
  gpu_avail_next++;
  arch_memory_barrier();

  *(volatile uint16_t*)(gpu_notify + (uint64_t)gpu_notify_off * gpu_notify_mult) =
      (uint16_t)VGPU_QUEUE_ID;
  arch_memory_barrier();

  /* P6: the used ring may also carry async fence completions (heads >= 3),
   * in any order relative to this command; drain them all and stop at ours
   * (head 0). */
  uint64_t spins = 0;
  for (;;) {
    vgpu_drain_locked();
    if (gpu_sync_done) break;
    __asm__ volatile("pause");
    if (++spins >= VGPU_CMD_SPIN_LIMIT) {
      /* Device wedged: the late completion of this command is absorbed by
       * the drain (gpu_sync_orphan), and repeated timeouts stop the driver
       * from trusting the device. */
      gpu_timeouts++;
      gpu_sync_orphan = 1;
#if G2_VPCI_DBG
      uart_puts("G2DBG cmd TIMEOUT used.idx=");
      uart_print_hex(*(volatile uint16_t*)&gpu_used.idx);
      uart_puts(" avail_next=");
      print_int((int)gpu_avail_next);
      uart_puts("\n");
#endif
      if (gpu_timeouts >= 4) gpu_failed = 1;
      return -1;
    }
  }
  uint32_t used_len = gpu_sync_len;
  arch_memory_barrier();

  uint32_t rtype = *(volatile uint32_t*)resp;
  if (resp_len) *resp_len = used_len;
  if (resp_type) *resp_type = rtype;

#if G2_VPCI_DBG
  if (gpu_dbg_cmds < 12) {
    uart_puts("G2DBG cmd ok spins=");
    print_int((int)(spins > 500000000ull ? 500000000 : (int)spins));
    uart_puts(" rt=");
    uart_print_hex(rtype);
    uart_puts(" req=");
    uart_print_hex(*(volatile uint32_t*)req);
    uart_puts("\n");
  }
  gpu_dbg_cmds++;
#endif

  if (rtype >= 0x1200) return -1; /* RESP_ERR_* */
  return 0;
}

static int gpu_transact(const void* req, uint32_t req_len, const void* data, uint32_t data_len) {
  return virtio_gpu_x64_transact_ex(req, req_len, data, data_len, &gpu_resp,
                                    sizeof(gpu_resp), 0, 0);
}

/* M1: the 3D layer shares this lock with the 2D present path, so a submit
 * can never interleave with a scanout transfer on the one control queue. */
uint64_t virtio_gpu_x64_lock(void) { return spinlock_acquire_irqsave(&gpu_lock); }
void virtio_gpu_x64_unlock(uint64_t flags) { spinlock_release_irqrestore(&gpu_lock, flags); }

/* Read the ISR (clearing any pending interrupt state).  INTx is disabled
 * in the PCI command register; this is ack hygiene only. */
static void gpu_isr_ack(void) {
  if (gpu_isr) (void)*(volatile uint8_t*)gpu_isr;
}

/* --- bring-up --------------------------------------------------------- */

static int vgpu_resource_setup(void) {
  gpu_req_create.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
  gpu_req_create.hdr.flags = 0;
  gpu_req_create.hdr.fence_id = 0;
  gpu_req_create.hdr.ctx_id = 0;
  gpu_req_create.hdr.padding = 0;
  gpu_req_create.resource_id = 1;
  gpu_req_create.format = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
  gpu_req_create.width = GPU_SCREEN_W;
  gpu_req_create.height = GPU_SCREEN_H;
  int r = gpu_transact(&gpu_req_create, sizeof(gpu_req_create), 0, 0);
#if G2_VPCI_DBG
  uart_puts("G2DBG create rc=");
  print_int(r);
  uart_puts("\n");
#endif
  if (r != 0) return -1;

  gpu_req_mem.addr = kimg_pa(framebuffer);
  gpu_req_mem.length = sizeof(framebuffer);
  gpu_req_mem.padding = 0;
  gpu_req_attach.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
  gpu_req_attach.hdr.flags = 0;
  gpu_req_attach.hdr.fence_id = 0;
  gpu_req_attach.hdr.ctx_id = 0;
  gpu_req_attach.hdr.padding = 0;
  gpu_req_attach.resource_id = 1;
  gpu_req_attach.nr_entries = 1;
  r = gpu_transact(&gpu_req_attach, sizeof(gpu_req_attach), &gpu_req_mem,
                   sizeof(gpu_req_mem));
#if G2_VPCI_DBG
  uart_puts("G2DBG attach rc=");
  print_int(r);
  uart_puts("\n");
#endif
  if (r != 0) return -1;

  gpu_req_scanout.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
  gpu_req_scanout.hdr.flags = 0;
  gpu_req_scanout.hdr.fence_id = 0;
  gpu_req_scanout.hdr.ctx_id = 0;
  gpu_req_scanout.hdr.padding = 0;
  gpu_req_scanout.r.x = 0;
  gpu_req_scanout.r.y = 0;
  gpu_req_scanout.r.width = GPU_SCREEN_W;
  gpu_req_scanout.r.height = GPU_SCREEN_H;
  gpu_req_scanout.scanout_id = 0;
  gpu_req_scanout.resource_id = 1;
  r = gpu_transact(&gpu_req_scanout, sizeof(gpu_req_scanout), 0, 0);
#if G2_VPCI_DBG
  uart_puts("G2DBG scanout rc=");
  print_int(r);
  uart_puts("\n");
#endif
  return r;
}

static int vgpu_bringup(uint32_t bus, uint32_t slot) {
  /* Memory space + bus master; INTx disabled (completion is polled). */
  uint32_t cmd = pci_read_config(bus, slot, 0, 0x04);
  pci_write_config(bus, slot, 0, 0x04,
                   cmd | PCI_CMD_MEM_SPACE | PCI_CMD_BUS_MASTER | PCI_CMD_INTX_DIS);

  struct vpci_cap caps[12];
  int ncaps = vpci_collect_caps(bus, slot, caps, 12);
  if (ncaps <= 0) return -1;

  struct vpci_cap* cc = 0; /* common */
  struct vpci_cap* nc = 0; /* notify */
  struct vpci_cap* ic = 0; /* isr */
  for (int i = 0; i < ncaps; i++) {
    if (caps[i].kind == VIRTIO_PCI_CAP_COMMON_CFG) cc = &caps[i];
    else if (caps[i].kind == VIRTIO_PCI_CAP_NOTIFY_CFG) nc = &caps[i];
    else if (caps[i].kind == VIRTIO_PCI_CAP_ISR_CFG) ic = &caps[i];
    else if (caps[i].kind == VIRTIO_PCI_CAP_SHARED_MEMORY_CFG && caps[i].id == 1) {
      /* P6: host-visible window = BAR base + 64-bit offset, 64-bit length. */
      uint64_t sbar = vpci_bar_phys(bus, slot, caps[i].bar);
      uint64_t soff = ((uint64_t)caps[i].offset_hi << 32) | caps[i].offset;
      uint64_t slen = ((uint64_t)caps[i].length_hi << 32) | caps[i].length;
      if (sbar >= 0x100000 && slen) {
        virtio_gpu_x64_shm_phys = sbar + soff;
        virtio_gpu_x64_shm_len = slen;
      }
      uart_puts("[VIRGL3D] shm id=1 bar=");
      print_int((int)caps[i].bar);
      uart_puts(" base=");
      uart_print_hex(virtio_gpu_x64_shm_phys);
      uart_puts(" len=");
      uart_print_hex(slen);
      uart_puts("\n");
    }
  }
  if (!cc || !nc || !ic) return -1;
  if (cc->bar != nc->bar || cc->bar != ic->bar) return -1;

  uint64_t bar = vpci_bar_phys(bus, slot, cc->bar);
  if (bar < 0x100000 || (bar & 0xFFFFFFFFull) == 0xFFFFFFF0ull) return -1;

  uint64_t span = cc->offset + cc->length;
  if (nc->offset + nc->length > span) span = nc->offset + nc->length;
  if (ic->offset + ic->length > span) span = ic->offset + ic->length;
  if (gpu_map_bar(bar, span) != 0) return -1;

  gpu_cc = gpu_mmio_va(bar + cc->offset);
  gpu_notify = gpu_mmio_va(bar + nc->offset);
  gpu_isr = gpu_mmio_va(bar + ic->offset);
  gpu_notify_mult = nc->mult ? nc->mult : 4;

#if G2_VPCI_DBG
  uart_puts("G2DBG vpci bar=");
  uart_print_hex(bar);
  uart_puts(" cc=");
  uart_print_hex(cc->offset);
  uart_puts(" nc=");
  uart_print_hex(nc->offset);
  uart_puts(" len=");
  uart_print_hex(nc->length);
  uart_puts(" mult=");
  print_int((int)nc->mult);
  uart_puts("\n");
#endif

  /* Reset, then ACK|DRIVER. */
  gpu_cc_w8(VPCI_CC_DEVICE_STATUS, 0);
  int guard = 0;
  while (gpu_cc_r8(VPCI_CC_DEVICE_STATUS) != 0) {
    arch_memory_barrier();
    if (++guard > 1000000) return -1;
  }
  gpu_cc_w8(VPCI_CC_DEVICE_STATUS, VPCI_STATUS_ACK);
  gpu_cc_w8(VPCI_CC_DEVICE_STATUS, VPCI_STATUS_ACK | VPCI_STATUS_DRIVER);

  /* Feature negotiation: VIRTIO_F_VERSION_1 always; VIRTIO_GPU_F_VIRGL only
   * when the device offers it (the GL device does, plain virtio-gpu-pci does
   * not -- docs/rimworld-virgl-plan.md P2).  VIRTIO_GPU_F_CONTEXT_INIT is
   * deliberately left un-negotiated in M1: the legacy CTX_CREATE layout and
   * capset 1 (VIRGL) are all M1 needs, and declining it keeps the context
   * command shape independent of the capset version. */
  gpu_cc_w32(VPCI_CC_DEV_FEAT_SEL, 0);
  uint32_t feat_lo = gpu_cc_r32(VPCI_CC_DEV_FEAT);
  gpu_cc_w32(VPCI_CC_DEV_FEAT_SEL, 1);
  uint32_t feat_hi = gpu_cc_r32(VPCI_CC_DEV_FEAT);
#if G2_VPCI_DBG
  uart_puts("G2DBG feat hi=");
  uart_print_hex(feat_hi);
  uart_puts(" lo=");
  uart_print_hex(feat_lo);
  uart_puts("\n");
#endif
  if (!(feat_hi & VPCI_F_VERSION_1)) return -1;
  virtio_gpu_x64_feat_offered = feat_lo;
  if (feat_lo & (1u << VIRTIO_GPU_F_VIRGL)) {
    /* P6: what the device offers, so a host recipe can be checked from the
     * guest's serial log (blob/context_init need blob=true / venus=true). */
    uart_puts("[VIRGL3D] feat offered lo=");
    uart_print_hex(feat_lo);
    uart_puts(" virgl=1 edid=");
    print_int((int)((feat_lo >> VIRTIO_GPU_F_EDID) & 1));
    uart_puts(" uuid=");
    print_int((int)((feat_lo >> 2) & 1));
    uart_puts(" blob=");
    print_int((int)((feat_lo >> 3) & 1));
    uart_puts(" ctx_init=");
    print_int((int)((feat_lo >> VIRTIO_GPU_F_CONTEXT_INIT) & 1));
    uart_puts("\n");
  }

  virtio_gpu_x64_virgl_offered =
      (feat_lo & (1u << VIRTIO_GPU_F_VIRGL)) ? 1 : 0;
  uint32_t drv_lo = 0;
  if (virtio_gpu_x64_virgl_offered) drv_lo |= (1u << VIRTIO_GPU_F_VIRGL);
  /* P6 (docs/gpu-abi.md §10.1): blob resources and context-init, only next
   * to VIRGL and only as a pair (Venus needs both; neither changes an M1
   * command's encoding). */
  int want_m2 = virtio_gpu_x64_virgl_offered &&
                (feat_lo & (1u << VIRTIO_GPU_F_RESOURCE_BLOB)) &&
                (feat_lo & (1u << VIRTIO_GPU_F_CONTEXT_INIT));
  if (want_m2)
    drv_lo |= (1u << VIRTIO_GPU_F_RESOURCE_BLOB) | (1u << VIRTIO_GPU_F_CONTEXT_INIT);

  gpu_cc_w32(VPCI_CC_DRV_FEAT_SEL, 0);
  gpu_cc_w32(VPCI_CC_DRV_FEAT, drv_lo);
  gpu_cc_w32(VPCI_CC_DRV_FEAT_SEL, 1);
  gpu_cc_w32(VPCI_CC_DRV_FEAT, VPCI_F_VERSION_1);

  gpu_cc_w8(VPCI_CC_DEVICE_STATUS,
            VPCI_STATUS_ACK | VPCI_STATUS_DRIVER | VPCI_STATUS_FEATURES_OK);
  arch_memory_barrier();
  if (!(gpu_cc_r8(VPCI_CC_DEVICE_STATUS) & VPCI_STATUS_FEATURES_OK)) return -1;
  virtio_gpu_x64_virgl_negotiated = virtio_gpu_x64_virgl_offered;
  virtio_gpu_x64_blob_negotiated = want_m2;
  virtio_gpu_x64_ctxinit_negotiated = want_m2;

  /* Control queue (0): size, addresses, enable. */
  gpu_cc_w16(VPCI_CC_QUEUE_SEL, VGPU_QUEUE_ID);
  uint16_t maxsz = gpu_cc_r16(VPCI_CC_QUEUE_SIZE);
  if (maxsz == 0) return -1;
  uint16_t qsz = (maxsz < VGPU_QDESC) ? maxsz : VGPU_QDESC;
  gpu_cc_w16(VPCI_CC_QUEUE_SIZE, qsz);
  gpu_cc_w16(VPCI_CC_QUEUE_MSIX_VEC, 0xFFFF); /* no MSI-X vector */
  gpu_qsize = qsz;
  gpu_cc_w64(VPCI_CC_QUEUE_DESC, kimg_pa(gpu_desc));
  gpu_cc_w64(VPCI_CC_QUEUE_DRIVER, kimg_pa(&gpu_avail));
  gpu_cc_w64(VPCI_CC_QUEUE_DEVICE, kimg_pa(&gpu_used));
  gpu_cc_w16(VPCI_CC_QUEUE_ENABLE, 1);
  gpu_notify_off = gpu_cc_r16(VPCI_CC_QUEUE_NOTIFY_OFF);

#if G2_VPCI_DBG
  uart_puts("G2DBG q max=");
  print_int((int)maxsz);
  uart_puts(" use=");
  print_int((int)qsz);
  uart_puts(" noff=");
  print_int((int)gpu_notify_off);
  uart_puts("\n");
#endif

  gpu_cc_w8(VPCI_CC_DEVICE_STATUS, VPCI_STATUS_ACK | VPCI_STATUS_DRIVER |
                                       VPCI_STATUS_FEATURES_OK | VPCI_STATUS_DRIVER_OK);

  /* 2D resource + scanout (the desktop's one hard dependency). */
  if (vgpu_resource_setup() != 0) return -1;

  /* M1: capset discovery.  Any 3D failure here is contained: the 2D path
   * above already owns the scanout, so the desktop boots either way. */
  if (virtio_gpu_x64_virgl_negotiated) virtio_gpu_3d_init();

  /* P6 (docs/gpu-abi.md §10.5): async fences are retired by the device's
   * INTx.  Only a blob-capable (Venus) device gets it; every other device
   * keeps INTx disabled and stays polled exactly as before. */
  if (virtio_gpu_x64_blob_negotiated && virtio_gpu_3d_available()) {
    uint32_t il = pci_read_config(bus, slot, 0, 0x3C) & 0xFF;
    if (il >= 1 && il <= 15 && il != 2) {
      extern void gic_enable_interrupt(uint32_t intid);
      virtio_gpu_x64_irq_vector = 32 + (int)il;
      uint32_t c2 = pci_read_config(bus, slot, 0, 0x04);
      pci_write_config(bus, slot, 0, 0x04, c2 & ~PCI_CMD_INTX_DIS);
      gpu_isr_ack();
      gic_enable_interrupt((uint32_t)virtio_gpu_x64_irq_vector);
    }
    uart_puts("[VIRGL3D] irq line=");
    print_int((int)il);
    uart_puts(" vector=");
    print_int(virtio_gpu_x64_irq_vector);
    uart_puts(virtio_gpu_x64_irq_vector >= 0 ? " (fences retired by INTx)\n"
                                             : " (no usable INTx line: polled)\n");
  }
  return 0;
}

/* P6: the device interrupt.  Read ISR first (deasserts INTx; a completion
 * published after the drain raises it again), then retire what the used ring
 * holds, then wake the fence sleepers outside the lock. */
int virtio_gpu_x64_drain_from_irq = 0; /* P6: fence statistics only */

/* P6: called once, from process context after boot (the first CTX_CREATE2).
 * Two things bring-up cannot do: (1) the PIC is (re)initialised by gic_init()
 * AFTER virtio_gpu_init(), which masks every line again, so the unmask done at
 * bring-up is lost unless another device on the same line re-enables it; (2)
 * a PCI INTx line is level-triggered and on q35 the GPU shares it with the
 * legacy virtio-net, so the PIC must be in level mode for it (ELCR), or an
 * edge is lost whenever the net holds the line.  Logs the ELCR before/after. */
void virtio_gpu_x64_irq_late_enable(void) {
  static int done;
  if (done || virtio_gpu_x64_irq_vector < 0) return;
  done = 1;
  int irq = virtio_gpu_x64_irq_vector - 32;
  uint16_t port = irq < 8 ? 0x4D0 : 0x4D1;
  uint8_t bit = (uint8_t)(1u << (irq & 7));
  uint8_t before = inb(port);
  if (!(before & bit)) outb(port, (uint8_t)(before | bit));
  uint8_t after = inb(port);
  extern void gic_enable_interrupt(uint32_t intid);
  gic_enable_interrupt((uint32_t)virtio_gpu_x64_irq_vector);
  uint8_t mask = irq < 8 ? inb(0x21) : inb(0xA1);
  uart_puts("[VIRGL3D] irq late-enable line=");
  print_int(irq);
  uart_puts(" elcr_before=");
  uart_print_hex(before);
  uart_puts(" elcr_after=");
  uart_print_hex(after);
  uart_puts(" pic_mask=");
  uart_print_hex(mask);
  uart_puts("\n");
}

void virtio_gpu_x64_handle_irq(void) {
  gpu_isr_ack();
  uint64_t fl = spinlock_acquire_irqsave(&gpu_lock);
  virtio_gpu_x64_drain_from_irq = 1;
  vgpu_drain_locked();
  virtio_gpu_x64_drain_from_irq = 0;
  spinlock_release_irqrestore(&gpu_lock, fl);
  virtio_gpu_3d_fence_wake();
}

/* Probe the PCI bus for a modern virtio GPU and bring it up. */
static int vgpu_probe_and_bringup(void) {
  for (uint32_t bus = 0; bus < 256; bus++) {
    for (uint32_t slot = 0; slot < 32; slot++) {
      uint32_t id = pci_read_config(bus, slot, 0, 0);
      if (id == 0xFFFFFFFF) continue;
      uint16_t vendor = id & 0xFFFF;
      uint16_t device = (id >> 16) & 0xFFFF;
      if (!virtio_gpu_x64_is_gpu_dev(vendor, device)) continue;
      if (device != VIRTIO_PCI_DEV_GPU_MODERN) {
#if G2_VPCI_DBG
        uart_puts("G2DBG legacy 1010 seen; no modern caps\n");
#endif
        continue; /* legacy I/O transport not implementable in QEMU */
      }
      if (vgpu_bringup(bus, slot) == 0) return 0;
    }
  }
  return -1;
}

/* --- per-rect present ------------------------------------------------- */

static int vgpu_rect_present(int32_t x, int32_t y, int32_t w, int32_t h) {
  gpu_req_transfer.hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
  gpu_req_transfer.hdr.flags = 0;
  gpu_req_transfer.hdr.fence_id = 0;
  gpu_req_transfer.hdr.ctx_id = 0;
  gpu_req_transfer.hdr.padding = 0;
  gpu_req_transfer.r.x = (uint32_t)x;
  gpu_req_transfer.r.y = (uint32_t)y;
  gpu_req_transfer.r.width = (uint32_t)w;
  gpu_req_transfer.r.height = (uint32_t)h;
  gpu_req_transfer.offset = virtio_gpu_x64_rect_offset(x, y);
  gpu_req_transfer.resource_id = 1;
  gpu_req_transfer.padding = 0;
  if (gpu_transact(&gpu_req_transfer, sizeof(gpu_req_transfer), 0, 0) != 0) return -1;

  gpu_req_flush.hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
  gpu_req_flush.hdr.flags = 0;
  gpu_req_flush.hdr.fence_id = 0;
  gpu_req_flush.hdr.ctx_id = 0;
  gpu_req_flush.hdr.padding = 0;
  gpu_req_flush.r.x = (uint32_t)x;
  gpu_req_flush.r.y = (uint32_t)y;
  gpu_req_flush.r.width = (uint32_t)w;
  gpu_req_flush.r.height = (uint32_t)h;
  gpu_req_flush.resource_id = 1;
  gpu_req_flush.padding = 0;
  return gpu_transact(&gpu_req_flush, sizeof(gpu_req_flush), 0, 0);
}

/* ------------------------------------------------------------------ */
/* public entry points                                                 */
/* ------------------------------------------------------------------ */

/* Pure helpers shared with the unit tests (src/kernel/virtio_gpu_test.c). */

int virtio_gpu_x64_is_gpu_dev(uint16_t vendor, uint16_t device) {
  return vendor == VIRTIO_PCI_VENDOR &&
         (device == VIRTIO_PCI_DEV_GPU_MODERN || device == VIRTIO_PCI_DEV_GPU_LEGACY);
}

/* Clamp a screen-space rect to the desktop panel (display_mode.h).  Returns
 * 1 and writes the clipped rect when any pixel remains, 0 for empty/off-screen
 * rects.  64-bit math: rect coordinates come from user space, so x+w / y+h
 * can overflow int32. */
int virtio_gpu_x64_clamp_rect(int32_t x, int32_t y, int32_t w, int32_t h,
                              int32_t* ox, int32_t* oy, int32_t* ow, int32_t* oh) {
  if (!ox || !oy || !ow || !oh) return 0;
  int64_t x0 = x, y0 = y;
  int64_t x1 = (int64_t)x + (int64_t)w;
  int64_t y1 = (int64_t)y + (int64_t)h;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > GPU_SCREEN_W) x1 = GPU_SCREEN_W;
  if (y1 > GPU_SCREEN_H) y1 = GPU_SCREEN_H;
  if (x1 <= x0 || y1 <= y0) return 0;
  *ox = (int32_t)x0;
  *oy = (int32_t)y0;
  *ow = (int32_t)(x1 - x0);
  *oh = (int32_t)(y1 - y0);
  return 1;
}

/* Byte offset of (x,y) in the (GPU_SCREEN_W * GPU_SCREEN_H) x32 backing
 * store -- the TRANSFER_TO_HOST_2D offset (spec: offset of the rectangle in
 * the resource, stride GPU_SCREEN_W*4). */
uint64_t virtio_gpu_x64_rect_offset(int32_t x, int32_t y) {
  return (uint64_t)y * (GPU_SCREEN_W * 4) + (uint64_t)x * 4;
}

int virtio_gpu_x64_active_mode(void) {
  return gpu_mode;
}

int virtio_gpu_init(void) {
  spinlock_init(&gpu_lock);
  for (int i = 0; i < GPU_SCREEN_W * GPU_SCREEN_H; i++) framebuffer[i] = 0xFF000000;

  if (vgpu_probe_and_bringup() == 0) {
    gpu_mode = VGPU_MODE_VIRTIO;
    uart_puts("VirtIO GPU: virtio-pci\n");
    /* The M1 3D gate (virtio_gpu_3d_probe) is called from main() AFTER the
     * timer is calibrated, so its timing rows carry a real clock.  It runs
     * only when VIRTIO_GPU_F_VIRGL was negotiated. */
    virtio_gpu_flush();
    return 0;
  }

  if (bga_setup() == 0) {
    gpu_mode = VGPU_MODE_BGA;
    uart_puts("VirtIO GPU: BGA\n");
    virtio_gpu_flush();
    return 0;
  }

  if (gop_setup() == 0) {
    gpu_mode = VGPU_MODE_GOP;
    uart_puts("VirtIO GPU: GOP ");
    print_int((int)gop_w);
    uart_puts("x");
    print_int((int)gop_h);
    uart_puts(" phys=");
    uart_print_hex(gop_phys);
    uart_puts("\n");
    virtio_gpu_flush();
    return 0;
  }

  gpu_mode = VGPU_MODE_NONE;
  return -1;
}

/* Full-screen present: one full-screen rect (byte-identical output to the
 * old full-frame path on BGA; a full transfer+flush on virtio-pci). */
void virtio_gpu_flush(void) {
  struct virtio_gpu_xrect full = {0, 0, GPU_SCREEN_W, GPU_SCREEN_H};
  virtio_gpu_flush_rects(&full, 1);
}

/* GX (docs/graphics-accel.md): damage-rect present.  Clamps/skips rects,
 * then presents each through the active path: per-rect
 * TRANSFER_TO_HOST_2D + RESOURCE_FLUSH on virtio-pci, row-wise copy into
 * the BGA LFB otherwise. */
/* SEC-7 (security-plan.md #7): syscall-boundary validation, x64 twin of the
 * ARM helper in virtio_gpu.c.  The driver clamps for internal callers; at
 * the syscall boundary we reject instead: non-degenerate rects wholly
 * inside the screen (int64 math so x+w/y+h cannot wrap) with summed area
 * capped at eight full-screen flushes per call. */
#define FLUSH_TOTAL_AREA_LIMIT (8ull * GPU_SCREEN_W * GPU_SCREEN_H)

int virtio_gpu_flush_args_ok(const struct virtio_gpu_xrect* rects, int count) {
  if (!rects || count < 0) return 0;
  if (count == 1 && rects[0].x == VGPU_FSCTL_MAGIC) /* P7: the X server's report */
    return virtio_gpu_x64_fsctl_decode(rects[0].x, rects[0].y, rects[0].w, rects[0].h, 0, 0, 0);
  uint64_t total_area = 0;
  for (int i = 0; i < count; i++) {
    const struct virtio_gpu_xrect *r = &rects[i];
    if (r->w <= 0 || r->h <= 0) return 0;
    if (r->x < 0 || r->y < 0) return 0;
    int64_t x1 = (int64_t)r->x + r->w;
    int64_t y1 = (int64_t)r->y + r->h;
    if (x1 > GPU_SCREEN_W || y1 > GPU_SCREEN_H) return 0;
    total_area += (uint64_t)r->w * (uint64_t)r->h;
    if (total_area > FLUSH_TOTAL_AREA_LIMIT) return 0;
  }
  return 1;
}

/* P7 (below): the X server's control rect, and the desktop flushes a blob
 * on the scanout suppresses. */
static int vgpu_fsctl_flush(const struct virtio_gpu_xrect* rects, int count);
static int vgpu_so_active;
static uint64_t vgpu_so_suppressed;
static uint32_t vgpu_fs_window, vgpu_fs_w, vgpu_fs_h;

void virtio_gpu_x64_active_content_size(uint32_t *w_out, uint32_t *h_out) {
  uint32_t fw = __atomic_load_n(&vgpu_fs_w, __ATOMIC_RELAXED);
  uint32_t fh = __atomic_load_n(&vgpu_fs_h, __ATOMIC_RELAXED);
  if (fw > 0 && fh > 0 && fw <= GPU_SCREEN_W && fh <= GPU_SCREEN_H) {
    if (w_out) *w_out = fw;
    if (h_out) *h_out = fh;
    return;
  }
  uint32_t ow = 0, oh = 0;
  if (hbrdp_get_content_size(&ow, &oh)) {
    if (w_out) *w_out = ow;
    if (h_out) *h_out = oh;
    return;
  }
  /* When XHOBBY runs with HB_SCREEN_SIZE=1280x720, hbPresentFull clears all
   * pixels outside (0..1279, 0..719) to 0x00000000 while drawing inside. */
  if (GPU_SCREEN_W > 1280 && GPU_SCREEN_H > 720) {
    static const uint32_t outer_pts[8][2] = {
      {1280, 0}, {1280, 360}, {1280, 719}, {1919, 1079},
      {0, 720}, {640, 720}, {100, 1065}, {640, 1065}
    };
    static const uint32_t inner_pts[4][2] = {
      {10, 10}, {640, 360}, {100, 705}, {640, 705}
    };
    int outer_zero = 1;
    for (int i = 0; i < 8; i++) {
      if (framebuffer[(uint64_t)outer_pts[i][1] * GPU_SCREEN_W + outer_pts[i][0]] != 0) {
        outer_zero = 0;
        break;
      }
    }
    if (outer_zero) {
      for (int i = 0; i < 4; i++) {
        if (framebuffer[(uint64_t)inner_pts[i][1] * GPU_SCREEN_W + inner_pts[i][0]] != 0) {
          if (w_out) *w_out = 1280;
          if (h_out) *h_out = 720;
          return;
        }
      }
    }
  }
  if (w_out) *w_out = GPU_SCREEN_W;
  if (h_out) *h_out = GPU_SCREEN_H;
}

void virtio_gpu_flush_rects(const struct virtio_gpu_xrect* rects, int count) {
  if (!rects || count <= 0) return;
  if (count > VGPU_RECT_MAX) count = VGPU_RECT_MAX;
  if (vgpu_fsctl_flush(rects, count)) return;

  /* WD probe (WD_X64_FLUSH_PROBE=1): time-series of the KERNEL fb at
   * browser-window monitor points on every large (near full-screen)
   * flush (first 1500), so a second mapper's blit can be correlated
   * with the kernel fb and the visible scanout.  Leaving on is ~60
   * bytes per full flush; harmless, but off by default. */
#if WD_X64_FLUSH_PROBE
  static int wd_probe_n = 0;
  for (int i = 0; i < count; i++) {
    int32_t x, y, w, h;
    if (!virtio_gpu_x64_clamp_rect(rects[i].x, rects[i].y, rects[i].w, rects[i].h,
                                   &x, &y, &w, &h))
      continue;
    if ((uint64_t)w * h >= 100000ULL && wd_probe_n < 1500) {
      wd_probe_n++;
      struct { int x, y; } pts[6] = {
        {102, 100}, {800, 300}, {102, 650}, {512, 300}, {512, 640}, {40, 200}
      };
      uart_puts("[WD] n=");
      print_int(wd_probe_n);
      uart_puts(" rect=(");
      print_int(x); uart_puts(","); print_int(y); uart_puts(",");
      print_int(w); uart_puts(","); print_int(h); uart_puts(")");
      for (int k = 0; k < 6; k++) {
        uint32_t v = framebuffer[(uint64_t)pts[k].y * GPU_SCREEN_W + pts[k].x];
        uart_puts(" P");
        print_int(k + 1);
        uart_puts("=");
        uart_print_hex(v);
      }
      uart_puts("\n");
      break;
    }
  }
#endif /* WD_X64_FLUSH_PROBE */

  int bga_present = 0;
  int gop_present = 0;
  int hbrdp_cap = 0;
  uint64_t flags = spinlock_acquire_irqsave(&gpu_lock);
  if ((gpu_mode == VGPU_MODE_VIRTIO || gpu_mode == VGPU_MODE_BGA ||
       gpu_mode == VGPU_MODE_GOP) && vgpu_so_active) {
    /* P7: a client's blob is on the scanout.  The desktop keeps drawing into
     * the framebuffer; the hand-back transfers all of it. */
    vgpu_so_suppressed++;
  } else {
    hbrdp_cap = (!vgpu_so_active && hbrdp_capture_active()) ? 1 : 0;
    if (gpu_mode == VGPU_MODE_VIRTIO) {
      for (int i = 0; i < count; i++) {
        int32_t x, y, w, h;
        if (!virtio_gpu_x64_clamp_rect(rects[i].x, rects[i].y, rects[i].w, rects[i].h,
                                       &x, &y, &w, &h))
          continue;
        if (vgpu_rect_present(x, y, w, h) != 0) break;
      }
      gpu_isr_ack();
    } else if (gpu_mode == VGPU_MODE_BGA) {
      /* Decided under the lock, done outside it (see below). */
      bga_present = 1;
    } else if (gpu_mode == VGPU_MODE_GOP) {
      gop_present = 1;
    }
  }
  spinlock_release_irqrestore(&gpu_lock, flags);

  if (hbrdp_cap) {
    struct hbrdp_rect hrects[32];
    uint32_t hcnt = 0;
    for (int i = 0; i < count && hcnt < 32u; i++) {
      int32_t x, y, w, h;
      if (!virtio_gpu_x64_clamp_rect(rects[i].x, rects[i].y, rects[i].w, rects[i].h,
                                     &x, &y, &w, &h))
        continue;
      hrects[hcnt].x = (uint16_t)x;
      hrects[hcnt].y = (uint16_t)y;
      hrects[hcnt].w = (uint16_t)w;
      hrects[hcnt].h = (uint16_t)h;
      hcnt++;
    }
    if (hcnt > 0) {
      uint32_t cw = GPU_SCREEN_W, ch = GPU_SCREEN_H;
      virtio_gpu_x64_active_content_size(&cw, &ch);
      hbrdp_capture_fb_rects_batch(framebuffer, cw, ch, hrects, hcnt);
    }
  }

  /* The BGA copy runs with interrupts ENABLED.
   *
   * bga_present_rect reads the kernel framebuffer and writes the device's
   * linear framebuffer; it touches nothing gpu_lock protects (gpu_mode and
   * bga_framebuffer_phys are fixed at init).  It is also the one path here
   * whose cost is per PIXEL in the HOST: the BAR is device memory, so each
   * store is a host-side device access -- ~2 us of EPT-violation exit into
   * QEMU under KVM, ~90 ns under TCG, ~10-20 ns on real hardware.  Holding
   * the lock with interrupts off across a 1920x1080 present is therefore
   * 116 ms of masked time on the nested-KVM CI runner against 5.6 ms under
   * TCG (t_24e1ea49: the lock-scope gate's red, unattributed because no lock
   * is held when the window closes).  The answer is to stop masking
   * interrupts for emulated device memory, not to widen the budget: a
   * concurrent flush can only interleave pixels, and gpu_mode cannot change
   * once init has finished. */
  if (bga_present) {
    if (hbrdp_cap) {
      /* Mirror nv_drm.c:1830: when HBRDP is actively capturing the WB
       * framebuffer, skip 63/64 BGA LFB presents to avoid redundant emulated
       * BAR copies, and sync the full screen on every 64th frame so VNC/QMP
       * screendumps stay fresh. */
      static volatile uint32_t bga_hbrdp_seq = 0;
      uint32_t seq = __atomic_add_fetch(&bga_hbrdp_seq, 1u, __ATOMIC_RELAXED);
      if ((seq & 63u) == 1u) {
        bga_present_rect(0, 0, GPU_SCREEN_W, GPU_SCREEN_H);
      }
    } else {
      for (int i = 0; i < count; i++) {
        int32_t x, y, w, h;
        if (!virtio_gpu_x64_clamp_rect(rects[i].x, rects[i].y, rects[i].w, rects[i].h,
                                       &x, &y, &w, &h))
          continue;
        bga_present_rect(x, y, w, h);
      }
    }
  } else if (gop_present) {
    for (int i = 0; i < count; i++) {
      int32_t x, y, w, h;
      if (!virtio_gpu_x64_clamp_rect(rects[i].x, rects[i].y, rects[i].w, rects[i].h,
                                     &x, &y, &w, &h))
        continue;
      gop_present_rect(x, y, w, h);
    }
  }
}

uint32_t* virtio_gpu_get_framebuffer(void) {
  return framebuffer;
}

/* ------------------------------------------------------------------ */
/* P7 (docs/cyberpunk.md AD-6, F5; docs/gpu-abi.md §10.7): blob scanout  */
/* ------------------------------------------------------------------ */
/*
 * Scanout 0 shows either the desktop (2D resource 1 = `framebuffer`, which
 * the X server draws) or ONE client's blob.  The arbitration is here, so it
 * holds whatever the client does:
 *
 *   grant   the X server reports, through a control rect on its flush path,
 *           the one window that covers its whole screen unobscured (its
 *           clipList is the screen) and the screen size; a flip is granted
 *           only for that window at exactly that size.
 *   flip    SET_SCANOUT_BLOB(res) + RESOURCE_FLUSH(res), synchronous: when
 *           the call returns the host display has taken the image.
 *   aside   while a blob owns the scanout the desktop's flushes are dropped
 *           (the X server keeps drawing into `framebuffer`).
 *   back    on the owner's release, its fd close / blob unref (gpu_abi.c),
 *           or a changed X report (focus loss, a window on top, a mode
 *           change): SET_SCANOUT(resource 1) + a full transfer and flush.
 *
 * Everything below runs under gpu_lock, like every other control command.
 */
struct vgpu_so_owner {
  int pid, fd;
  uint32_t res_id, window, w, h;
};
static struct vgpu_so_owner vgpu_so;
static uint64_t vgpu_so_seq;
static uint32_t vgpu_so_restores, vgpu_so_refusals, vgpu_so_rows;

extern uint64_t timer_get_us(void);

int virtio_gpu_x64_fsctl_decode(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t* window,
                                uint32_t* sw, uint32_t* sh) {
  if (x != VGPU_FSCTL_MAGIC || y != VGPU_FSCTL_OP_FS) return 0;
  uint32_t ww = (uint32_t)h >> 16, hh = (uint32_t)h & 0xFFFFu;
  /* A window needs a real screen size; "no window" may say 0x0. */
  if (w != 0 && (ww < 16 || hh < 16 || ww > GPU_SCREEN_W || hh > GPU_SCREEN_H)) return 0;
  if (w < 0) return 0; /* X ids are 29-bit */
  if (window) *window = (uint32_t)w;
  if (sw) *sw = ww;
  if (sh) *sh = hh;
  return 1;
}

static void vgpu_so_row(const char* what, uint32_t a, uint32_t b) {
  if (vgpu_so_rows >= 64) return;
  vgpu_so_rows++;
  uart_puts("[P7] scanout ");
  uart_puts(what);
  uart_puts(" ");
  print_int((int)a);
  uart_puts(" ");
  print_int((int)b);
  uart_puts(" seq=");
  print_int((int)vgpu_so_seq);
  uart_puts("\n");
}

/* Scanout back to the desktop: resource 1, then all of `framebuffer`. */
static int vgpu_restore_desktop_locked(const char* why) {
  if (!vgpu_so_active) return 0;
  vgpu_so_active = 0;
  vgpu_so_restores++;
  gpu_req_scanout.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
  gpu_req_scanout.hdr.flags = 0;
  gpu_req_scanout.hdr.fence_id = 0;
  gpu_req_scanout.hdr.ctx_id = 0;
  gpu_req_scanout.hdr.padding = 0;
  gpu_req_scanout.r.x = 0;
  gpu_req_scanout.r.y = 0;
  gpu_req_scanout.r.width = GPU_SCREEN_W;
  gpu_req_scanout.r.height = GPU_SCREEN_H;
  gpu_req_scanout.scanout_id = 0;
  gpu_req_scanout.resource_id = 1;
  int r = gpu_transact(&gpu_req_scanout, sizeof(gpu_req_scanout), 0, 0);
  int r2 = vgpu_rect_present(0, 0, GPU_SCREEN_W, GPU_SCREEN_H);
  vgpu_so_row(why, vgpu_so.res_id, (uint32_t)(r | r2) ? 1u : 0u);
  vgpu_so.pid = 0;
  vgpu_so.fd = -1;
  vgpu_so.res_id = 0;
  gpu_isr_ack();
  return (r == 0 && r2 == 0) ? 0 : -1;
}

/* C6-present (docs/cp-present.md): the flip's own request buffers.  The
 * flip is sent on two async slots and waited for with gpu_lock dropped, so
 * these must not be the shared gpu_req_* buffers the desktop hand-back (or
 * any synchronous command) may reuse while the flip is still in the queue. */
static struct virtio_gpu_set_scanout_blob vgpu_flip_sblob;
static struct virtio_gpu_resource_flush vgpu_flip_flush;
static volatile int vgpu_flip_busy;
int vgpu_flip_unlocked = 1; /* 0: the P7 flip (both round trips under gpu_lock), A/B */
static uint32_t vgpu_flip_async_n, vgpu_flip_sync_n;

static void vgpu_fill_flip(const struct vgpu_scanout_req* rq) {
  vgpu_flip_sblob.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT_BLOB;
  vgpu_flip_sblob.hdr.flags = 0;
  vgpu_flip_sblob.hdr.fence_id = 0;
  vgpu_flip_sblob.hdr.ctx_id = 0;
  vgpu_flip_sblob.hdr.padding = 0;
  vgpu_flip_sblob.r.x = 0;
  vgpu_flip_sblob.r.y = 0;
  vgpu_flip_sblob.r.width = rq->width;
  vgpu_flip_sblob.r.height = rq->height;
  vgpu_flip_sblob.scanout_id = 0;
  vgpu_flip_sblob.resource_id = rq->res_id;
  vgpu_flip_sblob.width = rq->width;
  vgpu_flip_sblob.height = rq->height;
  vgpu_flip_sblob.format = rq->format;
  vgpu_flip_sblob.padding = 0;
  for (int i = 0; i < 4; i++) {
    vgpu_flip_sblob.strides[i] = i == 0 ? rq->stride : 0;
    vgpu_flip_sblob.offsets[i] = 0;
  }
  vgpu_flip_flush.hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
  vgpu_flip_flush.hdr.flags = 0;
  vgpu_flip_flush.hdr.fence_id = 0;
  vgpu_flip_flush.hdr.ctx_id = 0;
  vgpu_flip_flush.hdr.padding = 0;
  vgpu_flip_flush.r.x = 0;
  vgpu_flip_flush.r.y = 0;
  vgpu_flip_flush.r.width = rq->width;
  vgpu_flip_flush.r.height = rq->height;
  vgpu_flip_flush.resource_id = rq->res_id;
  vgpu_flip_flush.padding = 0;
}

int virtio_gpu_x64_scanout_flip(int pid, int fd, uint32_t window, const struct vgpu_scanout_req* rq,
                                uint64_t* seqno, uint32_t* set_us, uint32_t* flush_us) {
  if (gpu_mode != VGPU_MODE_VIRTIO || !virtio_gpu_x64_blob_negotiated) return -ENODEV;
  if (!rq || !rq->res_id) return -EINVAL;
  uint64_t fl = spinlock_acquire_irqsave(&gpu_lock);
  /* One flip in the queue at a time (its buffers are static). */
  while (vgpu_flip_busy) {
    spinlock_release_irqrestore(&gpu_lock, fl);
    for (int k = 0; k < 2000; k++) __asm__ volatile("pause");
    fl = spinlock_acquire_irqsave(&gpu_lock);
    vgpu_drain_locked();
  }
  if (vgpu_so_active && (vgpu_so.pid != pid || vgpu_so.fd != fd)) {
    spinlock_release_irqrestore(&gpu_lock, fl);
    return -EBUSY;
  }
  if (window == 0 || window != vgpu_fs_window || rq->width != vgpu_fs_w ||
      rq->height != vgpu_fs_h) {
    vgpu_so_refusals++;
    if (vgpu_so_refusals <= 8) vgpu_so_row("refused window", window, vgpu_fs_window);
    vgpu_restore_desktop_locked("back (not granted)");
    spinlock_release_irqrestore(&gpu_lock, fl);
    return -EPERM;
  }
  uint64_t t0 = timer_get_us();
  vgpu_fill_flip(rq);
  int first = !vgpu_so_active || vgpu_so.w != rq->width || vgpu_so.h != rq->height;
  int s1 = -1, s2 = -1;
  if (vgpu_flip_unlocked && virtio_gpu_x64_irq_vector >= 0 && virtio_gpu_3d_free_slots() >= 2) {
    s1 = virtio_gpu_3d_post_waited(&vgpu_flip_sblob, sizeof(vgpu_flip_sblob));
    if (s1 >= 0) s2 = virtio_gpu_3d_post_waited(&vgpu_flip_flush, sizeof(vgpu_flip_flush));
  }
  if (s1 >= 0 && s2 >= 0) {
    /* C6-present: both commands are in the queue; wait with gpu_lock
     * dropped and interrupts on.  QEMU runs the queue in order, so every
     * command posted after this point (the app's submits) still executes
     * after the flip, and nothing waits on gpu_lock meanwhile. */
    vgpu_flip_busy = 1;
    if (++vgpu_flip_async_n == 1) vgpu_so_row("flip unlocked async/sync", vgpu_flip_async_n, vgpu_flip_sync_n);
    vgpu_so_active = 1;
    vgpu_so.pid = pid;
    vgpu_so.fd = fd;
    vgpu_so.res_id = rq->res_id;
    vgpu_so.window = window;
    vgpu_so.w = rq->width;
    vgpu_so.h = rq->height;
    uint32_t rt1 = 0, rt2 = 0;
    int d1 = 0, d2 = 0;
    uint64_t t1 = 0;
    for (;;) {
      if (!d1) {
        d1 = virtio_gpu_3d_waited_poll(s1, &rt1);
        if (d1) t1 = timer_get_us();
      }
      if (!d2) d2 = virtio_gpu_3d_waited_poll(s2, &rt2);
      if (d1 && d2) break;
      if (timer_get_us() - t0 > 2000000ull) {
        /* Device wedged: leave the slots to complete (or not) on their own;
         * the flip reports an error and the WSI falls back to put_image. */
        vgpu_flip_busy = 0;
        vgpu_so_row("flip timeout res", rq->res_id, 0);
        spinlock_release_irqrestore(&gpu_lock, fl);
        return -EIO;
      }
      spinlock_release_irqrestore(&gpu_lock, fl);
      for (int k = 0; k < 500; k++) __asm__ volatile("pause");
      fl = spinlock_acquire_irqsave(&gpu_lock);
    }
    uint64_t t2 = timer_get_us();
    if (!t1) t1 = t2;
    vgpu_flip_busy = 0;
    uint64_t seq = ++vgpu_so_seq;
    if (rt1 >= 0x1200) {
      vgpu_so_row("SET_SCANOUT_BLOB failed res/resp", rq->res_id, rt1);
      if (vgpu_so_active && vgpu_so.pid == pid && vgpu_so.fd == fd)
        vgpu_restore_desktop_locked("back (device error)");
      spinlock_release_irqrestore(&gpu_lock, fl);
      return -EIO;
    }
    if (first) vgpu_so_row("taken res/window", rq->res_id, window);
    gpu_isr_ack();
    spinlock_release_irqrestore(&gpu_lock, fl);
    if (seqno) *seqno = seq;
    if (set_us) *set_us = (uint32_t)(t1 - t0);
    if (flush_us) *flush_us = (uint32_t)(t2 - t1);
    return rt2 >= 0x1200 ? -EIO : 0;
  }
  if (s1 >= 0) {
    /* Only one slot after all: wait for it under the lock (rare). */
    uint32_t rt = 0;
    while (!virtio_gpu_3d_waited_poll(s1, &rt)) __asm__ volatile("pause");
  }
  /* The P7 path: two synchronous round trips under gpu_lock. */
  if (++vgpu_flip_sync_n == 1) vgpu_so_row("flip locked async/sync", vgpu_flip_async_n, vgpu_flip_sync_n);
  int r = gpu_transact(&vgpu_flip_sblob, sizeof(vgpu_flip_sblob), 0, 0);
  uint64_t t1 = timer_get_us();
  if (r != 0) {
    uint32_t rt = gpu_resp.type;
    vgpu_so_row("SET_SCANOUT_BLOB failed res/resp", rq->res_id, rt);
    vgpu_restore_desktop_locked("back (device error)");
    spinlock_release_irqrestore(&gpu_lock, fl);
    return -EIO;
  }
  vgpu_so_active = 1;
  vgpu_so.pid = pid;
  vgpu_so.fd = fd;
  vgpu_so.res_id = rq->res_id;
  vgpu_so.window = window;
  vgpu_so.w = rq->width;
  vgpu_so.h = rq->height;
  int r2 = gpu_transact(&vgpu_flip_flush, sizeof(vgpu_flip_flush), 0, 0);
  uint64_t t2 = timer_get_us();
  uint64_t seq = ++vgpu_so_seq;
  if (first) vgpu_so_row("taken res/window", rq->res_id, window);
  gpu_isr_ack();
  spinlock_release_irqrestore(&gpu_lock, fl);
  if (seqno) *seqno = seq;
  if (set_us) *set_us = (uint32_t)(t1 - t0);
  if (flush_us) *flush_us = (uint32_t)(t2 - t1);
  return r2 == 0 ? 0 : -EIO;
}

int virtio_gpu_x64_scanout_release(int pid, int fd, uint32_t res_id) {
  if (gpu_mode != VGPU_MODE_VIRTIO) return 0;
  uint64_t fl = spinlock_acquire_irqsave(&gpu_lock);
  int did = 0;
  if (vgpu_so_active && vgpu_so.pid == pid && (fd < 0 || vgpu_so.fd == fd) &&
      (res_id == 0 || vgpu_so.res_id == res_id)) {
    vgpu_restore_desktop_locked(res_id ? "back (blob freed)" : "back (released)");
    did = 1;
  }
  spinlock_release_irqrestore(&gpu_lock, fl);
  if (did && hbrdp_capture_active()) {
    uint32_t cw = GPU_SCREEN_W, ch = GPU_SCREEN_H;
    virtio_gpu_x64_active_content_size(&cw, &ch);
    hbrdp_capture_fb_rects(framebuffer, cw, ch, 0, 0, cw, ch);
  }
  return did;
}

/* The X server's report (SYS_FLUSH_FB_RECTS, one control rect).  1 when the
 * batch was a control rect (consumed), 0 for ordinary damage. */
static int vgpu_fsctl_flush(const struct virtio_gpu_xrect* rects, int count) {
  uint32_t win = 0, w = 0, h = 0;
  if (count != 1 || rects[0].x != VGPU_FSCTL_MAGIC) return 0;
  if (!virtio_gpu_x64_fsctl_decode(rects[0].x, rects[0].y, rects[0].w, rects[0].h, &win, &w, &h))
    return 1;
  uint64_t fl = spinlock_acquire_irqsave(&gpu_lock);
  if (win != vgpu_fs_window || w != vgpu_fs_w || h != vgpu_fs_h) {
    vgpu_fs_window = win;
    vgpu_fs_w = w;
    vgpu_fs_h = h;
    vgpu_so_row("X fullscreen window/size", win, (w << 16) | h);
    if (vgpu_so_active &&
        (vgpu_so.window != win || vgpu_so.w != w || vgpu_so.h != h)) {
      int need_bga = (gpu_mode == VGPU_MODE_BGA);
      if (need_bga) {
        vgpu_so_active = 0;
        vgpu_so_restores++;
      } else {
        vgpu_restore_desktop_locked("back (X revoked)");
      }
      spinlock_release_irqrestore(&gpu_lock, fl);
      if (need_bga) bga_present_rect(0, 0, GPU_SCREEN_W, GPU_SCREEN_H);
      if (hbrdp_capture_active()) {
        uint32_t cw = GPU_SCREEN_W, ch = GPU_SCREEN_H;
        virtio_gpu_x64_active_content_size(&cw, &ch);
        hbrdp_capture_fb_rects(framebuffer, cw, ch, 0, 0, cw, ch);
      }
      return 1;
    }
  }
  spinlock_release_irqrestore(&gpu_lock, fl);
  return 1;
}

/* F5 fullscreen scanout grant for /dev/dri DRM_IOCTL_HOBBYOS_PRESENT. */
int virtio_gpu_x64_nv_present_acquire(int pid, int fd, uint32_t handle,
                                      uint32_t window, uint32_t w, uint32_t h,
                                      uint64_t *seq_out,
                                      volatile uint32_t **fb_out,
                                      int *is_bga_out,
                                      uint32_t *fb_w_out,
                                      uint32_t *fb_h_out) {
  uint64_t fl = spinlock_acquire_irqsave(&gpu_lock);
  if (vgpu_fs_window == 0 || window != vgpu_fs_window ||
      w != vgpu_fs_w || h != vgpu_fs_h) {
    vgpu_so_refusals++;
    spinlock_release_irqrestore(&gpu_lock, fl);
    return -EPERM;
  }
  if (vgpu_so_active && (vgpu_so.pid != pid || vgpu_so.fd != fd)) {
    vgpu_so_refusals++;
    spinlock_release_irqrestore(&gpu_lock, fl);
    return -EBUSY;
  }
  vgpu_so_active = 1;
  vgpu_so.pid = pid;
  vgpu_so.fd = fd;
  vgpu_so.res_id = handle;
  vgpu_so.window = window;
  vgpu_so.w = w;
  vgpu_so.h = h;
  *seq_out = ++vgpu_so_seq;
  int bga = (gpu_mode == VGPU_MODE_BGA && bga_framebuffer_phys != 0) ? 1 : 0;
  *is_bga_out = bga;
  *fb_out = bga ? (bga_lfb_wc ? bga_lfb_wc : (volatile uint32_t *)phys_to_virt(bga_framebuffer_phys)) : framebuffer;
  *fb_w_out = GPU_SCREEN_W;
  *fb_h_out = GPU_SCREEN_H;
  spinlock_release_irqrestore(&gpu_lock, fl);
  return 0;
}

void virtio_gpu_x64_nv_present_release(int pid, int fd, uint32_t handle) {
  int need_bga = 0;
  int restored = 0;
  uint64_t fl = spinlock_acquire_irqsave(&gpu_lock);
  if (vgpu_so_active && vgpu_so.pid == pid && vgpu_so.fd == fd &&
      (handle == 0 || vgpu_so.res_id == handle)) {
    restored = 1;
    if (gpu_mode == VGPU_MODE_BGA) {
      vgpu_so_active = 0;
      vgpu_so_restores++;
      need_bga = 1;
    } else if (gpu_mode == VGPU_MODE_VIRTIO) {
      vgpu_restore_desktop_locked("back (drm release)");
    } else {
      vgpu_so_active = 0;
    }
  }
  spinlock_release_irqrestore(&gpu_lock, fl);
  if (need_bga)
    bga_present_rect(0, 0, GPU_SCREEN_W, GPU_SCREEN_H);
  if (restored && hbrdp_capture_active()) {
    uint32_t cw = GPU_SCREEN_W, ch = GPU_SCREEN_H;
    virtio_gpu_x64_active_content_size(&cw, &ch);
    hbrdp_capture_fb_rects(framebuffer, cw, ch, 0, 0, cw, ch);
  }
}

void virtio_gpu_x64_nv_present_flush_virtio(uint32_t w, uint32_t h) {
  uint64_t fl = spinlock_acquire_irqsave(&gpu_lock);
  if (gpu_mode == VGPU_MODE_VIRTIO) {
    int32_t cw = (int32_t)(w > GPU_SCREEN_W ? GPU_SCREEN_W : w);
    int32_t ch = (int32_t)(h > GPU_SCREEN_H ? GPU_SCREEN_H : h);
    if (cw > 0 && ch > 0) {
      (void)vgpu_rect_present(0, 0, cw, ch);
      gpu_isr_ack();
    }
  }
  spinlock_release_irqrestore(&gpu_lock, fl);
}

void virtio_gpu_x64_scanout_stats(uint64_t* flips, uint32_t* restores, uint32_t* refusals,
                                  uint64_t* suppressed) {
  if (flips) *flips = vgpu_so_seq;
  if (restores) *restores = vgpu_so_restores;
  if (refusals) *refusals = vgpu_so_refusals;
  if (suppressed) *suppressed = vgpu_so_suppressed;
}

#endif /* __x86_64__ */
