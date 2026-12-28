/* virtio_serial.c — virtio-serial (virtio console multiport) transport and
 * port data path for HobbyOS.
 *
 * QEMU and Proxmox attach the QEMU Guest Agent channel as a virtio-serial
 * device with one named virtserialport (org.qemu.guest_agent.0).  This
 * driver brings up the device on x86_64 (modern virtio-pci) or aarch64
 * (virtio-mmio v1/v2), runs the multiport control handshake, and exposes
 * the named port through /dev/virtio-ports/<name> (fs.c FILE_TYPE_VPORT).
 *
 * All queues are polled with VIRTIO_RING_F_NO_INTERRUPT-style avail.flags=1:
 * no IRQ registration is needed, and the agent blocks in select(), whose
 * 10 ms re-scan slice drives virtio_serial_poll().  Queue memory and DMA
 * buffers are static kernel-image storage (identity physical addresses via
 * kimg_pa, Normal-NC memory by the project's coherence rule).
 */
#include "virtio_serial.h"
#include "errno.h"
#include "lock.h"
#include "arch/cpu.h"
#include "kmem.h"
#include "timer.h"

extern void uart_puts(const char *s);
extern void print_int(int val);
extern void uart_print_hex(uint64_t val);

#define VSER_QMAX 128
#define VSER_NAME_MAX 64

#define VSER_ST_ACK 1
#define VSER_ST_DRIVER 2
#define VSER_ST_DRIVER_OK 4
#define VSER_ST_FEATURES_OK 8

#define VSER_D_NEXT 1
#define VSER_D_WRITE 2

/* VIRTIO_CONSOLE_* control events (include/standard-headers/linux/virtio_console.h) */
#define VSER_EV_DEVICE_READY 0
#define VSER_EV_PORT_ADD 1
#define VSER_EV_PORT_REMOVE 2
#define VSER_EV_PORT_READY 3
#define VSER_EV_CONSOLE_PORT 4
#define VSER_EV_RESIZE 5
#define VSER_EV_PORT_OPEN 6
#define VSER_EV_PORT_NAME 7

#define VSER_CTRL_RX_QID 2
#define VSER_CTRL_TX_QID 3
#define VSER_PORT_ID 1
#define VSER_PORT_RX_QID 4
#define VSER_PORT_TX_QID 5

#define VSER_CTRL_RX_BUFS 4
#define VSER_CTRL_RX_BUFSZ 256
#define VSER_RX_BUFS 8
#define VSER_RX_BUFSZ 4096
#define VSER_SOFT_RING 32768
#define VSER_TX_CHUNK 4096

struct vser_desc {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;
  uint16_t next;
} __attribute__((packed));

struct vser_used_elem {
  uint32_t id;
  uint32_t len;
} __attribute__((packed));

struct vser_avail {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[VSER_QMAX];
  uint16_t used_event;
} __attribute__((packed));

struct vser_used {
  uint16_t flags;
  uint16_t idx;
  struct vser_used_elem ring[VSER_QMAX];
  uint16_t avail_event;
} __attribute__((packed));

struct vser_q {
  uint8_t raw[8192] __attribute__((aligned(4096)));
  struct vser_desc *desc;
  struct vser_avail *avail;
  struct vser_used *used;
  uint16_t size;
  uint16_t notify_off;
  uint16_t avail_next;
  uint16_t used_ack;
};

static struct vser_q vs_crxq __attribute__((aligned(4096)));
static struct vser_q vs_ctxq __attribute__((aligned(4096)));
static struct vser_q vs_prxq __attribute__((aligned(4096)));
static struct vser_q vs_ptxq __attribute__((aligned(4096)));

static uint8_t vs_ctrl_tx_buf[16] __attribute__((aligned(64)));
static uint8_t vs_ctrl_rx_buf[VSER_CTRL_RX_BUFS][VSER_CTRL_RX_BUFSZ]
    __attribute__((aligned(64)));
static uint8_t vs_port_rx_buf[VSER_RX_BUFS][VSER_RX_BUFSZ]
    __attribute__((aligned(64)));
static uint8_t vs_tx_buf[VSER_TX_CHUNK] __attribute__((aligned(64)));

static uint8_t vs_soft[VSER_SOFT_RING];
static uint32_t vs_soft_head, vs_soft_tail;

static int vs_ready;
static int vs_initialised;
static uint32_t vs_max_ports;
static int vs_port_added;
static int vs_port_named;
static int vs_port_opened;
static int vs_host_connected;
static char vs_port_name[VSER_NAME_MAX];

static ylock_t vs_lock;

#ifdef __x86_64__

