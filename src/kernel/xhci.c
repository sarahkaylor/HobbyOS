#include "xhci.h"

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

#define XHCI_MAX_CTRLS  4
#define XHCI_MAX_DEVS   16
#define XHCI_RING_TRBS  256u
#define XHCI_BOUNCE_PAGES 16u /* 64 KiB = 128 sectors */

/* TRB types */
#define TRB_TYPE_NORMAL         1u
#define TRB_TYPE_SETUP          2u
#define TRB_TYPE_DATA           3u
#define TRB_TYPE_STATUS         4u
#define TRB_TYPE_LINK           6u
#define TRB_TYPE_ENABLE_SLOT    9u
#define TRB_TYPE_DISABLE_SLOT   10u
#define TRB_TYPE_ADDRESS_DEV    11u
#define TRB_TYPE_CONFIGURE_EP   12u
#define TRB_TYPE_EVAL_CTX       13u
#define TRB_TYPE_TRANSFER_EVT   32u
#define TRB_TYPE_CMD_COMPLETE   33u
#define TRB_TYPE_PORT_CHANGE    34u

/* Completion codes */
#define TRB_CC_SUCCESS          1u
#define TRB_CC_SHORT_PACKET     13u

/* USB PORTSC bits */
#define PORTSC_CCS  (1u << 0)
#define PORTSC_PED  (1u << 1)
#define PORTSC_PR   (1u << 4)
#define PORTSC_PP   (1u << 9)
#define PORTSC_CSC  (1u << 17)
#define PORTSC_PEC  (1u << 18)
#define PORTSC_WRC  (1u << 19)
#define PORTSC_OCC  (1u << 20)
#define PORTSC_PRC  (1u << 21)
#define PORTSC_PLC  (1u << 22)
#define PORTSC_CEC  (1u << 23)
#define PORTSC_W1C_MASK (PORTSC_CSC | PORTSC_PEC | PORTSC_WRC | PORTSC_OCC | \
                         PORTSC_PRC | PORTSC_PLC | PORTSC_CEC)

struct xhci_trb {
  uint64_t param;
  uint32_t status;
  uint32_t control;
} __attribute__((packed));

struct xhci_erst_entry {
  uint64_t ring_base;
  uint32_t ring_size;
  uint32_t rsvd;
} __attribute__((packed));

struct xhci_ring {
  struct xhci_trb *trbs;
  uint64_t pa;
  uint32_t enq;
  uint32_t pcs;
};

struct xhci_ctrl {
  int active;
  volatile uint8_t *cap;
  volatile uint8_t *op;
  volatile uint8_t *rt;
  volatile uint32_t *db;
  uint32_t csz;         /* 0 => 32B contexts, 1 => 64B contexts */
  uint32_t max_slots;
  uint32_t max_ports;
  uint64_t *dcbaa_va;
  uint64_t dcbaa_pa;
  struct xhci_ring cmd_ring;
  struct xhci_trb *evt_va;
  uint64_t evt_pa;
  uint32_t evt_deq;
  uint32_t evt_ccs;
  uint64_t scratch_arr_pa;
  spinlock_t lock;
};

struct xhci_msc_dev {
  int active;
  struct xhci_ctrl *ctrl;
  uint32_t slot_id;
  uint32_t port_num;
  uint32_t speed;
  uint8_t ep_in_dci;
  uint8_t ep_out_dci;
  uint16_t ep_in_mps;
  uint16_t ep_out_mps;
  uint8_t config_val;
  uint8_t iface_num;
  uint64_t out_ctx_pa;
  uint8_t *out_ctx_va;
  uint64_t in_ctx_pa;
  uint8_t *in_ctx_va;
  struct xhci_ring ep0_ring;
  struct xhci_ring in_ring;
  struct xhci_ring out_ring;
  uint64_t ctrl_buf_pa;
  uint8_t *ctrl_buf_va;
  uint64_t bounce_pa;
  uint8_t *bounce_va;
  uint32_t bounce_pages;
  uint64_t sectors;
  uint32_t cbw_tag;
  char model[48];
};

static struct xhci_ctrl g_xhci_ctrls[XHCI_MAX_CTRLS];
static int g_xhci_ctrl_count = 0;
static struct xhci_msc_dev g_xhci_devs[XHCI_MAX_DEVS];
static int g_xhci_dev_count = 0;

static inline void xhci_outl(uint16_t port, uint32_t val) {
  __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint32_t xhci_inl(uint16_t port) {
  uint32_t ret;
  __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
  return ret;
}

static uint32_t xhci_pci_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
  uint32_t addr = ((uint32_t)1 << 31) | ((uint32_t)bus << 16) |
                  ((uint32_t)slot << 11) | ((uint32_t)func << 8) | (off & 0xFCu);
  xhci_outl(0x0CF8, addr);
  return xhci_inl(0x0CFC);
}

static void xhci_pci_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t val) {
  uint32_t addr = ((uint32_t)1 << 31) | ((uint32_t)bus << 16) |
                  ((uint32_t)slot << 11) | ((uint32_t)func << 8) | (off & 0xFCu);
  xhci_outl(0x0CF8, addr);
  xhci_outl(0x0CFC, val);
}

static inline uint32_t xhci_rd32(volatile uint8_t *base, uint32_t off) {
  return *(volatile uint32_t *)(base + off);
}

static inline void xhci_wr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
  *(volatile uint32_t *)(base + off) = v;
}

static inline void xhci_wr64(volatile uint8_t *base, uint32_t off, uint64_t v) {
  xhci_wr32(base, off, (uint32_t)(v & 0xFFFFFFFFu));
  xhci_wr32(base, off + 4u, (uint32_t)(v >> 32));
}