static inline void vs_outl(uint16_t port, uint32_t val) {
  __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint32_t vs_inl(uint16_t port) {
  uint32_t r;
  __asm__ volatile("inl %1, %0" : "=a"(r) : "Nd"(port));
  return r;
}

static uint32_t vs_pci_r(uint8_t bus, uint8_t slot, uint8_t off) {
  vs_outl(0xCF8, (1u << 31) | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
                      (off & 0xFC));
  return vs_inl(0xCFC);
}
static void vs_pci_w(uint8_t bus, uint8_t slot, uint8_t off, uint32_t v) {
  vs_outl(0xCF8, (1u << 31) | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
                      (off & 0xFC));
  vs_outl(0xCFC, v);
}

#define VS_PCI_VENDOR 0x1AF4u
#define VS_PCI_DEVID_LEGACY 0x1003u /* VIRTIO_ID_CONSOLE + 0x1000 */
#define VS_PCI_DEVID_MODERN 0x1043u /* 0x1040 + 3 */

#define CAP_COMMON 1
#define CAP_NOTIFY 2
#define CAP_ISR 3
#define CAP_DEVICE 4

#define CC_DEV_FEAT_SEL 0x00u
#define CC_DEV_FEAT 0x04u
#define CC_DRV_FEAT_SEL 0x08u
#define CC_DRV_FEAT 0x0Cu
#define CC_STATUS 0x14u
#define CC_Q_SEL 0x16u
#define CC_Q_SIZE 0x18u
#define CC_Q_MSIX 0x1Au
#define CC_Q_ENABLE 0x1Cu
#define CC_Q_NOFF 0x1Eu
#define CC_Q_DESC 0x20u
#define CC_Q_DRIVER 0x28u
#define CC_Q_DEVICE 0x30u

static volatile uint8_t *vs_cc, *vs_notify, *vs_isr, *vs_devcfg;
static uint32_t vs_notify_mult = 4;
static uint8_t vs_bus, vs_slot;

static inline uint32_t cc_r32(uint32_t o) { return *(volatile uint32_t *)(vs_cc + o); }
static inline void cc_w32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(vs_cc + o) = v; }
static inline uint16_t cc_r16(uint32_t o) { return *(volatile uint16_t *)(vs_cc + o); }
static inline void cc_w16(uint32_t o, uint16_t v) { *(volatile uint16_t *)(vs_cc + o) = v; }
static inline uint8_t cc_r8(uint32_t o) { return *(volatile uint8_t *)(vs_cc + o); }
static inline void cc_w8(uint32_t o, uint8_t v) { *(volatile uint8_t *)(vs_cc + o) = v; }
static inline void cc_w64(uint32_t o, uint64_t v) {
  cc_w32(o, (uint32_t)v);
  cc_w32(o + 4, (uint32_t)(v >> 32));
}

static void vs_kick(struct vser_q *q, uint16_t qid) {
  arch_memory_barrier();
  *(volatile uint16_t *)(vs_notify + (uint64_t)q->notify_off * vs_notify_mult) = qid;
}

static uint64_t vs_bar_phys(uint8_t bar) {
  if (bar > 5) return 0;
  uint32_t lo = vs_pci_r(vs_bus, vs_slot, (uint8_t)(0x10 + bar * 4));
  uint64_t base = lo & 0xFFFFFFF0u;
  if ((lo & 0x6) == 0x4 && bar < 5)
    base |= (uint64_t)vs_pci_r(vs_bus, vs_slot, (uint8_t)(0x10 + (bar + 1) * 4)) << 32;
  return base;
}

#else /* AArch64: VirtIO-MMIO v1/v2 */

#define VSER_MMIO_BASE(slot) (0x0A000000ULL + (uint64_t)(slot) * 0x200ULL)
#define VSER_MMIO_MAGIC 0x74726976u
#define VSER_MMIO_DEV_CONSOLE 3u

#define MMIO_MAGIC 0x000u
#define MMIO_VERSION 0x004u
#define MMIO_DEVICE_ID 0x008u
#define MMIO_DEV_FEAT 0x010u
#define MMIO_DEV_FEAT_SEL 0x014u
#define MMIO_DRV_FEAT 0x020u
#define MMIO_DRV_FEAT_SEL 0x024u
#define MMIO_GUEST_PAGE_SIZE 0x028u
#define MMIO_Q_SEL 0x030u
#define MMIO_Q_NUM_MAX 0x034u
#define MMIO_Q_NUM 0x038u
#define MMIO_Q_ALIGN 0x03Cu
#define MMIO_Q_PFN 0x040u
#define MMIO_Q_READY 0x044u
#define MMIO_Q_NOTIFY 0x050u
#define MMIO_INT_STATUS 0x060u
#define MMIO_INT_ACK 0x064u
#define MMIO_STATUS 0x070u
#define MMIO_Q_DESC_LO 0x080u
#define MMIO_Q_DESC_HI 0x084u
#define MMIO_Q_DRV_LO 0x090u
#define MMIO_Q_DRV_HI 0x094u
#define MMIO_Q_DEV_LO 0x0A0u
#define MMIO_Q_DEV_HI 0x0A4u
#define MMIO_CONFIG 0x100u

static inline uint32_t vs_mmio_r32(uint64_t base, uint32_t off) {
  uint32_t v;
  uint64_t a = base + off;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
static inline void vs_mmio_w32(uint64_t base, uint32_t off, uint32_t v) {
  uint64_t a = base + off;
  __asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(a) : "memory");
}

static uint64_t vs_mmio_base;
static uint32_t vs_mmio_ver;

static void vs_kick(struct vser_q *q, uint16_t qid) {
  (void)q;
  arch_memory_barrier();
  vs_mmio_w32(vs_mmio_base, MMIO_Q_NOTIFY, qid);
}

#endif

/* ---- shared queue layout and ring helpers ------------------------------ */

static void vs_queue_layout(struct vser_q *q, uint16_t maxsz) {
  uint16_t sz = maxsz > VSER_QMAX ? VSER_QMAX : maxsz;
  uint16_t p2 = 1;
  while ((uint32_t)(p2 << 1) <= (uint32_t)sz) p2 = (uint16_t)(p2 << 1);
  sz = p2;
  for (uint32_t i = 0; i < (uint32_t)sizeof(q->raw); i++) q->raw[i] = 0;
  q->desc = (struct vser_desc *)(void *)q->raw;
  q->avail = (struct vser_avail *)(void *)(q->raw + (uint32_t)sz * 16u);
  /* used ring at a 4096 offset (v1 alignment; valid for v2 too) */
  q->used = (struct vser_used *)(void *)(q->raw + 4096u);
  q->size = sz;
  q->notify_off = 0;
  q->avail_next = 0;
  q->used_ack = 0;
  q->avail->flags = 1; /* no interrupt (we poll) */
  q->avail->idx = 0;
  q->used->idx = 0;
}

static int vs_queue_setup(struct vser_q *q, uint16_t qid) {
#ifdef __x86_64__
  cc_w16(CC_Q_SEL, qid);
  uint16_t max = cc_r16(CC_Q_SIZE);
  if (!max) return -1;
  vs_queue_layout(q, max);
  cc_w16(CC_Q_SIZE, q->size);
  cc_w16(CC_Q_MSIX, 0xFFFF);
  cc_w64(CC_Q_DESC, kimg_pa(q->desc));
  cc_w64(CC_Q_DRIVER, kimg_pa(q->avail));
  cc_w64(CC_Q_DEVICE, kimg_pa(q->used));
  cc_w16(CC_Q_ENABLE, 1);
  q->notify_off = cc_r16(CC_Q_NOFF);
  return 0;
#else
  vs_mmio_w32(vs_mmio_base, MMIO_Q_SEL, qid);
  uint32_t max = vs_mmio_r32(vs_mmio_base, MMIO_Q_NUM_MAX);
  if (!max) return -1;
  vs_queue_layout(q, (uint16_t)(max > 0xFFFF ? 0xFFFF : max));
  vs_mmio_w32(vs_mmio_base, MMIO_Q_NUM, q->size);
  if (vs_mmio_ver == 1u) {
    vs_mmio_w32(vs_mmio_base, MMIO_Q_ALIGN, 4096u);
    arch_memory_barrier();
    vs_mmio_w32(vs_mmio_base, MMIO_Q_PFN,
                (uint32_t)(kimg_pa(q->desc) >> 12));
  } else {
    uint64_t dp = kimg_pa(q->desc);
    uint64_t ap = kimg_pa(q->avail);
    uint64_t up = kimg_pa(q->used);
    vs_mmio_w32(vs_mmio_base, MMIO_Q_DESC_LO, (uint32_t)dp);
    vs_mmio_w32(vs_mmio_base, MMIO_Q_DESC_HI, (uint32_t)(dp >> 32));
    vs_mmio_w32(vs_mmio_base, MMIO_Q_DRV_LO, (uint32_t)ap);
    vs_mmio_w32(vs_mmio_base, MMIO_Q_DRV_HI, (uint32_t)(ap >> 32));
    vs_mmio_w32(vs_mmio_base, MMIO_Q_DEV_LO, (uint32_t)up);
    vs_mmio_w32(vs_mmio_base, MMIO_Q_DEV_HI, (uint32_t)(up >> 32));
    arch_memory_barrier();
    vs_mmio_w32(vs_mmio_base, MMIO_Q_READY, 1u);
  }
  return 0;
#endif
}

static void vs_push_avail(struct vser_q *q, uint16_t head) {
  q->avail->ring[q->avail_next % q->size] = head;
  arch_memory_barrier();
  q->avail->idx = (uint16_t)(q->avail_next + 1);
  q->avail_next++;
}