static void xhci_zero(void *dst, size_t n) {
  uint8_t *p = (uint8_t *)dst;
  for (size_t i = 0; i < n; i++) p[i] = 0;
}

static void xhci_copy(void *dst, const void *src, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static void xhci_delay_ms(uint32_t ms) {
  uint64_t t0 = timer_get_ms();
  for (uint32_t i = 0; i < ms * 200000u; i++) {
    if ((i & 0x3FFu) == 0 && (timer_get_ms() - t0) >= ms) break;
    __asm__ volatile("pause");
  }
}

static int xhci_ring_init(struct xhci_ring *r) {
  uint64_t pa = frame_alloc_zeroed();
  if (!pa) return -1;
  r->pa = pa;
  r->trbs = (struct xhci_trb *)phys_to_virt(pa);
  r->enq = 0;
  r->pcs = 1;
  /* Link TRB at slot 255 */
  r->trbs[XHCI_RING_TRBS - 1u].param = pa;
  r->trbs[XHCI_RING_TRBS - 1u].status = 0;
  r->trbs[XHCI_RING_TRBS - 1u].control = (TRB_TYPE_LINK << 10) | (1u << 1) | 1u;
  return 0;
}

static void xhci_ring_push(struct xhci_ring *r, uint64_t param,
                           uint32_t status, uint32_t ctrl_no_cycle) {
  struct xhci_trb *t = &r->trbs[r->enq];
  t->param = param;
  t->status = status;
  __asm__ volatile("sfence" ::: "memory");
  t->control = (ctrl_no_cycle & ~1u) | (r->pcs & 1u);

  r->enq++;
  if (r->enq >= XHCI_RING_TRBS - 1u) {
    struct xhci_trb *link = &r->trbs[XHCI_RING_TRBS - 1u];
    link->param = r->pa;
    link->status = 0;
    link->control = (TRB_TYPE_LINK << 10) | (1u << 1) | (r->pcs & 1u);
    r->enq = 0;
    r->pcs ^= 1u;
  }
}

static int xhci_poll_event(struct xhci_ctrl *c, uint32_t want_type,
                           uint32_t want_slot, uint32_t want_ep,
                           struct xhci_trb *out_evt, uint32_t timeout_ms) {
  volatile uint8_t *ir0 = c->rt + 0x20u;
  uint64_t t0 = timer_get_ms();
  for (uint32_t iter = 0; iter < 50000000u; iter++) {
    __asm__ volatile("lfence" ::: "memory");
    volatile struct xhci_trb *e = &c->evt_va[c->evt_deq];
    uint32_t ctrl = e->control;
    if ((ctrl & 1u) == c->evt_ccs) {
      struct xhci_trb copy;
      copy.param = e->param;
      copy.status = e->status;
      copy.control = ctrl;

      c->evt_deq++;
      if (c->evt_deq >= XHCI_RING_TRBS) {
        c->evt_deq = 0;
        c->evt_ccs ^= 1u;
      }
      uint64_t erdp = c->evt_pa + (uint64_t)c->evt_deq * sizeof(struct xhci_trb);
      xhci_wr64(ir0, 0x18u, erdp | (1ULL << 3));

      uint32_t etype = (copy.control >> 10) & 0x3Fu;
      uint32_t eslot = (copy.control >> 24) & 0xFFu;
      uint32_t eep = (copy.control >> 16) & 0x1Fu;

      if (etype == want_type) {
        if (want_slot == 0 || eslot == want_slot) {
          if (want_ep == 0 || eep == want_ep) {
            if (out_evt) *out_evt = copy;
            return 0;
          }
        }
      }
      /* Ignore unrelated events (e.g., port status change) and keep polling */
      continue;
    }
    if ((iter & 0x3FFu) == 0 && (timer_get_ms() - t0) >= timeout_ms) break;
    __asm__ volatile("pause");
  }
  return -1;
}

static int xhci_cmd(struct xhci_ctrl *c, uint64_t param, uint32_t ctrl_no_cycle,
                    struct xhci_trb *out_evt) {
  xhci_ring_push(&c->cmd_ring, param, 0, ctrl_no_cycle);
  __asm__ volatile("mfence" ::: "memory");
  c->db[0] = 0;
  struct xhci_trb evt;
  if (xhci_poll_event(c, TRB_TYPE_CMD_COMPLETE, 0, 0, &evt, 1500u) != 0)
    return -1;
  uint32_t cc = (evt.status >> 24) & 0xFFu;
  if (out_evt) *out_evt = evt;
  return (cc == TRB_CC_SUCCESS) ? 0 : -1;
}

static uint32_t *xhci_ctx_ptr(struct xhci_ctrl *c, uint8_t *base, uint32_t idx) {
  uint32_t stride = c->csz ? 64u : 32u;
  return (uint32_t *)(base + (size_t)idx * stride);
}

static int xhci_ctrl_xfer(struct xhci_msc_dev *d, uint8_t bmReq, uint8_t bReq,
                          uint16_t wVal, uint16_t wIdx, uint16_t wLen,
                          void *buf) {
  struct xhci_ctrl *c = d->ctrl;
  int dir_in = (bmReq & 0x80u) != 0;
  uint32_t trt = (wLen == 0) ? 0u : (dir_in ? 3u : 2u);

  if (wLen > 0 && !dir_in && buf) {
    xhci_copy(d->ctrl_buf_va, buf, wLen);
  }

  uint64_t setup_pkt = (uint64_t)bmReq | ((uint64_t)bReq << 8) |
                       ((uint64_t)wVal << 16) | ((uint64_t)wIdx << 32) |
                       ((uint64_t)wLen << 48);
  xhci_ring_push(&d->ep0_ring, setup_pkt, 8u,
                 (TRB_TYPE_SETUP << 10) | (1u << 6) | (trt << 16));

  if (wLen > 0) {
    xhci_ring_push(&d->ep0_ring, d->ctrl_buf_pa, (uint32_t)wLen,
                   (TRB_TYPE_DATA << 10) | (dir_in ? (1u << 16) : 0u));
  }

  uint32_t status_dir = (wLen > 0 && dir_in) ? 0u : (1u << 16);
  xhci_ring_push(&d->ep0_ring, 0, 0,
                 (TRB_TYPE_STATUS << 10) | (1u << 5) | status_dir);

  __asm__ volatile("mfence" ::: "memory");
  c->db[d->slot_id] = 1u; /* DCI 1 = EP0 */

  struct xhci_trb evt;
  if (xhci_poll_event(c, TRB_TYPE_TRANSFER_EVT, d->slot_id, 1u, &evt, 1500u) != 0)
    return -1;
  uint32_t cc = (evt.status >> 24) & 0xFFu;
  if (cc != TRB_CC_SUCCESS && cc != TRB_CC_SHORT_PACKET) return -1;

  if (wLen > 0 && dir_in && buf) {
    xhci_copy(buf, d->ctrl_buf_va, wLen);
  }
  return 0;
}

static int xhci_bulk_xfer(struct xhci_msc_dev *d, int is_in, uint64_t data_pa,
                          uint32_t len, uint32_t timeout_ms) {
  struct xhci_ctrl *c = d->ctrl;
  struct xhci_ring *r = is_in ? &d->in_ring : &d->out_ring;
  uint8_t dci = is_in ? d->ep_in_dci : d->ep_out_dci;

  uint32_t ctrl = (TRB_TYPE_NORMAL << 10) | (1u << 5) | (is_in ? (1u << 2) : 0u);
  xhci_ring_push(r, data_pa, len, ctrl);
  __asm__ volatile("mfence" ::: "memory");
  c->db[d->slot_id] = (uint32_t)dci;

  struct xhci_trb evt;
  if (xhci_poll_event(c, TRB_TYPE_TRANSFER_EVT, d->slot_id, dci, &evt, timeout_ms) != 0)
    return -1;
  uint32_t cc = (evt.status >> 24) & 0xFFu;
  return (cc == TRB_CC_SUCCESS || cc == TRB_CC_SHORT_PACKET) ? 0 : -1;
}

/* USB Mass Storage Bulk-Only Transport (CBW / CSW) */
static int xhci_bot_scsi(struct xhci_msc_dev *d, const uint8_t *cdb,
                         uint8_t cdb_len, int dir_in, uint64_t data_pa,
                         uint32_t data_len, uint8_t *csw_status) {
  uint8_t *cbw = d->ctrl_buf_va;
  xhci_zero(cbw, 31u);
  uint32_t tag = ++d->cbw_tag;
  /* Signature "USBC" = 0x43425355 */
  cbw[0] = 0x55; cbw[1] = 0x53; cbw[2] = 0x42; cbw[3] = 0x43;
  cbw[4] = (uint8_t)(tag & 0xFFu);
  cbw[5] = (uint8_t)((tag >> 8) & 0xFFu);
  cbw[6] = (uint8_t)((tag >> 16) & 0xFFu);
  cbw[7] = (uint8_t)((tag >> 24) & 0xFFu);
  cbw[8] = (uint8_t)(data_len & 0xFFu);
  cbw[9] = (uint8_t)((data_len >> 8) & 0xFFu);
  cbw[10] = (uint8_t)((data_len >> 16) & 0xFFu);
  cbw[11] = (uint8_t)((data_len >> 24) & 0xFFu);
  cbw[12] = (data_len > 0 && dir_in) ? 0x80u : 0x00u;
  cbw[13] = 0u; /* LUN 0 */
  cbw[14] = cdb_len;
  for (uint8_t i = 0; i < cdb_len && i < 16u; i++) cbw[15u + i] = cdb[i];

  if (xhci_bulk_xfer(d, 0, d->ctrl_buf_pa, 31u, 2000u) != 0) return -1;

  if (data_len > 0) {
    if (xhci_bulk_xfer(d, dir_in, data_pa, data_len, 5000u) != 0) return -1;
  }

  uint8_t *csw = d->ctrl_buf_va + 64u;
  uint64_t csw_pa = d->ctrl_buf_pa + 64u;
  xhci_zero(csw, 13u);
  if (xhci_bulk_xfer(d, 1, csw_pa, 13u, 2000u) != 0) return -1;

  /* Verify CSW signature "USBS" = 0x53425355 */
  if (csw[0] != 0x55 || csw[1] != 0x53 || csw[2] != 0x42 || csw[3] != 0x53)
    return -1;
  if (csw_status) *csw_status = csw[12];
  return (csw[12] == 0) ? 0 : -1;
}

static void xhci_request_sense(struct xhci_msc_dev *d) {
  uint8_t cdb[6] = {0x03, 0, 0, 0, 18, 0};
  uint8_t st = 0;
  (void)xhci_bot_scsi(d, cdb, 6, 1, d->bounce_pa, 18u, &st);
}

static int xhci_blk_read(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  struct xhci_msc_dev *d = (struct xhci_msc_dev *)ctx;
  if (!d || !d->active || !buf || count == 0) return -1;
  if (sector >= d->sectors || (uint64_t)count > d->sectors - sector) return -1;

  uint64_t fl = spinlock_acquire_irqsave(&d->ctrl->lock);
  uint32_t max_secs = d->bounce_pages * 8u;
  uint8_t *dst = (uint8_t *)buf;
  uint32_t done = 0;
  int res = 0;
  while (done < count) {
    uint32_t n = count - done;
    if (n > max_secs) n = max_secs;
    uint64_t lba = sector + done;
    uint8_t cdb[10];
    xhci_zero(cdb, sizeof(cdb));
    cdb[0] = 0x28u; /* READ(10) */
    cdb[2] = (uint8_t)((lba >> 24) & 0xFFu);
    cdb[3] = (uint8_t)((lba >> 16) & 0xFFu);
    cdb[4] = (uint8_t)((lba >> 8) & 0xFFu);
    cdb[5] = (uint8_t)(lba & 0xFFu);
    cdb[7] = (uint8_t)((n >> 8) & 0xFFu);
    cdb[8] = (uint8_t)(n & 0xFFu);

    uint8_t st = 0;
    if (xhci_bot_scsi(d, cdb, 10, 1, d->bounce_pa, n * 512u, &st) != 0) {
      xhci_request_sense(d);
      if (xhci_bot_scsi(d, cdb, 10, 1, d->bounce_pa, n * 512u, &st) != 0) {
        res = -1;
        break;
      }
    }
    xhci_copy(dst + (size_t)done * 512u, d->bounce_va, (size_t)n * 512u);
    done += n;
  }
  spinlock_release_irqrestore(&d->ctrl->lock, fl);
  return res;
}

static int xhci_blk_write(void *ctx, uint64_t sector, const void *buf, uint32_t count) {
  struct xhci_msc_dev *d = (struct xhci_msc_dev *)ctx;
  if (!d || !d->active || !buf || count == 0) return -1;
  if (sector >= d->sectors || (uint64_t)count > d->sectors - sector) return -1;

  uint64_t fl = spinlock_acquire_irqsave(&d->ctrl->lock);
  uint32_t max_secs = d->bounce_pages * 8u;
  const uint8_t *src = (const uint8_t *)buf;
  uint32_t done = 0;
  int res = 0;
  while (done < count) {
    uint32_t n = count - done;
    if (n > max_secs) n = max_secs;
    uint64_t lba = sector + done;
    xhci_copy(d->bounce_va, src + (size_t)done * 512u, (size_t)n * 512u);

    uint8_t cdb[10];
    xhci_zero(cdb, sizeof(cdb));
    cdb[0] = 0x2Au; /* WRITE(10) */
    cdb[2] = (uint8_t)((lba >> 24) & 0xFFu);
    cdb[3] = (uint8_t)((lba >> 16) & 0xFFu);
    cdb[4] = (uint8_t)((lba >> 8) & 0xFFu);
    cdb[5] = (uint8_t)(lba & 0xFFu);
    cdb[7] = (uint8_t)((n >> 8) & 0xFFu);
    cdb[8] = (uint8_t)(n & 0xFFu);

    uint8_t st = 0;
    if (xhci_bot_scsi(d, cdb, 10, 0, d->bounce_pa, n * 512u, &st) != 0) {
      xhci_request_sense(d);
      if (xhci_bot_scsi(d, cdb, 10, 0, d->bounce_pa, n * 512u, &st) != 0) {
        res = -1;
        break;
      }
    }
    done += n;
  }
  spinlock_release_irqrestore(&d->ctrl->lock, fl);
  return res;
}

static const struct blkdev_ops g_xhci_ops = {
  xhci_blk_read,
  xhci_blk_write
};

static uint16_t xhci_default_ep0_mps(uint32_t speed) {
  if (speed >= 4u) return 512u;
  if (speed == 3u) return 64u;
  return 8u;
}

static void xhci_probe_port(struct xhci_ctrl *c, uint32_t port_num) {
  if (g_xhci_dev_count >= XHCI_MAX_DEVS) return;
  uint32_t port_off = 0x400u + (port_num - 1u) * 0x10u;
  uint32_t portsc = xhci_rd32(c->op, port_off);
  if (!(portsc & PORTSC_CCS)) return;

  /* Reset port if not already enabled (needed for USB2; harmless/warm on USB3 if !PED) */
  if (!(portsc & PORTSC_PED)) {
    uint32_t wr = (portsc & ~PORTSC_W1C_MASK) | PORTSC_PP | PORTSC_PR;
    xhci_wr32(c->op, port_off, wr);
    uint64_t t0 = timer_get_ms();
    for (uint32_t i = 0; i < 2000000u; i++) {
      portsc = xhci_rd32(c->op, port_off);
      if (portsc & PORTSC_PRC) break;
      if ((i & 0x3FFu) == 0 && (timer_get_ms() - t0) > 250u) break;
      __asm__ volatile("pause");
    }
    xhci_wr32(c->op, port_off, (portsc & ~PORTSC_W1C_MASK) | PORTSC_W1C_MASK);
    portsc = xhci_rd32(c->op, port_off);
  } else {
    xhci_wr32(c->op, port_off, (portsc & ~PORTSC_W1C_MASK) | PORTSC_W1C_MASK);
  }

  if (!(portsc & PORTSC_CCS) || !(portsc & PORTSC_PED)) return;
  uint32_t speed = (portsc >> 10) & 0xFu;

  struct xhci_trb evt;
  if (xhci_cmd(c, 0, (TRB_TYPE_ENABLE_SLOT << 10), &evt) != 0) return;
  uint32_t slot_id = (evt.control >> 24) & 0xFFu;
  if (slot_id == 0 || slot_id > c->max_slots) return;

  uint64_t out_ctx_pa = frame_alloc_zeroed();
  uint64_t in_ctx_pa = frame_alloc_zeroed();
  uint64_t ctrl_buf_pa = frame_alloc_zeroed();
  if (!out_ctx_pa || !in_ctx_pa || !ctrl_buf_pa) return;

  struct xhci_msc_dev *d = &g_xhci_devs[g_xhci_dev_count];
  xhci_zero(d, sizeof(*d));
  d->ctrl = c;
  d->slot_id = slot_id;
  d->port_num = port_num;
  d->speed = speed;
  d->out_ctx_pa = out_ctx_pa;
  d->out_ctx_va = (uint8_t *)phys_to_virt(out_ctx_pa);
  d->in_ctx_pa = in_ctx_pa;
  d->in_ctx_va = (uint8_t *)phys_to_virt(in_ctx_pa);
  d->ctrl_buf_pa = ctrl_buf_pa;
  d->ctrl_buf_va = (uint8_t *)phys_to_virt(ctrl_buf_pa);

  if (xhci_ring_init(&d->ep0_ring) != 0) return;

  c->dcbaa_va[slot_id] = out_ctx_pa;
  __asm__ volatile("mfence" ::: "memory");

  uint16_t mps0 = xhci_default_ep0_mps(speed);
  uint32_t *icc = xhci_ctx_ptr(c, d->in_ctx_va, 0);
  uint32_t *sc = xhci_ctx_ptr(c, d->in_ctx_va, 1);
  uint32_t *ep0 = xhci_ctx_ptr(c, d->in_ctx_va, 2);
  icc[1] = 0x3u; /* Add Slot + EP0 */
  sc[0] = (speed << 20) | (1u << 27); /* Context Entries = 1 */
  sc[1] = (port_num << 16);
  ep0[1] = (3u << 1) | (4u << 3) | ((uint32_t)mps0 << 16);
  ep0[2] = (uint32_t)((d->ep0_ring.pa & 0xFFFFFFFFu) | 1u);
  ep0[3] = (uint32_t)(d->ep0_ring.pa >> 32);
  ep0[4] = 8u;

  if (xhci_cmd(c, in_ctx_pa, (TRB_TYPE_ADDRESS_DEV << 10) | (slot_id << 24), &evt) != 0)
    return;

  /* Read Device Descriptor */
  uint8_t dev_desc[18];
  xhci_zero(dev_desc, sizeof(dev_desc));
  if (xhci_ctrl_xfer(d, 0x80u, 0x06u, 0x0100u, 0u, 8u, dev_desc) != 0)
    return;
  uint16_t actual_mps0 = (speed >= 4u) ? (1u << dev_desc[7]) : (uint16_t)dev_desc[7];
  if (actual_mps0 != 0 && actual_mps0 != mps0 && speed < 4u) {
    mps0 = actual_mps0;
    xhci_zero(d->in_ctx_va, 4096u);
    icc = xhci_ctx_ptr(c, d->in_ctx_va, 0);
    ep0 = xhci_ctx_ptr(c, d->in_ctx_va, 2);
    icc[1] = (1u << 1); /* Evaluate EP0 */
    ep0[1] = (3u << 1) | (4u << 3) | ((uint32_t)mps0 << 16);
    (void)xhci_cmd(c, in_ctx_pa, (TRB_TYPE_EVAL_CTX << 10) | (slot_id << 24), &evt);
  }
  (void)xhci_ctrl_xfer(d, 0x80u, 0x06u, 0x0100u, 0u, 18u, dev_desc);

  /* Read Configuration Descriptor */
  uint8_t cfg_hdr[9];
  if (xhci_ctrl_xfer(d, 0x80u, 0x06u, 0x0200u, 0u, 9u, cfg_hdr) != 0)
    return;
  uint16_t tot_len = (uint16_t)cfg_hdr[2] | ((uint16_t)cfg_hdr[3] << 8);
  if (tot_len < 9u || tot_len > 1024u) tot_len = 512u;
  uint8_t cfg_buf[1024];
  xhci_zero(cfg_buf, sizeof(cfg_buf));
  if (xhci_ctrl_xfer(d, 0x80u, 0x06u, 0x0200u, 0u, tot_len, cfg_buf) != 0)
    return;

  d->config_val = cfg_buf[5];
  int found_msc = 0;
  int in_msc_iface = 0;
  uint8_t ep_in_addr = 0, ep_out_addr = 0;
  uint16_t ep_in_mps = 512, ep_out_mps = 512;
  uint8_t ep_in_burst = 0, ep_out_burst = 0;
  uint8_t last_ep_addr = 0;

  uint16_t off = 0;
  while (off + 2u <= tot_len) {
    uint8_t dlen = cfg_buf[off];
    uint8_t dtype = cfg_buf[off + 1u];
    if (dlen < 2u || off + dlen > tot_len) break;
    if (dtype == 4u && dlen >= 9u) { /* Interface */
      uint8_t icls = cfg_buf[off + 5u];
      uint8_t isub = cfg_buf[off + 6u];
      uint8_t ipro = cfg_buf[off + 7u];
      if (icls == 0x08u && isub == 0x06u && ipro == 0x50u) {
        in_msc_iface = 1;
        found_msc = 1;
        d->iface_num = cfg_buf[off + 2u];
      } else {
        in_msc_iface = 0;
      }
    } else if (dtype == 5u && dlen >= 7u && in_msc_iface) { /* Endpoint */
      uint8_t addr = cfg_buf[off + 2u];
      uint8_t attr = cfg_buf[off + 3u];
      uint16_t mps = (uint16_t)cfg_buf[off + 4u] | ((uint16_t)cfg_buf[off + 5u] << 8);
      if ((attr & 3u) == 2u) { /* Bulk */
        if (addr & 0x80u) {
          ep_in_addr = addr;
          ep_in_mps = mps & 0x7FFu;
        } else {
          ep_out_addr = addr;
          ep_out_mps = mps & 0x7FFu;
        }
        last_ep_addr = addr;
      }
    } else if (dtype == 0x30u && dlen >= 6u && in_msc_iface) { /* SS EP Companion */
      uint8_t burst = cfg_buf[off + 2u];
      if (last_ep_addr == ep_in_addr) ep_in_burst = burst;
      else if (last_ep_addr == ep_out_addr) ep_out_burst = burst;
    }
    off += dlen;
  }

  if (!found_msc || !ep_in_addr || !ep_out_addr) return;

  uint8_t in_num = ep_in_addr & 0x0Fu;
  uint8_t out_num = ep_out_addr & 0x0Fu;
  d->ep_in_dci = (uint8_t)(in_num * 2u + 1u);
  d->ep_out_dci = (uint8_t)(out_num * 2u);
  d->ep_in_mps = ep_in_mps ? ep_in_mps : 512u;
  d->ep_out_mps = ep_out_mps ? ep_out_mps : 512u;

  if (xhci_ring_init(&d->in_ring) != 0) return;
  if (xhci_ring_init(&d->out_ring) != 0) return;

  uint32_t bpages = XHCI_BOUNCE_PAGES;
  uint64_t bounce_pa = frame_alloc_contig((int)bpages);
  if (!bounce_pa) {
    bpages = 1u;
    bounce_pa = frame_alloc_zeroed();
    if (!bounce_pa) return;
  }
  d->bounce_pa = bounce_pa;
  d->bounce_va = (uint8_t *)phys_to_virt(bounce_pa);
  d->bounce_pages = bpages;

  /* Configure Endpoint */
  xhci_zero(d->in_ctx_va, 4096u);
  icc = xhci_ctx_ptr(c, d->in_ctx_va, 0);
  sc = xhci_ctx_ptr(c, d->in_ctx_va, 1);
  uint32_t *out_sc = xhci_ctx_ptr(c, d->out_ctx_va, 0);
  uint32_t ctx_stride = c->csz ? 64u : 32u;
  xhci_copy(sc, out_sc, ctx_stride);
  uint8_t max_dci = d->ep_in_dci > d->ep_out_dci ? d->ep_in_dci : d->ep_out_dci;
  sc[0] = (sc[0] & ~(0x1Fu << 27)) | ((uint32_t)max_dci << 27);
  icc[1] = 1u | (1u << d->ep_in_dci) | (1u << d->ep_out_dci);

  uint32_t *ep_in = xhci_ctx_ptr(c, d->in_ctx_va, 1u + d->ep_in_dci);
  ep_in[1] = (3u << 1) | (6u << 3) | ((uint32_t)ep_in_burst << 8) |
             ((uint32_t)d->ep_in_mps << 16);
  ep_in[2] = (uint32_t)((d->in_ring.pa & 0xFFFFFFFFu) | 1u);
  ep_in[3] = (uint32_t)(d->in_ring.pa >> 32);
  ep_in[4] = 512u;

  uint32_t *ep_out = xhci_ctx_ptr(c, d->in_ctx_va, 1u + d->ep_out_dci);
  ep_out[1] = (3u << 1) | (2u << 3) | ((uint32_t)ep_out_burst << 8) |
              ((uint32_t)d->ep_out_mps << 16);
  ep_out[2] = (uint32_t)((d->out_ring.pa & 0xFFFFFFFFu) | 1u);
  ep_out[3] = (uint32_t)(d->out_ring.pa >> 32);
  ep_out[4] = 512u;

  if (xhci_cmd(c, in_ctx_pa, (TRB_TYPE_CONFIGURE_EP << 10) | (slot_id << 24), &evt) != 0)
    return;

  if (xhci_ctrl_xfer(d, 0x00u, 0x09u, (uint16_t)d->config_val, 0u, 0u, NULL) != 0)
    return;

  /* SCSI TEST UNIT READY */
  uint8_t tur[6] = {0x00, 0, 0, 0, 0, 0};
  for (int tries = 0; tries < 5; tries++) {
    uint8_t st = 0;
    if (xhci_bot_scsi(d, tur, 6, 1, 0, 0, &st) == 0) break;
    xhci_request_sense(d);
    xhci_delay_ms(20u);
  }

  /* SCSI INQUIRY (36 bytes) */
  uint8_t inq[6] = {0x12, 0, 0, 0, 36, 0};
  uint8_t st = 0;
  xhci_zero(d->bounce_va, 36u);
  if (xhci_bot_scsi(d, inq, 6, 1, d->bounce_pa, 36u, &st) == 0) {
    int mp = 0;
    for (int i = 8; i < 16 && mp < 46; i++) {
      char ch = (char)d->bounce_va[i];
      if (ch != '\0') d->model[mp++] = ch;
    }
    if (mp > 0 && mp < 46) d->model[mp++] = '_';
    for (int i = 16; i < 32 && mp < 47; i++) {
      char ch = (char)d->bounce_va[i];
      if (ch != '\0') d->model[mp++] = ch;
    }
    d->model[mp] = '\0';
  }
  if (!d->model[0]) {
    const char *fb = "USB_Mass_Storage";
    for (int i = 0; fb[i]; i++) d->model[i] = fb[i];
  }

  /* SCSI READ CAPACITY (10) */
  uint8_t rcap10[10];
  xhci_zero(rcap10, sizeof(rcap10));
  rcap10[0] = 0x25u;
  xhci_zero(d->bounce_va, 8u);
  if (xhci_bot_scsi(d, rcap10, 10, 1, d->bounce_pa, 8u, &st) != 0) {
    xhci_request_sense(d);
    if (xhci_bot_scsi(d, rcap10, 10, 1, d->bounce_pa, 8u, &st) != 0) return;
  }

  uint32_t last_lba = ((uint32_t)d->bounce_va[0] << 24) |
                      ((uint32_t)d->bounce_va[1] << 16) |
                      ((uint32_t)d->bounce_va[2] << 8) |
                      (uint32_t)d->bounce_va[3];
  uint32_t blk_sz = ((uint32_t)d->bounce_va[4] << 24) |
                    ((uint32_t)d->bounce_va[5] << 16) |
                    ((uint32_t)d->bounce_va[6] << 8) |
                    (uint32_t)d->bounce_va[7];
  if (blk_sz != 512u) return;

  uint64_t total_sectors = (uint64_t)last_lba + 1ULL;
  if (last_lba == 0xFFFFFFFFu) {
    uint8_t rcap16[16];
    xhci_zero(rcap16, sizeof(rcap16));
    rcap16[0] = 0x9Eu;
    rcap16[1] = 0x10u;
    rcap16[13] = 32u;
    xhci_zero(d->bounce_va, 32u);
    if (xhci_bot_scsi(d, rcap16, 16, 1, d->bounce_pa, 32u, &st) == 0) {
      uint64_t lba64 = 0;
      for (int i = 0; i < 8; i++) lba64 = (lba64 << 8) | d->bounce_va[i];
      total_sectors = lba64 + 1ULL;
    }
  }
  if (total_sectors == 0) return;

  d->sectors = total_sectors;
  d->active = 1;

  int reg_id = blkdev_register(BLKDEV_BUS_USB, d->model, d->sectors,
                               BLKDEV_SECTOR_SIZE, 1, 0, &g_xhci_ops, d);
  if (reg_id < 0) {
    d->active = 0;
    return;
  }
  g_xhci_dev_count++;

  uart_puts("[xHCI] port ");
  print_int((int)port_num);
  uart_puts(" -> /dev/disk");
  print_int(reg_id);
  uart_puts(" sectors=");
  uart_print_hex(d->sectors);
  uart_puts(" model=");
  uart_puts(blkdev_get(reg_id)->model);
  uart_puts("\n");
}

static void xhci_bios_handoff(volatile uint8_t *base, uint32_t hccparams1) {
  uint32_t xecp = (hccparams1 >> 16) & 0xFFFFu;
  if (xecp == 0) return;
  uint32_t off = xecp * 4u;
  for (int guard = 0; guard < 64 && off < 0x10000u; guard++) {
    uint32_t cap = xhci_rd32(base, off);
    uint8_t cid = (uint8_t)(cap & 0xFFu);
    uint8_t next = (uint8_t)((cap >> 8) & 0xFFu);
    if (cid == 1u) { /* USB Legacy Support */
      if (cap & (1u << 16)) {
        xhci_wr32(base, off, cap | (1u << 24));
        uint64_t t0 = timer_get_ms();
        for (uint32_t i = 0; i < 2000000u; i++) {
          if ((xhci_rd32(base, off) & (1u << 16)) == 0) break;
          if ((i & 0x3FFu) == 0 && (timer_get_ms() - t0) > 500u) break;
          __asm__ volatile("pause");
        }
      }
      xhci_wr32(base, off + 4u, 0u); /* Clear SMI enables */
      break;
    }
    if (next == 0) break;
    off += (uint32_t)next * 4u;
  }
}

static int xhci_setup_ctrl(volatile uint8_t *base) {
  if (g_xhci_ctrl_count >= XHCI_MAX_CTRLS) return -1;
  struct xhci_ctrl *c = &g_xhci_ctrls[g_xhci_ctrl_count];
  xhci_zero(c, sizeof(*c));
  spinlock_init(&c->lock);

  uint32_t cap0 = xhci_rd32(base, 0x00u);
  uint8_t caplen = (uint8_t)(cap0 & 0xFFu);
  uint32_t hcs1 = xhci_rd32(base, 0x04u);
  uint32_t hcs2 = xhci_rd32(base, 0x08u);
  uint32_t hcc1 = xhci_rd32(base, 0x10u);
  uint32_t dboff = xhci_rd32(base, 0x14u) & ~0x3u;
  uint32_t rtsoff = xhci_rd32(base, 0x18u) & ~0x1Fu;

  c->cap = base;
  c->op = base + caplen;
  c->rt = base + rtsoff;
  c->db = (volatile uint32_t *)(base + dboff);
  c->csz = (hcc1 >> 2) & 1u;
  c->max_slots = hcs1 & 0xFFu;
  if (c->max_slots > 32u) c->max_slots = 32u;
  c->max_ports = (hcs1 >> 24) & 0xFFu;

  xhci_bios_handoff(base, hcc1);

  /* Halt controller */
  uint32_t usbcmd = xhci_rd32(c->op, 0x00u);
  usbcmd &= ~1u;
  xhci_wr32(c->op, 0x00u, usbcmd);
  uint64_t t0 = timer_get_ms();
  for (uint32_t i = 0; i < 2000000u; i++) {
    if (xhci_rd32(c->op, 0x04u) & 1u) break;
    if ((i & 0x3FFu) == 0 && (timer_get_ms() - t0) > 200u) break;
    __asm__ volatile("pause");
  }

  /* Reset controller */
  xhci_wr32(c->op, 0x00u, 1u << 1);
  t0 = timer_get_ms();
  for (uint32_t i = 0; i < 5000000u; i++) {
    uint32_t cmd = xhci_rd32(c->op, 0x00u);
    uint32_t sts = xhci_rd32(c->op, 0x04u);
    if ((cmd & (1u << 1)) == 0 && (sts & (1u << 11)) == 0) break;
    if ((i & 0x3FFu) == 0 && (timer_get_ms() - t0) > 500u) return -1;
    __asm__ volatile("pause");
  }

  xhci_wr32(c->op, 0x38u, c->max_slots); /* CONFIG */

  uint64_t dcbaa_pa = frame_alloc_zeroed();
  if (!dcbaa_pa) return -1;
  c->dcbaa_pa = dcbaa_pa;
  c->dcbaa_va = (uint64_t *)phys_to_virt(dcbaa_pa);

  /* Scratchpad buffers if requested by HCSPARAMS2 */
  uint32_t nsp = (((hcs2 >> 21) & 0x1Fu) << 5) | ((hcs2 >> 27) & 0x1Fu);
  if (nsp > 0) {
    if (nsp > 512u) nsp = 512u;
    uint64_t sp_arr_pa = frame_alloc_zeroed();
    if (sp_arr_pa) {
      uint64_t *sp_arr = (uint64_t *)phys_to_virt(sp_arr_pa);
      for (uint32_t i = 0; i < nsp; i++) {
        uint64_t buf = frame_alloc_zeroed();
        sp_arr[i] = buf;
      }
      c->dcbaa_va[0] = sp_arr_pa;
      c->scratch_arr_pa = sp_arr_pa;
    }
  }
  xhci_wr64(c->op, 0x30u, dcbaa_pa); /* DCBAAP */

  if (xhci_ring_init(&c->cmd_ring) != 0) return -1;
  xhci_wr64(c->op, 0x18u, c->cmd_ring.pa | 1u); /* CRCR, RCS=1 */

  uint64_t evt_pa = frame_alloc_zeroed();
  uint64_t erst_pa = frame_alloc_zeroed();
  if (!evt_pa || !erst_pa) return -1;
  c->evt_pa = evt_pa;
  c->evt_va = (struct xhci_trb *)phys_to_virt(evt_pa);
  c->evt_deq = 0;
  c->evt_ccs = 1;

  struct xhci_erst_entry *erst = (struct xhci_erst_entry *)phys_to_virt(erst_pa);
  erst[0].ring_base = evt_pa;
  erst[0].ring_size = XHCI_RING_TRBS;
  erst[0].rsvd = 0;

  volatile uint8_t *ir0 = c->rt + 0x20u;
  xhci_wr32(ir0, 0x08u, 1u); /* ERSTSZ */
  xhci_wr64(ir0, 0x18u, evt_pa); /* ERDP */
  xhci_wr64(ir0, 0x10u, erst_pa); /* ERSTBA */

  /* Start controller (polled: keep INTE=0) */
  xhci_wr32(c->op, 0x00u, 1u);
  t0 = timer_get_ms();
  for (uint32_t i = 0; i < 2000000u; i++) {
    if ((xhci_rd32(c->op, 0x04u) & 1u) == 0) break;
    if ((i & 0x3FFu) == 0 && (timer_get_ms() - t0) > 200u) break;
    __asm__ volatile("pause");
  }

  xhci_delay_ms(30u);
  c->active = 1;
  g_xhci_ctrl_count++;

  for (uint32_t p = 1; p <= c->max_ports; p++) {
    xhci_probe_port(c, p);
  }
  return 0;
}

int xhci_init(void) {
  int found = 0;
  for (uint32_t bus = 0; bus < 256 && found < XHCI_MAX_CTRLS; bus++) {
    for (uint32_t slot = 0; slot < 32 && found < XHCI_MAX_CTRLS; slot++) {
      uint32_t id0 = xhci_pci_read((uint8_t)bus, (uint8_t)slot, 0, 0);
      if ((id0 & 0xFFFFu) == 0xFFFFu) continue;
      uint32_t hdr = xhci_pci_read((uint8_t)bus, (uint8_t)slot, 0, 0x0Cu);
      uint8_t nfuncs = ((hdr >> 16) & 0x80u) ? 8u : 1u;

      for (uint8_t fn = 0; fn < nfuncs; fn++) {
        uint32_t id = xhci_pci_read((uint8_t)bus, (uint8_t)slot, fn, 0);
        if ((id & 0xFFFFu) == 0xFFFFu) continue;
        uint32_t cr = xhci_pci_read((uint8_t)bus, (uint8_t)slot, fn, 0x08u);
        uint8_t base_cls = (uint8_t)((cr >> 24) & 0xFFu);
        uint8_t sub_cls = (uint8_t)((cr >> 16) & 0xFFu);
        uint8_t prog_if = (uint8_t)((cr >> 8) & 0xFFu);
        if (base_cls != 0x0Cu || sub_cls != 0x03u || prog_if != 0x30u) continue;

        uint32_t bar0 = xhci_pci_read((uint8_t)bus, (uint8_t)slot, fn, 0x10u);
        if (bar0 == 0 || (bar0 & 1u) != 0) continue;
        uint64_t mmio_phys = (uint64_t)(bar0 & 0xFFFFFFF0u);
        if ((bar0 & 0x6u) == 0x4u) {
          uint32_t bar1 = xhci_pci_read((uint8_t)bus, (uint8_t)slot, fn, 0x14u);
          mmio_phys |= ((uint64_t)bar1 << 32);
        }

        uint32_t cmd = xhci_pci_read((uint8_t)bus, (uint8_t)slot, fn, 0x04u);
        xhci_pci_write((uint8_t)bus, (uint8_t)slot, fn, 0x04u, cmd | 0x06u);

        volatile uint8_t *base = (volatile uint8_t *)ioremap(mmio_phys, 0x10000u);
        if (!base) continue;

        uart_puts("[xHCI] controller mmio=");
        uart_print_hex(mmio_phys);
        uart_puts("\n");

        if (xhci_setup_ctrl(base) == 0) {
          found++;
        }
      }
    }
  }
  return g_xhci_dev_count;
}

#else
int xhci_init(void) { return 0; }
#endif