static int vs_pop_used(struct vser_q *q, uint32_t *id, uint32_t *len) {
  uint16_t idx = *(volatile uint16_t *)&q->used->idx;
  if (idx == q->used_ack) return 0;
  arch_memory_barrier();
  *id = q->used->ring[q->used_ack % q->size].id;
  *len = q->used->ring[q->used_ack % q->size].len;
  q->used_ack++;
  return 1;
}

static void vs_spin_hint(void) {
#ifdef __x86_64__
  __asm__ volatile("pause");
#else
  __asm__ volatile("yield");
#endif
}

/* Wait for a used-ring entry (synchronous control/TX completion). */
static int vs_wait_used(struct vser_q *q, uint32_t *id, uint32_t *len) {
  uint64_t spins = 0;
  for (;;) {
    if (vs_pop_used(q, id, len)) return 0;
    vs_spin_hint();
    if (++spins >= 200000000ull) return -EIO;
  }
}

/* ---- control queue ------------------------------------------------------ */

static int vs_ctrl_send_locked(uint32_t id, uint16_t event, uint16_t value) {
  uint8_t *b = vs_ctrl_tx_buf;
  b[0] = (uint8_t)(id & 0xFF);
  b[1] = (uint8_t)((id >> 8) & 0xFF);
  b[2] = (uint8_t)((id >> 16) & 0xFF);
  b[3] = (uint8_t)((id >> 24) & 0xFF);
  b[4] = (uint8_t)(event & 0xFF);
  b[5] = (uint8_t)(event >> 8);
  b[6] = (uint8_t)(value & 0xFF);
  b[7] = (uint8_t)(value >> 8);
  struct vser_q *q = &vs_ctxq;
  q->desc[0].addr = kimg_pa(vs_ctrl_tx_buf);
  q->desc[0].len = 8;
  q->desc[0].flags = 0;
  q->desc[0].next = 0;
  vs_push_avail(q, 0);
  vs_kick(q, VSER_CTRL_TX_QID);
  uint32_t uid = 0, ulen = 0;
  return vs_wait_used(q, &uid, &ulen);
}

static void vs_ctrl_rx_fill_locked(void) {
  struct vser_q *q = &vs_crxq;
  for (int i = 0; i < VSER_CTRL_RX_BUFS; i++) {
    q->desc[i].addr = kimg_pa(vs_ctrl_rx_buf[i]);
    q->desc[i].len = VSER_CTRL_RX_BUFSZ;
    q->desc[i].flags = VSER_D_WRITE;
    q->desc[i].next = 0;
    vs_push_avail(q, (uint16_t)i);
  }
  vs_kick(q, VSER_CTRL_RX_QID);
}

static void vs_port_rx_fill_locked(void) {
  struct vser_q *q = &vs_prxq;
  for (int i = 0; i < VSER_RX_BUFS; i++) {
    q->desc[i].addr = kimg_pa(vs_port_rx_buf[i]);
    q->desc[i].len = VSER_RX_BUFSZ;
    q->desc[i].flags = VSER_D_WRITE;
    q->desc[i].next = 0;
    vs_push_avail(q, (uint16_t)i);
  }
  vs_kick(q, VSER_PORT_RX_QID);
}

static void vs_ctrl_handle_locked(const uint8_t *buf, uint32_t len) {
  if (len < 8) return;
  uint32_t pid = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
                 ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
  uint16_t ev = (uint16_t)(buf[4] | ((uint16_t)buf[5] << 8));
  uint16_t val = (uint16_t)(buf[6] | ((uint16_t)buf[7] << 8));
  if (ev == VSER_EV_PORT_ADD) {
    if (pid == VSER_PORT_ID && !vs_port_added) {
      vs_port_added = 1;
      vs_port_rx_fill_locked();
      (void)vs_ctrl_send_locked(VSER_PORT_ID, VSER_EV_PORT_READY, 1);
    }
  } else if (ev == VSER_EV_PORT_REMOVE) {
    if (pid == VSER_PORT_ID) vs_port_added = 0;
  } else if (ev == VSER_EV_PORT_OPEN) {
    if (pid == VSER_PORT_ID) vs_host_connected = val ? 1 : 0;
  } else if (ev == VSER_EV_PORT_NAME) {
    if (pid == VSER_PORT_ID && len > 8) {
      uint32_t n = len - 8;
      if (n >= VSER_NAME_MAX) n = VSER_NAME_MAX - 1;
      for (uint32_t i = 0; i < n; i++) vs_port_name[i] = (char)buf[8 + i];
      vs_port_name[n] = '\0';
      vs_port_named = 1;
    }
  }
}

static void vs_ctrl_poll_locked(void) {
  if (!vs_ready) return;
  struct vser_q *q = &vs_crxq;
  uint32_t id, len;
  int reposted = 0;
  while (vs_pop_used(q, &id, &len)) {
    if (id < VSER_CTRL_RX_BUFS) {
      vs_ctrl_handle_locked(vs_ctrl_rx_buf[id], len);
      q->desc[id].addr = kimg_pa(vs_ctrl_rx_buf[id]);
      q->desc[id].len = VSER_CTRL_RX_BUFSZ;
      q->desc[id].flags = VSER_D_WRITE;
      q->desc[id].next = 0;
      vs_push_avail(q, (uint16_t)id);
      reposted = 1;
    }
  }
  if (reposted) vs_kick(q, VSER_CTRL_RX_QID);
#ifndef __x86_64__
  if (vs_mmio_base) {
    uint32_t st = vs_mmio_r32(vs_mmio_base, MMIO_INT_STATUS);
    if (st) vs_mmio_w32(vs_mmio_base, MMIO_INT_ACK, st);
  }
#endif
}

/* ---- port data queues --------------------------------------------------- */

static void vs_port_rx_drain_locked(void) {
  if (!vs_ready || !vs_port_added) return;
  struct vser_q *q = &vs_prxq;
  uint32_t id, len;
  int reposted = 0;
  while (vs_pop_used(q, &id, &len)) {
    if (id < VSER_RX_BUFS) {
      uint32_t used = vs_soft_head - vs_soft_tail;
      uint32_t space = VSER_SOFT_RING - used;
      uint32_t take = len;
      if (take > VSER_RX_BUFSZ) take = VSER_RX_BUFSZ;
      if (take > space) take = space; /* overflow: drop the excess */
      for (uint32_t i = 0; i < take; i++) {
        vs_soft[(vs_soft_head + i) % VSER_SOFT_RING] = vs_port_rx_buf[id][i];
      }
      vs_soft_head += take;
      q->desc[id].addr = kimg_pa(vs_port_rx_buf[id]);
      q->desc[id].len = VSER_RX_BUFSZ;
      q->desc[id].flags = VSER_D_WRITE;
      q->desc[id].next = 0;
      vs_push_avail(q, (uint16_t)id);
      reposted = 1;
    }
  }
  if (reposted) vs_kick(q, VSER_PORT_RX_QID);
}

/* ---- transport bring-up ------------------------------------------------- */

#ifdef __x86_64__

struct vs_cap {
  uint8_t kind, bar;
  uint32_t off, len, mult;
};

static int vs_bringup(void) {
  uint32_t cmd = vs_pci_r(vs_bus, vs_slot, 0x04);
  vs_pci_w(vs_bus, vs_slot, 0x04, cmd | 0x2u | 0x4u | 0x400u);
  struct vs_cap caps[12];
  int n = 0, guard = 0;
  uint8_t ptr = (uint8_t)(vs_pci_r(vs_bus, vs_slot, 0x34) & 0xFC);
  while (ptr && guard++ < 64 && n < 12) {
    uint32_t d0 = vs_pci_r(vs_bus, vs_slot, ptr);
    if ((d0 & 0xFF) == 0x09) {
      uint32_t d1 = vs_pci_r(vs_bus, vs_slot, (uint8_t)(ptr + 4));
      caps[n].kind = (uint8_t)(d0 >> 24);
      caps[n].bar = (uint8_t)d1;
      caps[n].off = vs_pci_r(vs_bus, vs_slot, (uint8_t)(ptr + 8));
      caps[n].len = vs_pci_r(vs_bus, vs_slot, (uint8_t)(ptr + 12));
      caps[n].mult = caps[n].kind == CAP_NOTIFY
                         ? vs_pci_r(vs_bus, vs_slot, (uint8_t)(ptr + 16))
                         : 0;
      n++;
    }
    ptr = (uint8_t)((d0 >> 8) & 0xFC);
  }
  struct vs_cap *cc = 0, *nc = 0, *ic = 0, *dc = 0;
  for (int i = 0; i < n; i++) {
    if (caps[i].kind == CAP_COMMON && !cc) cc = &caps[i];
    else if (caps[i].kind == CAP_NOTIFY && !nc) nc = &caps[i];
    else if (caps[i].kind == CAP_ISR && !ic) ic = &caps[i];
    else if (caps[i].kind == CAP_DEVICE && !dc) dc = &caps[i];
  }
  if (!cc || !nc || !ic || !dc) return -1;
  if (cc->bar != nc->bar || cc->bar != ic->bar || cc->bar != dc->bar) return -1;
  uint64_t bar = vs_bar_phys(cc->bar);
  if (bar < 0x100000) return -1;
  uint64_t span = 0;
  struct vs_cap *all[4] = {cc, nc, ic, dc};
  for (int i = 0; i < 4; i++)
    if ((uint64_t)all[i]->off + all[i]->len > span)
      span = (uint64_t)all[i]->off + all[i]->len;
  volatile uint8_t *base = (volatile uint8_t *)ioremap(bar, span);
  if (!base) return -1;
  vs_cc = base + cc->off;
  vs_notify = base + nc->off;
  vs_isr = base + ic->off;
  (void)vs_isr;
  vs_devcfg = base + dc->off;
  vs_notify_mult = nc->mult ? nc->mult : 4;

  cc_w8(CC_STATUS, 0);
  for (int g = 0; cc_r8(CC_STATUS) != 0; g++) {
    arch_memory_barrier();
    if (g > 1000000) return -1;
  }
  cc_w8(CC_STATUS, VSER_ST_ACK);
  cc_w8(CC_STATUS, VSER_ST_ACK | VSER_ST_DRIVER);
  cc_w32(CC_DEV_FEAT_SEL, 1);
  uint32_t fhi = cc_r32(CC_DEV_FEAT);
  if (!(fhi & 1u)) return -1; /* VIRTIO_F_VERSION_1 */
  cc_w32(CC_DEV_FEAT_SEL, 0);
  uint32_t flo = cc_r32(CC_DEV_FEAT);
  if (!(flo & 2u)) return -1; /* VIRTIO_CONSOLE_F_MULTIPORT */
  cc_w32(CC_DRV_FEAT_SEL, 0);
  cc_w32(CC_DRV_FEAT, 2u);
  cc_w32(CC_DRV_FEAT_SEL, 1);
  cc_w32(CC_DRV_FEAT, 1u);
  cc_w8(CC_STATUS, VSER_ST_ACK | VSER_ST_DRIVER | VSER_ST_FEATURES_OK);
  arch_memory_barrier();
  if (!(cc_r8(CC_STATUS) & VSER_ST_FEATURES_OK)) return -1;

  vs_max_ports = *(volatile uint32_t *)(vs_devcfg + 4);

  if (vs_queue_setup(&vs_crxq, VSER_CTRL_RX_QID) != 0) return -1;
  if (vs_queue_setup(&vs_ctxq, VSER_CTRL_TX_QID) != 0) return -1;
  if (vs_queue_setup(&vs_prxq, VSER_PORT_RX_QID) != 0) return -1;
  if (vs_queue_setup(&vs_ptxq, VSER_PORT_TX_QID) != 0) return -1;

  cc_w8(CC_STATUS, VSER_ST_ACK | VSER_ST_DRIVER | VSER_ST_FEATURES_OK |
                       VSER_ST_DRIVER_OK);
  arch_memory_barrier();
  vs_ready = 1;

  uart_puts("[VSER] virtio-serial 1af4:");
  uart_print_hex((vs_pci_r(vs_bus, vs_slot, 0) >> 16) & 0xFFFF);
  uart_puts(" bus=");
  print_int((int)vs_bus);
  uart_puts(" slot=");
  print_int((int)vs_slot);
  uart_puts(" max_ports=");
  print_int((int)vs_max_ports);
  uart_puts("\n");
  return 0;
}

int virtio_serial_init(void) {
  if (vs_initialised) return vs_ready ? 0 : -1;
  vs_initialised = 1;
  ylock_init(&vs_lock);
  uint8_t found_bus = 0, found_slot = 0;
  int found = 0;
  for (uint32_t bus = 0; bus < 256 && !found; bus++) {
    for (uint32_t slot = 0; slot < 32; slot++) {
      uint32_t id = vs_pci_r((uint8_t)bus, (uint8_t)slot, 0);
      if ((id & 0xFFFF) != VS_PCI_VENDOR) continue;
      uint16_t dev = (uint16_t)(id >> 16);
      if (dev != VS_PCI_DEVID_LEGACY && dev != VS_PCI_DEVID_MODERN) continue;
      found_bus = (uint8_t)bus;
      found_slot = (uint8_t)slot;
      found = 1;
      break;
    }
  }
  if (!found) return -1; /* no virtio-serial: silent, the common case */
  vs_bus = found_bus;
  vs_slot = found_slot;
  if (vs_bringup() != 0) {
    uart_puts("[VSER] virtio-serial bring-up failed\n");
    vs_ready = 0;
    return -1;
  }
  return 0;
}

#else /* AArch64 */

static int vs_mmio_bringup(uint32_t slot, uint64_t base, uint32_t ver) {
  vs_mmio_base = base;
  vs_mmio_ver = ver;
  vs_mmio_w32(base, MMIO_STATUS, 0u);
  for (int g = 0; vs_mmio_r32(base, MMIO_STATUS) != 0u; g++) {
    arch_memory_barrier();
    if (g > 1000000) return -1;
  }
  vs_mmio_w32(base, MMIO_STATUS, VSER_ST_ACK);
  vs_mmio_w32(base, MMIO_STATUS, VSER_ST_ACK | VSER_ST_DRIVER);

  if (ver == 1u) {
    vs_mmio_w32(base, MMIO_GUEST_PAGE_SIZE, 4096u);
    uint32_t flo = vs_mmio_r32(base, MMIO_DEV_FEAT);
    if (!(flo & 2u)) return -1;
    vs_mmio_w32(base, MMIO_DRV_FEAT, 2u);
    vs_max_ports = vs_mmio_r32(base, MMIO_CONFIG + 4u);
  } else {
    vs_mmio_w32(base, MMIO_DEV_FEAT_SEL, 1u);
    uint32_t fhi = vs_mmio_r32(base, MMIO_DEV_FEAT);
    if (!(fhi & 1u)) return -1;
    vs_mmio_w32(base, MMIO_DEV_FEAT_SEL, 0u);
    uint32_t flo = vs_mmio_r32(base, MMIO_DEV_FEAT);
    if (!(flo & 2u)) return -1;
    vs_mmio_w32(base, MMIO_DRV_FEAT_SEL, 0u);
    vs_mmio_w32(base, MMIO_DRV_FEAT, 2u);
    vs_mmio_w32(base, MMIO_DRV_FEAT_SEL, 1u);
    vs_mmio_w32(base, MMIO_DRV_FEAT, 1u);
    vs_mmio_w32(base, MMIO_STATUS,
                VSER_ST_ACK | VSER_ST_DRIVER | VSER_ST_FEATURES_OK);
    arch_memory_barrier();
    if (!(vs_mmio_r32(base, MMIO_STATUS) & VSER_ST_FEATURES_OK)) return -1;
    vs_max_ports = vs_mmio_r32(base, MMIO_CONFIG + 4u);
  }

  if (vs_queue_setup(&vs_crxq, VSER_CTRL_RX_QID) != 0) return -1;
  if (vs_queue_setup(&vs_ctxq, VSER_CTRL_TX_QID) != 0) return -1;
  if (vs_queue_setup(&vs_prxq, VSER_PORT_RX_QID) != 0) return -1;
  if (vs_queue_setup(&vs_ptxq, VSER_PORT_TX_QID) != 0) return -1;

  uint32_t ok_st = (ver == 1u)
                       ? (VSER_ST_ACK | VSER_ST_DRIVER | VSER_ST_DRIVER_OK)
                       : (VSER_ST_ACK | VSER_ST_DRIVER | VSER_ST_FEATURES_OK |
                          VSER_ST_DRIVER_OK);
  vs_mmio_w32(base, MMIO_STATUS, ok_st);
  arch_memory_barrier();
  vs_ready = 1;

  uart_puts("[VSER] virtio-serial-mmio v");
  print_int((int)ver);
  uart_puts(" slot=");
  print_int((int)slot);
  uart_puts(" base=");
  uart_print_hex(base);
  uart_puts(" max_ports=");
  print_int((int)vs_max_ports);
  uart_puts("\n");
  return 0;
}

int virtio_serial_init(void) {
  if (vs_initialised) return vs_ready ? 0 : -1;
  vs_initialised = 1;
  ylock_init(&vs_lock);
  for (uint32_t slot = 0; slot < 32u; slot++) {
    uint64_t base = VSER_MMIO_BASE(slot);
    if (vs_mmio_r32(base, MMIO_MAGIC) != VSER_MMIO_MAGIC) continue;
    if (vs_mmio_r32(base, MMIO_DEVICE_ID) != VSER_MMIO_DEV_CONSOLE) continue;
    uint32_t ver = vs_mmio_r32(base, MMIO_VERSION);
    if (ver != 1u && ver != 2u) continue;
    if (vs_mmio_bringup(slot, base, ver) == 0) return 0;
    uart_puts("[VSER] virtio-serial-mmio bring-up failed\n");
    vs_ready = 0;
    vs_mmio_base = 0;
    return -1;
  }
  return -1;
}

#endif

/* ---- handshake + userland API ------------------------------------------- */

int virtio_serial_present(void) {
  return vs_ready && vs_port_named && vs_port_name[0] != '\0';
}

int virtio_serial_has_port(const char *name) {
  if (!vs_ready || !vs_port_named || !name) return 0;
  int i = 0;
  for (; name[i] && vs_port_name[i]; i++)
    if (name[i] != vs_port_name[i]) return 0;
  return name[i] == '\0' && vs_port_name[i] == '\0';
}

void virtio_serial_poll(void) {
  if (!vs_ready) return;
  ylock_acquire(&vs_lock);
  vs_ctrl_poll_locked();
  vs_port_rx_drain_locked();
  ylock_release(&vs_lock);
}

int virtio_serial_port_open(const char *name) {
  if (!vs_ready || !vs_port_named || !virtio_serial_has_port(name)) return -ENOENT;
  ylock_acquire(&vs_lock);
  if (vs_port_opened) {
    ylock_release(&vs_lock);
    return -EBUSY;
  }
  int r = vs_ctrl_send_locked(VSER_PORT_ID, VSER_EV_PORT_OPEN, 1);
  if (r == 0) vs_port_opened = 1;
  ylock_release(&vs_lock);
  return r == 0 ? VSER_PORT_ID : r;
}

int virtio_serial_port_release(int port_id) {
  if (port_id != VSER_PORT_ID) return -EINVAL;
  ylock_acquire(&vs_lock);
  if (vs_port_opened) {
    (void)vs_ctrl_send_locked(VSER_PORT_ID, VSER_EV_PORT_OPEN, 0);
    vs_port_opened = 0;
  }
  ylock_release(&vs_lock);
  return 0;
}

int virtio_serial_port_readable(int port_id) {
  if (port_id != VSER_PORT_ID || !vs_ready) return 0;
  ylock_acquire(&vs_lock);
  vs_ctrl_poll_locked();
  vs_port_rx_drain_locked();
  int ready = vs_soft_head != vs_soft_tail;
  ylock_release(&vs_lock);
  return ready;
}

int virtio_serial_port_read(int port_id, void *buf, int size) {
  if (port_id != VSER_PORT_ID || !vs_ready) return -ENODEV;
  if (size <= 0) return 0;
  ylock_acquire(&vs_lock);
  vs_ctrl_poll_locked();
  vs_port_rx_drain_locked();
  uint32_t avail = vs_soft_head - vs_soft_tail;
  if (avail == 0) {
    ylock_release(&vs_lock);
    return -EAGAIN;
  }
  uint32_t take = (uint32_t)size;
  if (take > avail) take = avail;
  uint8_t *out = (uint8_t *)buf;
  for (uint32_t i = 0; i < take; i++) {
    out[i] = vs_soft[(vs_soft_tail + i) % VSER_SOFT_RING];
  }
  vs_soft_tail += take;
  ylock_release(&vs_lock);
  return (int)take;
}

int virtio_serial_port_write(int port_id, const void *buf, int size) {
  if (port_id != VSER_PORT_ID || !vs_ready || !vs_port_opened) return -ENODEV;
  if (size <= 0) return 0;
  const uint8_t *in = (const uint8_t *)buf;
  int done = 0;
  ylock_acquire(&vs_lock);
  struct vser_q *q = &vs_ptxq;
  while (done < size) {
    int chunk = size - done;
    if (chunk > VSER_TX_CHUNK) chunk = VSER_TX_CHUNK;
    for (int i = 0; i < chunk; i++) vs_tx_buf[i] = in[done + i];
    q->desc[0].addr = kimg_pa(vs_tx_buf);
    q->desc[0].len = (uint32_t)chunk;
    q->desc[0].flags = 0;
    q->desc[0].next = 0;
    vs_push_avail(q, 0);
    vs_kick(q, VSER_PORT_TX_QID);
    uint32_t uid = 0, ulen = 0;
    if (vs_wait_used(q, &uid, &ulen) != 0) {
      vs_ctrl_poll_locked();
      ylock_release(&vs_lock);
      return done > 0 ? done : -EIO;
    }
    done += chunk;
    vs_ctrl_poll_locked();
  }
  ylock_release(&vs_lock);
  return done;
}

void virtio_serial_port_poll(int port_id, int *r, int *w, int *e) {
  if (r) *r = 0;
  if (w) *w = 0;
  if (e) *e = 0;
  if (port_id != VSER_PORT_ID || !vs_ready) {
    if (e) *e = 1;
    return;
  }
  ylock_acquire(&vs_lock);
  vs_ctrl_poll_locked();
  vs_port_rx_drain_locked();
  if (r && vs_soft_head != vs_soft_tail) *r = 1;
  if (w && vs_port_opened) *w = 1;
  ylock_release(&vs_lock);
}

/* Boot bring-up after the device is up: DEVICE_READY, then poll the control
 * queue until the host has sent PORT_NAME (or a short timeout expires). */
void virtio_serial_handshake(void) {
  if (!vs_ready) return;
  ylock_acquire(&vs_lock);
  vs_ctrl_rx_fill_locked();
  (void)vs_ctrl_send_locked(0xFFFFFFFFu, VSER_EV_DEVICE_READY, 1);
  uint64_t start = timer_get_ms();
  while (!vs_port_named && timer_get_ms() - start < 1000ull) {
    vs_ctrl_poll_locked();
    for (int i = 0; i < 100; i++) vs_spin_hint();
  }
  ylock_release(&vs_lock);
  if (vs_port_named) {
    uart_puts("[VSER] port id=1 name=");
    uart_puts(vs_port_name);
    uart_puts(" host_connected=");
    print_int(vs_host_connected);
    uart_puts("\n");
  } else {
    uart_puts("[VSER] no named virtio-serial port\n");
  }
}
