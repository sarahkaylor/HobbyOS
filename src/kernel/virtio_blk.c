#include "virtio_blk.h"
#include "blkdev.h"
#include "lock.h"
#include "process.h"
#include "arch/cpu.h"
#include "blk_cache.h"
#include "frame.h"
#include "fat16.h"   /* L78: the stress probe's write-verify free-cluster guard */
#include "kline.h"   /* L78: one console record per BKS row (atomic emit) */
#include "console.h" /* CONS_D_BLKD diagnostic filter gate */

static int g_primary_blkdev_id = -1;
static int g_boot_blkdev_id = -1;

void virtio_blk_set_boot_disk(int blkdev_id) {
  g_boot_blkdev_id = blkdev_id;
}


#ifdef __x86_64__

#include "virtio_blk.h"
#include "lock.h"
#include "process.h"
#include "arch/cpu.h"

extern void uart_puts(const char* s);
extern uint64_t timer_get_ms(void);
extern uint64_t timer_get_us(void);
extern void uart_print_hex(uint64_t val);
extern void print_int(int val);
extern void *memcpy(void *dest, const void *src, size_t n);

static spinlock_t blk_lock;
static spinlock_t blk_request_lock;
int virtio_blk_irq = -1;

struct nvme_cmd {
  uint8_t opcode;
  uint8_t flags;
  uint16_t cid;
  uint32_t nsid;
  uint64_t rsvd2;
  uint64_t mptr;
  uint64_t prp1;
  uint64_t prp2;
  uint32_t cdw10;
  uint32_t cdw11;
  uint32_t cdw12;
  uint32_t cdw13;
  uint32_t cdw14;
  uint32_t cdw15;
} __attribute__((packed));

struct nvme_cqe {
  uint32_t result;
  uint32_t rsvd;
  uint16_t sq_head;
  uint16_t sq_id;
  uint16_t cid;
  uint16_t status;
} __attribute__((packed));

static volatile uint32_t* nvme_regs;
static volatile uint32_t* admin_sq_db;
static volatile uint32_t* admin_cq_db;
static volatile uint32_t* io_sq_db;
static volatile uint32_t* io_cq_db;

static volatile struct nvme_cmd admin_sq[2] __attribute__((aligned(4096)));
static volatile struct nvme_cqe admin_cq[2] __attribute__((aligned(4096)));
/* L55: the x86_64 "virtio_blk" path is really the **NVMe** driver (PCI class
 * 01/08, admin+IO queue creation, `submit_io_cmd`).  The completion wedge it
 * used to hit was not a lost interrupt: with a 2-entry ring, a cid-keyed poll,
 * and the whole request (submit + wait) inside an IRQ-off spinlock, a single
 * slow completion aged the holder's heartbeat past LOSTWAKE_DEAD_OWNER_MS, the
 * spinlock's stall breaker freed `blk_request_lock`, a second CPU entered the
 * driver, and the two consumers desynchronized the ring: one consumed the
 * other's CQE (slot -> 0xFFFF, head advanced), so the victim waited for a cid
 * that could never appear again.  Evidence in docs/rimworld-launch-log.md §42.
 *
 * The mechanism now, in order of importance:
 *   1. a single-in-flight TOKEN (`blk_in_use`) outside any lock, so no lock is
 *      held across the device wait and no stall breaker can admit a second
 *      driver entrant (`blk_inside` asserts that), and the poll refreshes this
 *      CPU's heartbeat because it provably is alive;
 *   2. a PHASE-TAGGED completion ring (`io_cq_phase`), which is the only
 *      reliable "this CQE is new" signal in NVMe; a stale/abandoned CQE is
 *      drained instead of mistaken for the current request;
 *   3. a bounded wait that RESETS the controller, recreates the queues and
 *      retries the request once — a lost completion becomes a completed
 *      transfer and the ring is left consistent either way;
 *   4. a 16-entry queue instead of 2, so a completion can never find the CQ
 *      full behind one in-flight command.
 */
#define NVME_IOQ_DEPTH 16

static volatile struct nvme_cmd io_sq[NVME_IOQ_DEPTH] __attribute__((aligned(4096)));
static volatile struct nvme_cqe io_cq[NVME_IOQ_DEPTH] __attribute__((aligned(4096)));
static uint8_t bounce_buf[4096] __attribute__((aligned(4096)));

static uint16_t admin_sq_tail = 0;
static uint16_t admin_cq_head = 0;
static uint16_t io_sq_tail = 0;
static uint16_t io_cq_head = 0;
/* L55: expected CQE phase tag.  The device writes phase 1 into a fresh CQ and
   flips it on every wraparound; host-side `cid = 0xFFFF` markers cannot
   distinguish "not written yet" from "written with cid 0xFFFF" and, worse,
   cannot tell an abandoned completion from the current one. */
static uint16_t io_cq_phase = 1;
/* Completion-queue slots use 0xFFFF as their free marker; a live command id
   must never collide with it, or the poll in submit_io_cmd() exits early on
   a stale slot and desynchronizes the completion queues.  next_io_cid()
   maintains that invariant. */
static uint16_t io_cid = 100;

/* L55 diagnostics: the shape of the wedge, countable in one run. */
static volatile int blk_in_use;           /* single-in-flight token */
static volatile uint32_t blk_inside;      /* concurrent driver entrants (must stay <= 1) */
static volatile uint32_t blk_requests;    /* completed device commands */
static volatile uint32_t blk_stalls;      /* bounded waits that expired */
static volatile uint32_t blk_slow;        /* commands that took > 250 ms */
static volatile uint32_t blk_stale;       /* abandoned CQEs drained */
static volatile uint32_t blk_resets;      /* controller resets performed */

/* L67: the stalled-request tuple.  The L55 row names the ring indices but
 * not WHAT was in flight, so "the device is not completing" and "we lost the
 * completion" could not be told apart.  These fields make one row answer it:
 * the command (opcode/LBA/NLB/cid/slot), the ring (tail/head/phase), the
 * device's own view (CAP/VS are read-only and survive a reset; the last
 * completion's CQE.sq_head is where the device says our SQ head is), and the
 * MMIO mapping that carries the doorbell (pd480 + the physical BAR). */
static volatile struct {
  uint16_t cid;
  uint16_t slot;
  uint8_t  opcode;
  uint32_t nsid;
  uint64_t lba;
  uint32_t nlb;
  uint64_t prp;
} blk_cur;
static volatile uint16_t blk_last_cid;
static volatile uint16_t blk_last_sqhead;
static volatile uint64_t blk_last_done_ms;
static volatile uint32_t blk_dev_off;     /* waits that saw CC.EN/CSTS.RDY clear */
static volatile uint32_t blk_cc_zero;     /* CC=0 writes this kernel issued */
static volatile uint32_t blk_cc_en;       /* CC=enable writes this kernel issued */
static volatile uint64_t blk_cc_zero_ms;  /* when the last CC=0 write happened */
static volatile uint32_t blk_recover_us;  /* last recovery duration */
static volatile uint32_t blk_prerepair;   /* pre-submit repairs (nothing in flight) */

/* M6/L69: the device generation (see virtio_blk.h).  Read by the block cache
 * to refuse publishing a frame filled across a reset, and by the raw read path
 * to re-issue a transfer whose completion overlapped one. */
volatile uint64_t blk_dev_epoch = 1;
volatile uint32_t blk_untrusted;         /* transfers discarded: epoch moved */
static volatile uint32_t blk_untrusted_rows;

#ifdef KERNEL_MODE_UNIT_TEST
/* Aborted-transfer injection (see virtio_blk_test_abort in the header).
 * `armed` snapshots the bounce buffer; `apply` restores it (no DMA happened)
 * and moves the device generation — the exact aborted-AIO signature. */
static int blk_test_abort_mode;
static uint64_t blk_test_abort_sector;
static int blk_test_abort_left;

void virtio_blk_test_abort(int mode, uint64_t sector, int times) {
  blk_test_abort_mode = mode;
  blk_test_abort_sector = sector;
  blk_test_abort_left = times;
}

static int blk_test_abort_armed(uint64_t sector, uint8_t *pre) {
  if (blk_test_abort_mode && sector == blk_test_abort_sector &&
      (blk_test_abort_mode == 2 || blk_test_abort_left > 0)) {
    for (int k = 0; k < 512; k++)
      pre[k] = bounce_buf[k];
    return 1;
  }
  return 0;
}

static void blk_test_abort_apply(int armed, const uint8_t *pre) {
  if (!armed)
    return;
  for (int k = 0; k < 512; k++)
    bounce_buf[k] = pre[k];
  __atomic_add_fetch(&blk_dev_epoch, 1, __ATOMIC_SEQ_CST);
  if (blk_test_abort_mode == 1)
    blk_test_abort_left--;
}

static int blk_test_abort_overlaps(uint64_t sector, uint32_t count) {
  if (!blk_test_abort_mode)
    return 0;
  if (blk_test_abort_mode != 2 && blk_test_abort_left <= 0)
    return 0;
  return blk_test_abort_sector >= sector &&
         blk_test_abort_sector < sector + (uint64_t)count;
}
#endif

/* L67: defined below; the health hook above the wait path uses them. */
static void blk_token_acquire(void);
static void nvme_ns2_probe(void); /* cp/ext2 data disk, defined below */
static void blk_token_release(void);
/* L78: bounded variant for the block-stress probe.  Returns 1 when the token
   was taken, 0 when the holder was still inside a transfer after `timeout_ms`.
   The probe counts a timeout as `busy` and yields; it never spins on the token
   (the L75 stall). */
static int blk_token_try_acquire(uint32_t timeout_ms);

static inline void outl(uint16_t port, uint32_t val) {
  __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint32_t inl(uint16_t port) {
  uint32_t ret;
  __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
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

static uint16_t submit_admin_cmd(struct nvme_cmd* cmd) {
  uint16_t cid = cmd->cid;
  uint64_t t0 = timer_get_ms();

  admin_sq[admin_sq_tail].opcode = cmd->opcode;
  admin_sq[admin_sq_tail].flags = cmd->flags;
  admin_sq[admin_sq_tail].cid = cmd->cid;
  admin_sq[admin_sq_tail].nsid = cmd->nsid;
  admin_sq[admin_sq_tail].rsvd2 = cmd->rsvd2;
  admin_sq[admin_sq_tail].mptr = cmd->mptr;
  admin_sq[admin_sq_tail].prp1 = cmd->prp1;
  admin_sq[admin_sq_tail].prp2 = cmd->prp2;
  admin_sq[admin_sq_tail].cdw10 = cmd->cdw10;
  admin_sq[admin_sq_tail].cdw11 = cmd->cdw11;
  admin_sq[admin_sq_tail].cdw12 = cmd->cdw12;
  admin_sq[admin_sq_tail].cdw13 = cmd->cdw13;
  admin_sq[admin_sq_tail].cdw14 = cmd->cdw14;
  admin_sq[admin_sq_tail].cdw15 = cmd->cdw15;

  admin_sq_tail = (admin_sq_tail + 1) % 2;

  __asm__ volatile("" : : : "memory");

  *admin_sq_db = admin_sq_tail;

  while (admin_cq[admin_cq_head].cid != cid) {
    __asm__ volatile("pause");
    /* L55: an admin wait must be bounded too — during a controller reset a
       command the device never consumed would otherwise wedge the console
       with no way back. */
    if ((timer_get_ms() - t0) > 2000) {
      uart_puts("[BLKQ] admin timeout cid=");
      print_int((int)cid);
      uart_puts(" CSTS=");
      uart_print_hex(nvme_regs[7]);
      uart_puts("\n");
      admin_cq[admin_cq_head].cid = 0xFFFF;
      return 0x7FFF;
    }
  }

  __asm__ volatile("" : : : "memory");
  uint16_t status = admin_cq[admin_cq_head].status;
  admin_cq[admin_cq_head].cid = 0xFFFF;
  admin_cq_head = (admin_cq_head + 1) % 2;
  *admin_cq_db = admin_cq_head;

  return status >> 1;
}

extern void uart_print_hex(uint64_t val);
extern void print_int(int val);

static uint16_t next_io_cid(void) {
  if (io_cid == 0xFFFF) {
    /* Skip the free marker so ids stay distinct from it. */
    io_cid = 0;
  }
  return io_cid++;
}

/* ---------------------------------------------------------------------------
 * L55: IO queue lifecycle.
 *
 * `nvme_io_queues_create()` is the single place that creates CQ/SQ 1, so the
 * boot path and the reset path can never disagree about depth or doorbell
 * layout.  `nvme_reinit()` is the recovery half of a controller reset: it
 * RE-INITIALISES the controller from the registers up (CAP/VS re-read, CC
 * reprogrammed, admin + IO queues recreated, namespace revalidated) instead
 * of re-issuing a command into a device whose queue addresses the reset just
 * destroyed.
 * ------------------------------------------------------------------------- */

/* L75: the live controller identity, re-read from the registers on every
 * re-initialisation.  CAP/VS are read-only and survive a reset, so a reset
 * that left the BAR pointing somewhere else (or a device that came back with
 * a different queue geometry) is visible here. */
static struct {
  uint32_t cap_lo, cap_hi, vs;
  uint32_t mqes;      /* CAP.MQES + 1: max queue entries */
  uint32_t dstrd;     /* CAP.DSTRD: doorbell stride, log2(4 << dstrd) */
  uint32_t mpsmin, mpsmax;
  uint32_t nsid;
  uint64_t nsze;      /* namespace size in LBAs, from Identify */
  uint32_t lbads;     /* log2(LBA bytes) from the active LBA format */
  uint32_t flbas;
  int valid;
} nvme_id;

/* Re-read CAP/VS and derive the queue geometry from them.  Also re-derives
 * the four doorbell pointers: DSTRD is a CAP field, and a re-initialisation
 * that kept the boot-time pointers would be trusting a value the reset may
 * have changed. */
static void nvme_read_cap(void) {
  nvme_id.cap_lo = nvme_regs[0];
  nvme_id.cap_hi = nvme_regs[1];
  nvme_id.vs = nvme_regs[2];
  nvme_id.mqes = (nvme_id.cap_lo & 0xFFFF) + 1;
  nvme_id.dstrd = (nvme_id.cap_hi >> 0) & 0xF;
  /* CAP is 64-bit: MPSMIN is bits 51:48 and MPSMAX bits 55:52, i.e. in the
     high word.  (Reading them from the low word yields CAP.CQR/TO and a
     bogus 8 KiB page requirement, which makes nvme_start_ctrl fail with
     CSTS.CFS after the queues it was handed are "misaligned".) */
  nvme_id.mpsmin = (nvme_id.cap_hi >> 16) & 0xF;
  nvme_id.mpsmax = (nvme_id.cap_hi >> 20) & 0xF;

  uint32_t stride_words = (4u << nvme_id.dstrd) / 4u;
  admin_sq_db = &nvme_regs[1024 + 0 * 2 * stride_words];
  admin_cq_db = &nvme_regs[1024 + (0 * 2 + 1) * stride_words];
  io_sq_db    = &nvme_regs[1024 + 1 * 2 * stride_words];
  io_cq_db    = &nvme_regs[1024 + (1 * 2 + 1) * stride_words];
}

/* Prepare the admin queues and enable the controller: the same sequence the
 * boot path runs, expressed once so a re-initialisation cannot drift from it.
 * Returns 0 when CSTS.RDY set and CC read back exactly as written. */
static int nvme_admin_enable(void) {
  nvme_regs[9] = 0x00010001;            /* AQA: 2 admin SQ + 2 admin CQ entries */
  for (int i = 0; i < 2; i++) {
    admin_cq[i].cid = 0xFFFF;
    admin_cq[i].status = 0;
  }
  admin_sq_tail = 0;
  admin_cq_head = 0;
  uint64_t asq = kimg_pa(&admin_sq);
  nvme_regs[10] = (uint32_t)asq;
  nvme_regs[11] = (uint32_t)(asq >> 32);
  uint64_t acq = kimg_pa(&admin_cq);
  nvme_regs[12] = (uint32_t)acq;
  nvme_regs[13] = (uint32_t)(acq >> 32);
  (void)nvme_regs[11];
  (void)nvme_regs[13];

  /* CC (NVMe 1.4 / QEMU's include/block/nvme.h): EN bit 0, CSS bits 6:4,
     MPS bits 10:7, AMS bits 13:11, SHN bits 15:14, IOSQES bits 19:16,
     IOCQES bits 23:20.  MPS = CAP.MPSMIN (0 here: 4 KiB pages), IOSQES=6
     (64 B commands), IOCQES=4 (16 B completions) => 0x00460001, which is
     also what the boot path uses. */
  uint32_t mps = nvme_id.mpsmin;
  uint32_t cc = 1u | ((mps & 0x7) << 7) | (6u << 16) | (4u << 20);
  nvme_regs[5] = cc;
  blk_cc_en++;
  (void)nvme_regs[5];

  uint64_t t0 = timer_get_ms();
  while (!(nvme_regs[7] & 1)) {
    __asm__ volatile("pause");
    if ((timer_get_ms() - t0) > 2000) {
      uart_puts("[BLKQ] reset: RDY never set, CSTS=");
      uart_print_hex(nvme_regs[7]);
      uart_puts(" CC=");
      uart_print_hex(nvme_regs[5]);
      uart_puts("\n");
      return -1;
    }
  }
  /* The device echoes CC; a mismatch means we are not talking to the
     controller we initialised. */
  if (nvme_regs[5] != cc) {
    uart_puts("[BLKQ] reset: CC readback mismatch want=");
    uart_print_hex(cc);
    uart_puts(" got=");
    uart_print_hex(nvme_regs[5]);
    uart_puts("\n");
    return -1;
  }
  return 0;
}

/* Identify (CNS=0) the namespace and record its geometry.  The controller is
 * the only authority on what the namespace is; a re-initialisation that
 * skipped this would keep using a size/lba-width the reset may have changed
 * (and the driver's own read path is LBA-based, so a wrong nsze silently
 * turns into reads past the end). */
static uint8_t id_ns[4096] __attribute__((aligned(4096)));
static uint32_t nvme_mdts = 0xFF; /* Identify Controller MDTS (0xFF: not read) */
static uint32_t nvme_ctrl_nn = 1; /* Identify Controller NN */
static char nvme_ctrl_model[48] = "QEMU_NVMe_Ctrl";
static uint32_t nvme_big_max_pages = 0; /* 0: not configured yet */

static uint16_t nvme_identify_ns(uint32_t nsid, uint8_t *buf) {
  for (int i = 0; i < 4096; i++)
    buf[i] = 0;
  struct nvme_cmd id = {0};
  id.opcode = 0x06;      /* Identify */
  id.nsid = nsid;
  id.cid = 3;
  id.prp1 = virt_to_phys(buf);
  id.cdw10 = 0x00;       /* CNS = 0: identify namespace */
  return submit_admin_cmd(&id);
}

static int nvme_ns_validate(int print_rows) {
  uint16_t st = nvme_identify_ns(1, id_ns);
  if (st != 0) {
    uart_puts("[BLKQ] identify ns failed status=");
    uart_print_hex(st);
    uart_puts("\n");
    return -1;
  }
  uint64_t nsze = 0;
  for (int i = 7; i >= 0; i--)
    nsze = (nsze << 8) | id_ns[i];
  uint32_t nlbaf = id_ns[25];
  uint32_t flbas = id_ns[26] & 0x0F;
  uint32_t lbads = 0;
  if (flbas <= nlbaf)
    lbads = id_ns[128 + 4 * flbas + 2];
  if (nsze == 0 || lbads == 0 || lbads > 16) {
    uart_puts("[BLKQ] identify ns implausible nsze=");
    uart_print_hex(nsze);
    uart_puts(" lbads=");
    print_int((int)lbads);
    uart_puts("\n");
    return -1;
  }
  /* Identify Controller (CNS=1) as well: it is the read that proves the
   * admin queue we just created really carries admin commands. */
  for (int i = 0; i < 4096; i++)
    id_ns[i] = 0;
  struct nvme_cmd idc = {0};
  idc.opcode = 0x06;
  idc.nsid = 0;
  idc.cid = 4;
  idc.prp1 = virt_to_phys(id_ns);
  idc.cdw10 = 0x01;      /* CNS = 1: identify controller */
  uint16_t stc = submit_admin_cmd(&idc);
  if (stc != 0) {
    uart_puts("[BLKQ] identify ctrl failed status=");
    uart_print_hex(stc);
    uart_puts("\n");
    return -1;
  }
  uint32_t vid = id_ns[0] | (id_ns[1] << 8);
  uint32_t ssvid = id_ns[2] | (id_ns[3] << 8);
  nvme_mdts = id_ns[77]; /* cp/ext2w: max transfer = 2^MDTS min pages; 0 = none */
  nvme_ctrl_nn = (uint32_t)id_ns[516] | ((uint32_t)id_ns[517] << 8) |
                 ((uint32_t)id_ns[518] << 16) | ((uint32_t)id_ns[519] << 24);
  if (nvme_ctrl_nn == 0) nvme_ctrl_nn = 1;
  {
    int mp = 0;
    for (int i = 0; i < 40 && mp < 47; i++) {
      char ch = (char)id_ns[24 + i];
      if (ch != '\0') nvme_ctrl_model[mp++] = ch;
    }
    nvme_ctrl_model[mp] = '\0';
    if (!nvme_ctrl_model[0]) {
      const char *fb = "NVMe_Ctrl";
      for (int i = 0; fb[i]; i++) nvme_ctrl_model[i] = fb[i];
    }
  }

  nvme_id.nsid = 1;
  nvme_id.nsze = nsze;
  nvme_id.lbads = lbads;
  nvme_id.flbas = flbas;
  nvme_id.valid = 1;
  if (print_rows) {
    uart_puts("[BLKQ] ns nsid=1 nsze=");
    uart_print_hex(nsze);
    uart_puts(" lbads=");
    print_int((int)lbads);
    uart_puts(" flbas=");
    print_int((int)flbas);
    uart_puts(" vid=0x");
    uart_print_hex(vid);
    uart_puts("/0x");
    uart_print_hex(ssvid);
    uart_puts("\n");
  }
  return 0;
}

static int nvme_io_queues_create(void) {
  struct nvme_cmd create_cq = {0};
  create_cq.opcode = 0x05; /* Create I/O Completion Queue */
  create_cq.cid = 1;
  create_cq.prp1 = kimg_pa(&io_cq);
  create_cq.cdw10 = ((NVME_IOQ_DEPTH - 1) << 16) | 0x01;
  create_cq.cdw11 = 0x01; /* PC = 1, IEN = 0: polled completions */
  uint16_t status_cq = submit_admin_cmd(&create_cq);
  if (status_cq != 0) {
    uart_puts("[BLKQ] create CQ failed status=");
    uart_print_hex(status_cq);
    uart_puts("\n");
    return -1;
  }

  struct nvme_cmd create_sq = {0};
  create_sq.opcode = 0x01; /* Create I/O Submission Queue */
  create_sq.cid = 2;
  create_sq.prp1 = kimg_pa(&io_sq);
  create_sq.cdw10 = ((NVME_IOQ_DEPTH - 1) << 16) | 0x01;
  create_sq.cdw11 = (1 << 16) | 0x01; /* CQID = 1, PC = 1 */
  uint16_t status_sq = submit_admin_cmd(&create_sq);
  if (status_sq != 0) {
    uart_puts("[BLKQ] create SQ failed status=");
    uart_print_hex(status_sq);
    uart_puts("\n");
    return -1;
  }
  return 0;
}

/* Reset the controller and rebuild it FROM THE REGISTERS UP.  Called only
   with the request token held (single entrant) and after the in-flight
   command has been abandoned.

   L75: this is a full re-initialisation, not a re-enable:
     1. wait out a host reset that is already running (CC.EN=1 && CSTS.RDY=0);
     2. re-read CAP/VS and re-derive AQA sizing + the four doorbell
        pointers from CAP.DSTRD;
     3. CC=0, wait RDY=0, program AQA + ASQ/ACQ + CC (EN, IOSQES=6,
        IOCQES=4, AMS=0, MPS=CAP.MPSMIN) and verify CC reads back;
     4. zero both rings and create CQ 1 / SQ 1 again (the reset freed the
        old queue objects, and the old doorbells now point at nothing);
     5. revalidate the namespace (Identify CNS=0 + CNS=1: nsze, LBA format,
        controller id) before any transfer is issued into it;
     6. flush every cached unit (a frame filled across the reset is not
        evidence) and confirm the device stays ready for 50 ms.

   L67's half-reset defences stay: a host reset can still be in progress
   when we get here, and QEMU's nvme_ctrl_reset() writes CSTS=0 first and
   clears CC only after it has drained the namespaces, so enabling inside
   that window creates queues the reset then frees. */
static int nvme_reinit(void) {
  blk_resets++;
  /* M6/L69: from this instant on, no completion that was outstanding before
     the reset can be trusted — QEMU destroys the requests it had in flight,
     and the aborted AIO may still post a SUCCESS CQE with no DMA.  Bump the
     device generation BEFORE touching the controller so a concurrent fill
     (there is none: the token is held, but the cache reads the epoch without
     it) can never publish a frame that straddled this reset. */
  __atomic_add_fetch(&blk_dev_epoch, 1, __ATOMIC_SEQ_CST);
  uart_puts("[BLKQ] controller reset #");
  print_int((int)blk_resets);
  uart_puts("\n");

  /* (0) A reset invalidates every cached unit, whether or not the rebuild
     below succeeds: the frames were filled by a device that no longer
     exists.  Flush first so no failure path can leave a poisoned frame
     cached (L69's rule, now unconditional). */
  {
    uint64_t dropped = blk_cache_flush_all();
    static int fl_rows;
    if (fl_rows < 8) {
      fl_rows++;
      uart_puts("[BLKC] post-reset flush dropped=");
      print_int((int)dropped);
      uart_puts(" cached units\n");
    }
  }

  /* (1) let a host reset that is already running finish (bounded). */
  {
    uint64_t t_settle = timer_get_ms();
    while ((nvme_regs[5] & 1) && !(nvme_regs[7] & 1)) {
      __asm__ volatile("pause");
      if ((timer_get_ms() - t_settle) > 500) {
        uart_puts("[BLKQ] reset: waiting out a host reset, CC=");
        uart_print_hex(nvme_regs[5]);
        uart_puts(" CSTS=");
        uart_print_hex(nvme_regs[7]);
        uart_puts("\n");
        break;
      }
    }
  }

  /* (2) CAP/VS are the device's identity; re-read them before programming
     anything derived from them. */
  nvme_read_cap();
  uart_puts("[BLKQ] reinit cap=");
  uart_print_hex(nvme_id.cap_lo);
  uart_puts("/");
  uart_print_hex(nvme_id.cap_hi);
  uart_puts(" vs=");
  uart_print_hex(nvme_id.vs);
  uart_puts(" mqes=");
  print_int((int)nvme_id.mqes);
  uart_puts(" dstrd=");
  print_int((int)nvme_id.dstrd);
  uart_puts(" mps=");
  print_int((int)nvme_id.mpsmin);
  uart_puts("/");
  print_int((int)nvme_id.mpsmax);
  uart_puts(" sq_db=");
  uart_print_hex((uint64_t)io_sq_db);
  uart_puts(" cq_db=");
  uart_print_hex((uint64_t)io_cq_db);
  uart_puts("\n");

  for (int attempt = 0; attempt < 4; attempt++) {
  /* Disable, then wait (bounded) for the controller to acknowledge. */
  blk_cc_zero++;
  blk_cc_zero_ms = timer_get_ms();
  nvme_regs[5] = 0;
  uint64_t t0 = timer_get_ms();
  while (nvme_regs[7] & 1) {
    __asm__ volatile("pause");
    if ((timer_get_ms() - t0) > 2000) {
      uart_puts("[BLKQ] reset: RDY never cleared, CSTS=");
      uart_print_hex(nvme_regs[7]);
      uart_puts("\n");
      break;
    }
  }

  /* (3) admin queues + CC. */
  if (nvme_admin_enable() != 0) {
    uart_puts("[BLKQ] reset: enable failed (attempt ");
    print_int(attempt);
    uart_puts(")\n");
    continue;
  }
  uart_puts("[BLKQ] reinit cc=");
  uart_print_hex(nvme_regs[5]);
  uart_puts(" csts=");
  uart_print_hex(nvme_regs[7]);
  uart_puts(" aqa=");
  uart_print_hex(nvme_regs[9]);
  uart_puts(" asq=");
  uart_print_hex(((uint64_t)nvme_regs[11] << 32) | nvme_regs[10]);
  uart_puts(" acq=");
  uart_print_hex(((uint64_t)nvme_regs[13] << 32) | nvme_regs[12]);
  uart_puts("\n");

  /* (4) The device re-initialises the CQ from scratch: zero EVERY entry so
     no pre-reset phase tag can ever validate a stale CQE, then rebuild. */
  for (int i = 0; i < NVME_IOQ_DEPTH; i++) {
    io_cq[i].result = 0;
    io_cq[i].rsvd = 0;
    io_cq[i].sq_head = 0;
    io_cq[i].sq_id = 0;
    io_cq[i].cid = 0xFFFF;
    io_cq[i].status = 0;
    io_sq[i].opcode = 0;
    io_sq[i].cid = 0xFFFF;
  }
  io_sq_tail = 0;
  io_cq_head = 0;
  io_cq_phase = 1;
  *io_cq_db = 0;

  if (nvme_io_queues_create() != 0)
    continue; /* a host reset may have eaten the admin command; redo */

  /* (4b) The IO queue objects exist again; revalidate the namespace through
     them before the caller's transfer is re-issued. */
  if (nvme_ns_validate(blk_resets <= 8) != 0)
    continue;
  nvme_big_max_pages = 0;

  /* (2) settle check: the host reset can complete just after our enable and
     free the queues we have only now created.  Give it a few ms and confirm
     the controller is still enabled and ready before trusting the result. */
  {
    /* Require the device to STAY enabled for 50 ms: a host reset that is
       still draining will clear CC a little later, and returning now would
       hand the caller a disabled controller. */
    int stable = 0;
    uint64_t t_v = timer_get_ms();
    while ((timer_get_ms() - t_v) < 50) {
      if (!((nvme_regs[5] & 1) && (nvme_regs[7] & 1))) { stable = 0; break; }
      stable = 1;
      __asm__ volatile("pause");
    }
    if (stable) {
      uart_puts("[BLKQ] reinit ok resets=");
      print_int((int)blk_resets);
      uart_puts(" nsze=");
      uart_print_hex(nvme_id.nsze);
      uart_puts(" lbads=");
      print_int((int)nvme_id.lbads);
      uart_puts(" qd=");
      print_int(NVME_IOQ_DEPTH);
      uart_puts("\n");
      return 0;
    }
    uart_puts("[BLKQ] reset: settled out of ready (attempt ");
    print_int(attempt);
    uart_puts("), retrying\n");
  }
  } /* for (attempt) */
  uart_puts("[BLKQ] reset: gave up after 4 attempts\n");
  return -1;
}

/* Consume the CQE at the head (valid entry) and publish the new head. */
static void nvme_cq_advance(void) {
  io_cq[io_cq_head].cid = 0xFFFF;
  io_cq_head = (uint16_t)((io_cq_head + 1) % NVME_IOQ_DEPTH);
  if (io_cq_head == 0) io_cq_phase ^= 1;
  __asm__ volatile("" : : : "memory");
  *io_cq_db = io_cq_head;
}

/* Fill the SQ slot and ring the doorbell.  Returns the slot used. */
#ifndef RW_BLK_DROP_AT
#define RW_BLK_DROP_AT 0
#endif
static uint32_t blk_submits;

static uint16_t nvme_sq_submit(struct nvme_cmd* cmd) {
  uint16_t slot = io_sq_tail;

  blk_cur.cid = cmd->cid;
  blk_cur.slot = slot;
  blk_cur.opcode = cmd->opcode;
  blk_cur.nsid = cmd->nsid;
  blk_cur.lba = ((uint64_t)cmd->cdw11 << 32) | cmd->cdw10;
  blk_cur.nlb = cmd->cdw12 & 0xFFFF;
  blk_cur.prp = cmd->prp1;

  io_sq[slot].opcode = cmd->opcode;
  io_sq[slot].flags = cmd->flags;
  io_sq[slot].cid = cmd->cid;
  io_sq[slot].nsid = cmd->nsid;
  io_sq[slot].rsvd2 = cmd->rsvd2;
  io_sq[slot].mptr = cmd->mptr;
  io_sq[slot].prp1 = cmd->prp1;
  io_sq[slot].prp2 = cmd->prp2;
  io_sq[slot].cdw10 = cmd->cdw10;
  io_sq[slot].cdw11 = cmd->cdw11;
  io_sq[slot].cdw12 = cmd->cdw12;
  io_sq[slot].cdw13 = cmd->cdw13;
  io_sq[slot].cdw14 = cmd->cdw14;
  io_sq[slot].cdw15 = cmd->cdw15;

  __asm__ volatile("" : : : "memory");
  io_sq_tail = (uint16_t)((slot + 1) % NVME_IOQ_DEPTH);
  __asm__ volatile("" : : : "memory");
  blk_submits++;
#if RW_BLK_DROP_AT
  /* L55 recovery self-test: silently lose ONE command's doorbell.  The device
     never sees it, the bounded wait expires, the controller is reset and the
     command is resubmitted — i.e. the old permanent `STILL SPINNING` becomes a
     completed transfer.  Compiled out (RW_BLK_DROP_AT == 0) in the shipped
     build; the value names which submission to drop. */
  if (blk_submits == RW_BLK_DROP_AT) {
    uart_puts("[BLKTEST] dropping doorbell for submit #");
    print_int((int)blk_submits);
    uart_puts(" (timeout-recovery self-test)\n");
    return slot;
  }
#endif
  *io_sq_db = io_sq_tail;
  return slot;
}

/* Wait for `cid`'s completion.  Returns the NVMe status (0 = success) or
   0x7FFF when the bounded wait expired twice (with a controller reset in
   between).  The wait is time-bounded with the wall/monotonic millisecond
   clock, refreshes this CPU's liveness heartbeat (it is provably alive: it is
   polling the device), and never runs with a global lock held. */
static uint16_t nvme_wait_cid(struct nvme_cmd *cmd, uint16_t slot) {
  uint16_t cid = cmd->cid;
  uint64_t t0 = timer_get_ms();
  int repaired = 0;   /* recoveries performed for THIS request */
  int reissue = 0;    /* the next completion comes from a repaired device */
  uint64_t spins = 0;
  int printed_slow = 0;

  for (;;) {
    /* Publish liveness: an IRQ-off poll would otherwise age this CPU's
       heartbeat past LOSTWAKE_DEAD_OWNER_MS and let a peer's lock breaker
       free whatever lock the caller holds (fat_lock, blk_request_lock). */
    if ((spins++ & 0x3FF) == 0) {
      extern volatile uint64_t cpu_heartbeat_ms[];
      cpu_heartbeat_ms[get_cpuid()] = timer_get_ms();
      /* cp/ext2w (C8 stop 9): no voluntary yield here.  An arch_yield() from
         a kernel task in this wait (tried: 8861a362) let two CPUs run the
         flusher on its one stack -- a kernel-mode fault on a user pid with
         the flusher's RSP in linux_probe_e2churn -- the L78 shape the
         stress thread's comment describes.  The tick still preempts a
         kernel task here; a user syscall's continuation never moves. */
    }
#if defined(__x86_64__) && !defined(HOST_TEST)
    /* NVMe completion polling can run with IF=0 (after blk_irq_restore); keep
       peer TLB shootdowns moving so waiters never trip [TLBTIMEOUT]. */
    if ((spins & 63u) == 63u) {
      extern void vm_arch_tlb_poll(void);
      vm_arch_tlb_poll();
    }
#endif

    /* Drain every VALID completion at the head.  Validity is the phase tag,
       not a cid marker: a CQE the device wrote for an abandoned request is
       consumed (and logged) instead of blocking this one for ever. */
    for (;;) {
      uint16_t cqstat = io_cq[io_cq_head].status;
      if ((cqstat & 1) != io_cq_phase) break; /* no new entry at the head */
      uint16_t cqcid = io_cq[io_cq_head].cid;
      uint16_t cqsqh = io_cq[io_cq_head].sq_head;
      uint16_t status = (uint16_t)(cqstat >> 1);
      nvme_cq_advance();
      if (cqcid == cid) {
        blk_requests++;
        blk_last_cid = cid;
        blk_last_sqhead = cqsqh;
        blk_last_done_ms = timer_get_ms();
        /* L67: a completion that arrives after a controller reset is NOT
           trustworthy.  QEMU aborts the requests that were in flight when it
           reset the controller, and an aborted AIO can complete with success
           and no DMA at all: the guest then reads whatever bounce_buf held
           (a page of zeros), which is exactly the [TXT] ZERO that killed the
           process after the L65/L67 wedge.  Discard that completion and
           issue the same command once more into the freshly initialised
           device; only the second transfer is used. */
        if (reissue) {
          reissue = 0;
          /* QEMU completes the ABORTED request during the reset's namespace
             drain, and it writes that CQE into the same queue memory we are
             about to reuse: cid == the command's cid, status 0, no DMA.  That
             is the page of zeros that killed the loader in L65, and the
             reason a "re-read" alone did not fix it (L67 run 1: the re-read
             matched the straggler and returned instantly).  Two defences:
               1. give any straggler a moment to land and DRAIN it;
               2. re-issue under a NEW cid, so a late entry can only ever be
                  drained as stale, never mistaken for this transfer. */
          for (int k = 0; k < 500; k++) {
            if ((io_cq[io_cq_head].status & 1) == io_cq_phase) {
              uart_puts("[BLKQ] drained post-reset straggler cid=");
              print_int((int)io_cq[io_cq_head].cid);
              uart_puts(" want=");
              print_int((int)cid);
              uart_puts("\n");
              nvme_cq_advance();
              blk_stale++;
              k = 0;
            }
            __asm__ volatile("pause");
          }
          cmd->cid = next_io_cid();
          cid = cmd->cid;
          slot = nvme_sq_submit(cmd);
          uart_puts("[BLKQ] re-read after recovery cid=");
          print_int((int)cid);
          uart_puts(" lba=");
          uart_print_hex(blk_cur.lba);
          uart_puts("\n");
          t0 = timer_get_ms();
          printed_slow = 0;
          continue;
        }
        uint64_t dt = timer_get_ms() - t0;
        if (dt > 250 && printed_slow < 4) {
          printed_slow++;
          blk_slow++;
          uart_puts("[BLKSLOW] cid=");
          print_int((int)cid);
          uart_puts(" slot=");
          print_int((int)slot);
          uart_puts(" op=");
          uart_print_hex(blk_cur.opcode);
          uart_puts(" lba=");
          uart_print_hex(blk_cur.lba);
          uart_puts(" ms=");
          print_int((int)dt);
          uart_puts(" status=");
          uart_print_hex(status);
          uart_puts(" n=");
          print_int((int)blk_slow);
          uart_puts("\n");
        }
        return status;
      }
      blk_stale++;
      if (blk_stale <= 8 || (blk_stale & 0x3FF) == 0) {
        uart_puts("[BLKQ] drain stale cqe cid=");
        print_int((int)cqcid);
        uart_puts(" want=");
        print_int((int)cid);
        uart_puts(" head=");
        print_int((int)io_cq_head);
        uart_puts(" n=");
        print_int((int)blk_stale);
        uart_puts("\n");
      }
    }

    uint64_t dt = timer_get_ms() - t0;
    if (dt > 250 && !printed_slow) {
      printed_slow = 1;
      uart_puts("[BLKSLOW] pending cid=");
      print_int((int)cid);
      uart_puts(" slot=");
      print_int((int)slot);
      uart_puts(" op=");
      uart_print_hex(blk_cur.opcode);
      uart_puts(" lba=");
      uart_print_hex(blk_cur.lba);
      uart_puts(" ms=");
      print_int((int)dt);
      uart_puts(" sq_tail=");
      print_int((int)io_sq_tail);
      uart_puts(" cq_head=");
      print_int((int)io_cq_head);
      uart_puts(" phase=");
      print_int((int)io_cq_phase);
      uart_puts("\n");
    }

    /* L67: the controller can be taken out from under an outstanding
       command.  CC.EN and CSTS.RDY are the device's own mirror of its
       state; if either clears while THIS kernel has not disabled the
       controller, the controller was reset by someone else and every
       completion in flight was destroyed with its queues.  There is nothing
       to wait for: the cid can never be posted again.  Detecting it here
       turns a 2 s stall plus a blind reset into a sub-millisecond repair,
       and (with the re-read above) a transfer that the reset aborted into a
       correct one. */
    int device_off = 0;
    if (dt > 20 && (spins & 0x3F) == 0) {
      uint32_t cc_now = nvme_regs[5];
      uint32_t csts_now = nvme_regs[7];
      if (!(cc_now & 1) || !(csts_now & 1)) {
        device_off = 1;
        blk_dev_off++;
        /* M6/L69: we have just learned that someone reset the controller
           under this command.  Bump the generation here as well as in
           nvme_reinit(): the repair can be skipped (repaired >= 3) and the
           cache must still know that this request's bytes are untrustworthy. */
        __atomic_add_fetch(&blk_dev_epoch, 1, __ATOMIC_SEQ_CST);
        if (blk_dev_off <= 6 || (blk_dev_off & 0x3F) == 0) {
          uart_puts("[BLKQ] device off cid=");
          print_int((int)cid);
          uart_puts(" op=");
          uart_print_hex(blk_cur.opcode);
          uart_puts(" lba=");
          uart_print_hex(blk_cur.lba);
          uart_puts(" since_ms=");
          print_int((int)(timer_get_ms() - blk_last_done_ms));
          uart_puts(" cc=");
          uart_print_hex(cc_now);
          uart_puts(" csts=");
          uart_print_hex(csts_now);
          uart_puts(" cap=");
          uart_print_hex(nvme_regs[0]);
          uart_puts("/");
          uart_print_hex(nvme_regs[1]);
          uart_puts(" vs=");
          uart_print_hex(nvme_regs[2]);
          uart_puts(" cc0_writes=");
          print_int((int)blk_cc_zero);
          uart_puts(" cpu=");
          print_int((int)get_cpuid());
          uart_puts(" n=");
          print_int((int)blk_dev_off);
          uart_puts("\n");
        }
      }
    }

    if (dt > 2000 || device_off) {
      uart_puts(device_off ? "[BLKQ] wedge-device-off cid=" : "[BLKQ] stall cid=");
      print_int((int)cid);
      uart_puts(" op=");
      uart_print_hex(blk_cur.opcode);
      uart_puts(" lba=");
      uart_print_hex(blk_cur.lba);
      uart_puts(" nlb=");
      print_int((int)blk_cur.nlb);
      uart_puts(" prp=");
      uart_print_hex(blk_cur.prp);
      uart_puts(" slot=");
      print_int((int)slot);
      uart_puts(" sq_tail=");
      print_int((int)io_sq_tail);
      uart_puts(" cq_head=");
      print_int((int)io_cq_head);
      uart_puts(" phase=");
      print_int((int)io_cq_phase);
      uart_puts(" cqe[cq_head].cid=");
      print_int((int)io_cq[io_cq_head].cid);
      uart_puts(" .status=");
      uart_print_hex(io_cq[io_cq_head].status);
      uart_puts(" at_slot.cid=");
      print_int((int)io_cq[slot].cid);
      uart_puts(" .status=");
      uart_print_hex(io_cq[slot].status);
      uart_puts(" last_cid=");
      print_int((int)blk_last_cid);
      uart_puts(" last_sqhead=");
      print_int((int)blk_last_sqhead);
      uart_puts(" ms_since_done=");
      print_int((int)(timer_get_ms() - blk_last_done_ms));
      uart_puts(" inside=");
      print_int((int)blk_inside);
      uart_puts(" stalls=");
      print_int((int)blk_stalls);
      uart_puts(" devoff=");
      print_int((int)blk_dev_off);
      uart_puts(" reqs=");
      print_int((int)blk_requests);
      uart_puts(" cc0=");
      print_int((int)blk_cc_zero);
      uart_puts(" cpu=");
      print_int((int)get_cpuid());
      uart_puts(" CSTS=");
      uart_print_hex(nvme_regs[7]);
      uart_puts(" CC=");
      uart_print_hex(nvme_regs[5]);
      uart_puts(" CAP=");
      uart_print_hex(nvme_regs[0]);
      uart_puts(" VS=");
      uart_print_hex(nvme_regs[2]);
      uart_puts(" INTMS=");
      uart_print_hex(nvme_regs[3]);
      uart_puts(" INTMC=");
      uart_print_hex(nvme_regs[4]);
      uart_puts("\n");

      if (!device_off)
        blk_stalls++;
      if (repaired >= 3) {
        uart_puts("[BLKQ] giving up cid=");
        print_int((int)cid);
        uart_puts(" -> I/O error (controller left freshly initialised)\n");
        return 0x7FFF;
      }
      /* Recovery, not a symptom patch: put the controller and BOTH rings back
         into a known-good state, then resubmit the same command.  A
         completion the device really did lose becomes a completed transfer,
         and a transfer the reset aborted is re-read (see `reissue`). */
      repaired++;
      reissue = 1;
      uint64_t t_rec = timer_get_ms();
      if (nvme_reinit() != 0) {
        uart_puts("[BLKQ] reinit failed cid=");
        print_int((int)cid);
        uart_puts(" -> I/O error\n");
        return 0x7FFF;
      }
      /* A fresh cid as well: the reset destroyed the old command, and any
         completion QEMU still posts for it must never match this one. */
      cmd->cid = next_io_cid();
      cid = cmd->cid;
      slot = nvme_sq_submit(cmd);
      blk_recover_us = (uint32_t)((timer_get_ms() - t_rec) * 1000);
      uart_puts("[BLKQ] recovered cid=");
      print_int((int)cid);
      uart_puts(" us=");
      print_int((int)blk_recover_us);
      uart_puts(" resets=");
      print_int((int)blk_resets);
      uart_puts("\n");
      t0 = timer_get_ms();
      printed_slow = 0;
      continue;
    }
  }
}

static uint16_t submit_io_cmd(struct nvme_cmd* cmd) {
  uint16_t slot = nvme_sq_submit(cmd);
  return nvme_wait_cid(cmd, slot);
}

/* M6/L69: is the controller enabled and ready RIGHT NOW?  Two MMIO reads.
 *
 * Why this is needed at both ends of every command: QEMU's controller reset
 * aborts the request it had in flight and still posts a SUCCESS completion for
 * it.  `nvme_wait_cid` only polls CC/CSTS once a command has been outstanding
 * for 20 ms, so a reset that lands during a FAST command is invisible: the
 * command's stale completion (success, no DMA, previous sector's bytes) is
 * consumed as if it were data, and the *next* command then detects the reset
 * and repairs.  The result is exactly one silently wrong sector per reset —
 * measured L69: a wrong FAT entry (`chain=-1` mid-file on a chain the host
 * verifies is complete), a torn page (`[TXT] IMG SUM … raw sum=0x7243B846`,
 * matching no page of the file), and a poisoned zero frame.
 *
 * Checking before the submit means a reset that landed between commands is
 * repaired with NOTHING in flight (so the repair cannot abort our own
 * transfer); checking after the completion means a reset that landed during
 * the command discards that completion instead of using it. */
static inline int nvme_ready_now(void) {
  return (nvme_regs[5] & 1) && (nvme_regs[7] & 1);
}

void virtio_blk_handle_irq(void) {
}

/* L67: repair hook for the page-in path.  A host-side controller reset can
 * leave the device disabled between requests (CC.EN=0, CSTS.RDY=0) with no
 * command outstanding, so nothing in the request path notices.  The exec-page
 * gate calls this before each of its retry reads: if the controller is not
 * enabled and ready, rebuild it.  Returns 1 when a repair was performed, 0
 * when the device was already healthy, -1 when a repair was attempted and
 * failed.  Takes the single-in-flight token, so it can never race a request. */
int virtio_blk_health(void) {
  if (!nvme_regs)
    return 0;
  if ((nvme_regs[5] & 1) && (nvme_regs[7] & 1))
    return 0;
  uart_puts("[BLKQ] health: controller not ready (cc=");
  uart_print_hex(nvme_regs[5]);
  uart_puts(" csts=");
  uart_print_hex(nvme_regs[7]);
  uart_puts("), repairing\n");
  blk_token_acquire();
  int rc = -1;
  if (!((nvme_regs[5] & 1) && (nvme_regs[7] & 1)))
    rc = nvme_reinit();
  blk_token_release();
  return (rc == 0) ? 1 : -1;
}

/* L75: every controller state change we can observe, logged.
 *
 * The task's instrument: CC, CSTS, INTMS/INTMC and the admin ring indices
 * are sampled at the timer tick (100 Hz, CPU 0) and a row is printed for
 * EVERY transition, so "the controller went away at t=NNN" is a timestamped
 * event with the register values on both sides of it instead of a
 * post-mortem inference.  Cheap: four MMIO reads per tick.
 *
 * A transition this log cannot explain (CC changing with no `[BLKQ]`
 * controller reset and no blk_cc_zero increment) means something other than
 * this driver wrote the register file -- which is exactly how the L65-L73
 * resets happened (a page-cache frame aliasing the BAR). */
static struct {
  uint32_t cc, csts, intms, intmc;
  uint16_t asq_tail, acq_head;
} mmio_snap;
static volatile uint32_t blk_mmio_changes;
static volatile uint32_t blk_mmio_rows;

void virtio_blk_watch_mmio(void) {
  if (!nvme_regs)
    return;
  uint32_t cc = nvme_regs[5];
  uint32_t csts = nvme_regs[7];
  uint32_t intms = nvme_regs[3];
  uint32_t intmc = nvme_regs[4];
  uint16_t asqt = admin_sq_tail;
  uint16_t acqh = admin_cq_head;
  if (cc == mmio_snap.cc && csts == mmio_snap.csts &&
      intms == mmio_snap.intms && intmc == mmio_snap.intmc &&
      asqt == mmio_snap.asq_tail && acqh == mmio_snap.acq_head)
    return;
  blk_mmio_changes++;
  if (blk_mmio_rows < 48 || (blk_mmio_changes & 0x3F) == 0) {
    blk_mmio_rows++;
    uart_puts("[BLKQ] mmio cc=");
    uart_print_hex(cc);
    uart_puts(" csts=");
    uart_print_hex(csts);
    uart_puts(" intms=");
    uart_print_hex(intms);
    uart_puts(" intmc=");
    uart_print_hex(intmc);
    uart_puts(" asqt=");
    print_int((int)asqt);
    uart_puts(" acqh=");
    print_int((int)acqh);
    uart_puts(" was_cc=");
    uart_print_hex(mmio_snap.cc);
    uart_puts(" was_csts=");
    uart_print_hex(mmio_snap.csts);
    uart_puts(" n=");
    print_int((int)blk_mmio_changes);
    uart_puts(" cpu=");
    print_int((int)get_cpuid());
    uart_puts(" ms=");
    print_int((int)timer_get_ms());
    uart_puts("\n");
  }
  mmio_snap.cc = cc;
  mmio_snap.csts = csts;
  mmio_snap.intms = intms;
  mmio_snap.intmc = intmc;
  mmio_snap.asq_tail = asqt;
  mmio_snap.acq_head = acqh;
}

/* L75: the data-path proof across a full re-initialisation.
 *
 * Reads one fixed, never-written 512 KiB region of the namespace twice
 * through the block cache and twice raw, in between forcing the FULL
 * re-initialisation (CAP/VS re-read, CC reprogram, queues recreated,
 * namespace revalidated) and the post-reset cache flush.  The four sums must
 * be identical: a cache frame filled across the reset would show up as
 * sum_c2 != sum_c1, an aborted DMA as sum_r2 != sum_r1, and a stale queue
 * would make the second raw read fail outright.
 *
 * Runs once per boot, 4 minutes in (well into the game's load), from the 5 s
 * sampler thread -- never from a fault path, and only with the request token
 * held across the re-initialisation itself.
 */
static uint64_t selfcheck_sum_raw(uint64_t lba, int nsec) {
  uint8_t buf[4096];
  uint64_t h = 0xcbf29ce484222325ULL;
  for (int i = 0; i < nsec; i += 8) {
    int n = (nsec - i < 8) ? (nsec - i) : 8;
    if (virtio_blk_read_raw(lba + i, buf, (uint32_t)n) != 0)
      return 0;
    for (int k = 0; k < n * 512; k++) {
      h ^= buf[k];
      h *= 0x100000001b3ULL;
    }
  }
  return h;
}

static uint64_t selfcheck_sum_cache(uint64_t lba, int nsec) {
  uint8_t buf[4096];
  uint64_t h = 0xcbf29ce484222325ULL;
  for (int i = 0; i < nsec; i += 8) {
    int n = (nsec - i < 8) ? (nsec - i) : 8;
    if (blk_cache_read(lba + i, buf, (uint32_t)n) != 0)
      return 0;
    for (int k = 0; k < n * 512; k++) {
      h ^= buf[k];
      h *= 0x100000001b3ULL;
    }
  }
  return h;
}

void virtio_blk_selfcheck(void) {
  static int done;
  static uint32_t last_reqs;
  static uint64_t last_sample, quiet_since;
  if (done || !nvme_regs || !nvme_id.valid)
    return;
  uint64_t now = timer_get_ms();
  if (now < 240000)
    return;
  /* L78: a forced controller re-initialisation is a deliberate disturbance.
     Running it at a fixed t=240 s put it in the middle of the loader's page-in
     stream (the census held the device token for the whole rebuild, a FAT
     writer waited on it for 15 s and the stall breaker fired: measured), so
     the re-init now waits for a quiet device: no completed command for
     QUIET_MS.  It still runs if the device never goes quiet (forced at 1500 s)
     and is skipped with a row after 1750 s, so the window's end is never spent
     inside a rebuild. */
  if (!last_sample) {
    last_sample = now;
    quiet_since = now;
    last_reqs = blk_requests;
  }
  if (now - last_sample >= 1000) {
    if (blk_requests != last_reqs)
      quiet_since = now;
    last_reqs = blk_requests;
    last_sample = now;
  }
  int quiet = (now - quiet_since) >= 1500;
  if (!quiet && now < 1500000)
    return;
  if (!quiet && now >= 1750000) {
    done = 1;
    struct kline ks;
    kl_init(&ks);
    kl_s(&ks, "[BLKQ] selfcheck skipped: device busy for the whole window t=");
    kl_i(&ks, (long)(now / 1000));
    kl_s(&ks, "s reqs=");
    kl_i(&ks, (long)blk_requests);
    kl_c(&ks, '\n');
    kl_emit(&ks);
    return;
  }
  uint64_t lba = (nvme_id.nsze > 32768) ? nvme_id.nsze - 8192 : 0;
  int nsec = 1024;
  uint64_t c1 = selfcheck_sum_cache(lba, nsec);
  uint64_t r1 = selfcheck_sum_raw(lba, nsec);
  int rr;
  /* The sums above take the token themselves (they are cache/raw reads), so
     the rebuild's token is taken here, with a deadline: a busy device means
     "next census", never a spin inside the 5 s census. */
  if (!blk_token_try_acquire(200))
    return;
  done = 1;
  uint64_t t0 = timer_get_ms();
  rr = nvme_reinit();
  blk_token_release();
  uint64_t ms = timer_get_ms() - t0;
  uint64_t c2 = selfcheck_sum_cache(lba, nsec);
  uint64_t r2 = selfcheck_sum_raw(lba, nsec);
  uart_puts("[BLKQ] selfcheck lba=");
  uart_print_hex(lba);
  uart_puts(" n=");
  print_int(nsec);
  uart_puts(" cache1=");
  uart_print_hex(c1);
  uart_puts(" cache2=");
  uart_print_hex(c2);
  uart_puts(" raw1=");
  uart_print_hex(r1);
  uart_puts(" raw2=");
  uart_print_hex(r2);
  uart_puts(" reinit_rc=");
  print_int(rr);
  uart_puts(" ms=");
  print_int((int)ms);
  uart_puts(" match=");
  print_int((c1 == c2 && r1 == r2 && r1 != 0) ? 1 : 0);
  uart_puts("\n");
}

/* L78: the block-stress probe (RW_BLK_STRESS=1), survivable shape.
 *
 * L75 shipped this as a thread that issued 24 reads + 3 write-verifies in a
 * tight round, took the L55 single-in-flight token with the unbounded
 * `blk_token_acquire()`, shared one 4 KiB stack buffer across the round, and
 * then `safe_wfi()`-spun for a second.  It made ~70 s into the game's load and
 * then stopped.  The L78 shape is deliberately small and bounded:
 *
 *   - ONE device operation in flight.  `stress_inflight` is asserted before
 *     every op and cleared after it; the driver is single-inflight and the
 *     probe respects that instead of pretending to be a deep queue.
 *   - ONE operation per `BKS_OP_MS` (200 ms -> 5 ops/s).  The game's plateau
 *     is ~150 device ops/s, so the probe is ~3 % of the device's work and
 *     cannot starve the loader's page-ins.
 *   - the token is taken with a DEADLINE (`blk_token_try_acquire`): if the
 *     game is mid-transfer for longer than `BKS_TOKEN_WAIT_MS`, the probe
 *     counts `busy` and yields.  It never spins on the token -- that is the
 *     L75 stall, and an unbounded wait there also parks a CPU in `safe_wfi()`.
 *   - between ops the thread naps off the run queue for 250 ms
 *     (stress_delay_ms: process_nap_ms, H8-root; it used to halt in a loop).
 *   - every failure is a counted, bounded row and the probe CONTINUES:
 *     `busy` (token timeout), `skip` (device being repaired / bad geometry),
 *     `bad` (submit error), `mismatch` (write-verify did not read back), and
 *     `slow` (one op over `BKS_SLOW_MS`, followed by a back-off).  Nothing
 *     retries in a loop and nothing holds a lock across more than one command.
 *   - write-verify only touches a cluster whose FAT entry is 0
 *     (`fat16_lba_scratch_geom` + the entry read below), drops the block cache
 *     for the sector after the raw write, and writes back exactly the bytes it
 *     read.  It can therefore never stamp a live FAT/dir/data sector, and it
 *     cannot leave a stale cached page behind for a later allocation.
 */
#ifdef RW_BLK_STRESS
#define BKS_OP_MS 250         /* one op per 250 ms: <= 4 device ops/s */
#define BKS_TOKEN_WAIT_MS 60  /* skip, never spin, if the game owns the token */
#define BKS_SLOW_MS 2000      /* one op this slow is a row + a back-off */
#define BKS_BACKOFF_MS 5000
#define BKS_ROW_MS 60000
#define BKS_WV_EVERY 8        /* every 8th op is a write-verify */
#define BKS_FAIL_ROWS 32      /* bounded detail rows per counter */

static uint32_t stress_seed = 0x9E3779B9u;
static volatile uint32_t stress_reads, stress_writes, stress_bad,
    stress_mismatch, stress_busy, stress_skipped, stress_slow, stress_ops,
    stress_inflight, stress_rows, stress_bad_rows, stress_mismatch_rows;

static uint32_t stress_rnd(void) {
  stress_seed = stress_seed * 1664525u + 1013904223u;
  return stress_seed >> 8;
}

/* Wait `ms` off the run queue (H8-root; cp-fault "What is left": the last
 * kernel task that halted in a loop).  It used to halt until the next
 * interrupt in a loop, which holds its CPU for the whole wait and, between
 * halts, leaves the task READY, so every idle CPU's pick scan found it first
 * (the H7-16/H7-17 cost vmzero had).  process_nap_ms() parks it BLOCKED with
 * a deadline, as vmzero and the ext2 flusher do now.  (The L78 windows that
 * died with a SEC-4 canary panic after a kernel thread called arch_yield()
 * BLOCKED predate C6-p7b's kernel-stack pin, which made a kernel task's
 * BLOCKED yield safe; vmzero has napped this way in every game boot since
 * integ25.)  A nap can end early on a stray wake: loop to the deadline.
 * Every caller has released the block token. */
static void stress_delay_ms(uint32_t ms) {
  extern void process_nap_ms(uint32_t ms);
  uint64_t t0 = timer_get_ms();
  for (uint64_t el; (el = timer_get_ms() - t0) < ms;)
    process_nap_ms((uint32_t)(ms - el));
}

/* The probe's own submit path, called with the token HELD (never through
 * virtio_blk_read_raw/write_raw, which would take it again).  One command per
 * sector; a nonzero status is returned to the caller, never retried here. */
static int stress_read_locked(uint64_t lba, uint8_t *buf, uint32_t nsec) {
  for (uint32_t i = 0; i < nsec; i++) {
    struct nvme_cmd cmd = {0};
    cmd.opcode = 0x02; /* Read */
    cmd.nsid = 1;
    cmd.cid = next_io_cid();
    cmd.prp1 = kimg_pa(&bounce_buf[0]);
    cmd.cdw10 = (uint32_t)(lba + i);
    cmd.cdw11 = (uint32_t)((lba + i) >> 32);
    cmd.cdw12 = 0; /* 1 block */
    uint16_t status = submit_io_cmd(&cmd);
    if (status != 0)
      return -1;
    memcpy(buf + (i * 512), (const void *)&bounce_buf[0], 512);
  }
  return 0;
}

static int stress_write_locked(uint64_t lba, const uint8_t *buf) {
  struct nvme_cmd cmd = {0};
  memcpy((void *)&bounce_buf[0], buf, 512);
  cmd.opcode = 0x01; /* Write */
  cmd.nsid = 1;
  cmd.cid = next_io_cid();
  cmd.prp1 = kimg_pa(&bounce_buf[0]);
  cmd.cdw10 = (uint32_t)lba;
  cmd.cdw11 = (uint32_t)(lba >> 32);
  cmd.cdw12 = 0;
  return submit_io_cmd(&cmd) == 0 ? 0 : -1;
}

static void stress_row(const char *tag, uint64_t now) {
  /* kline + one uart_puts: the console is shared with the game's own rows and
     a record built from many puts is shredded at every call boundary (the L75
     run lost its `[BKS] start` row that way). */
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[BKS] ");
  kl_s(&kl, tag);
  kl_s(&kl, " t=");
  kl_i(&kl, (long)(now / 1000));
  kl_s(&kl, "s ops=");
  kl_i(&kl, (long)stress_ops);
  kl_s(&kl, " reads=");
  kl_i(&kl, (long)stress_reads);
  kl_s(&kl, " write_verify=");
  kl_i(&kl, (long)stress_writes);
  kl_s(&kl, " bad=");
  kl_i(&kl, (long)stress_bad);
  kl_s(&kl, " mismatch=");
  kl_i(&kl, (long)stress_mismatch);
  kl_s(&kl, " busy=");
  kl_i(&kl, (long)stress_busy);
  kl_s(&kl, " skip=");
  kl_i(&kl, (long)stress_skipped);
  kl_s(&kl, " slow=");
  kl_i(&kl, (long)stress_slow);
  kl_s(&kl, " inflight=");
  kl_i(&kl, (long)stress_inflight);
  kl_c(&kl, '\n');
  kl_emit(&kl);
  stress_rows++;
}

/* One op.  Returns when the op is done or refused; never loops on failure. */
/* Static, not stack: the probe is single-inflight (asserted below), so these
 * are private to the one op in flight; a 4 KiB local on a kernel thread's
 * stack is a canary waiting to be smashed, and the L78 P2 window died with
 * `KERNEL PANIC: stack smashing detected` at t=244 s. */
static uint8_t stress_buf[4096];
static uint8_t stress_back[512];
static uint8_t stress_fat[512];

static void stress_one_op(void) {
  uint8_t *buf = stress_buf, *back = stress_back;
  uint64_t wrote_lba = 0;
  int wrote_ok = 0;
  uint64_t tail = (nvme_id.nsze > 65536) ? nvme_id.nsze - 16384 : 0;
  if (!nvme_regs || !nvme_id.valid || !tail) {
    stress_skipped++;
    return;
  }
  /* Bound 1 of 2: the probe never has two operations outstanding. */
  if (stress_inflight) {
    stress_skipped++;
    return;
  }
  /* Bound 2: take the token with a deadline; a busy device is a skip. */
  if (!blk_token_try_acquire(BKS_TOKEN_WAIT_MS)) {
    stress_busy++;
    return;
  }
  stress_inflight = 1;
  stress_ops++;
  uint64_t t0 = timer_get_ms();
  if (!nvme_ready_now()) {
    /* The game's own page-in path is repairing the controller; leave the
       token immediately rather than forcing a second re-initialisation. */
    stress_skipped++;
  } else if ((stress_ops % BKS_WV_EVERY) == 0) {
    /* Write-verify: one sector, only in an unallocated cluster. */
    uint64_t lba = tail + (stress_rnd() % 8192);
    uint64_t fat_sec = 0, cluster = 0;
    uint32_t off = 0;
    uint8_t *fs = stress_fat;
    int free_ok = 0;
    if (fat16_lba_scratch_geom(lba, &fat_sec, &off, &cluster) &&
        stress_read_locked(fat_sec, fs, 1) == 0) {
      uint16_t entry = (uint16_t)(fs[off] | ((uint16_t)fs[off + 1] << 8));
      free_ok = (entry == 0x0000);
    }
    if (!free_ok) {
      stress_skipped++; /* allocated (or unreadable): never write there */
    } else if (stress_read_locked(lba, buf, 1) != 0) {
      stress_bad++;
      if (stress_bad_rows++ < BKS_FAIL_ROWS) {
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[BKS] read failed lba=");
        kl_hex(&kl, (unsigned long)lba);
        kl_s(&kl, " bad=");
        kl_i(&kl, (long)stress_bad);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    } else if (stress_write_locked(lba, buf) != 0) {
      stress_bad++;
      if (stress_bad_rows++ < BKS_FAIL_ROWS) {
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[BKS] write failed lba=");
        kl_hex(&kl, (unsigned long)lba);
        kl_s(&kl, " bad=");
        kl_i(&kl, (long)stress_bad);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    } else {
      /* The verify read stays raw (no cache), so it can run under the same
         token; the cache invalidation must NOT: blk_cache_invalidate takes
         fill_lock and bucket locks, and a cache fill owns those before it
         ever asks for the device token -- taking them while holding the token
         is the lock order that wedged the census (measured: [STALLBREAK]
         on a wr_lock after a 15 s token hold).  Do it after the release. */
      wrote_lba = lba;
      wrote_ok = 1;
      if (stress_read_locked(lba, back, 1) != 0) {
        stress_bad++;
      } else {
        int same = 1;
        for (int k = 0; k < 512; k++) {
          if (buf[k] != back[k]) {
            same = 0;
            break;
          }
        }
        if (same) {
          stress_writes++;
        } else {
          stress_mismatch++;
          if (stress_mismatch_rows++ < BKS_FAIL_ROWS) {
            /* One row, then continue: a mismatch is data for the report, not
               a reason to retry or to stop the probe. */
            struct kline kl;
            kl_init(&kl);
            kl_s(&kl, "[BKS] verify MISMATCH lba=");
            kl_hex(&kl, (unsigned long)lba);
            kl_s(&kl, " n=");
            kl_i(&kl, (long)stress_mismatch);
            kl_s(&kl, " (logged, continuing)\n");
            kl_emit(&kl);
          }
        }
      }
    }
  } else {
    /* Random 512..4096-byte read over the same free-tail window. */
    uint64_t lba = tail + (stress_rnd() % 8192);
    uint32_t nsec = 1u << (stress_rnd() % 4);
    if (lba + nsec > nvme_id.nsze) {
      stress_skipped++;
    } else if (stress_read_locked(lba, buf, nsec) != 0) {
      stress_bad++;
      if (stress_bad_rows++ < BKS_FAIL_ROWS) {
        struct kline kl;
        kl_init(&kl);
        kl_s(&kl, "[BKS] read failed lba=");
        kl_hex(&kl, (unsigned long)lba);
        kl_s(&kl, " nsec=");
        kl_i(&kl, (long)nsec);
        kl_s(&kl, " bad=");
        kl_i(&kl, (long)stress_bad);
        kl_c(&kl, '\n');
        kl_emit(&kl);
      }
    } else {
      stress_reads++;
    }
  }
  uint64_t dt = timer_get_ms() - t0;
  stress_inflight = 0;
  blk_token_release();
  if (wrote_ok)
    blk_cache_invalidate(wrote_lba, 1);  /* token not held: see above */
  if (dt > BKS_SLOW_MS) {
    /* A single slow op is a row; the caller backs off for a few rounds so a
       recovering device is not hammered while it re-initialises. */
    stress_slow++;
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[BKS] slow op_ms=");
    kl_i(&kl, (long)dt);
    kl_s(&kl, " slow=");
    kl_i(&kl, (long)stress_slow);
    kl_s(&kl, " (backing off)\n");
    kl_emit(&kl);
    stress_delay_ms(BKS_BACKOFF_MS);
  }
}

/* Its own kernel thread, started by the driver, mostly asleep. */
static void blk_stress_thread(void *arg) {
  (void)arg;
  /* Let boot settle, then announce the shape so a run proves the probe that
     ran is this one (the row names every bound). */
  stress_delay_ms(BKS_ROW_MS);
  {
    struct kline kl;
    kl_init(&kl);
    kl_s(&kl, "[BKS] start ops_per_s=");
    kl_i(&kl, 1000 / BKS_OP_MS);
    kl_s(&kl, " token_wait_ms=");
    kl_i(&kl, BKS_TOKEN_WAIT_MS);
    kl_s(&kl, " max_inflight=1 wv_every=");
    kl_i(&kl, BKS_WV_EVERY);
    kl_s(&kl, " window=");
    kl_i(&kl, 8192);
    kl_s(&kl, " tail_off=");
    kl_i(&kl, 16384);
    kl_c(&kl, '\n');
    kl_emit(&kl);
  }
  uint64_t last_row = timer_get_ms();
  for (;;) {
    stress_one_op();
    uint64_t now = timer_get_ms();
    if (now - last_row >= BKS_ROW_MS) {
      last_row = now;
      stress_row("alive", now);
    }
    /* The rate limit: napping for 250 ms, four ops a second. */
    stress_delay_ms(BKS_OP_MS);
  }
}

void virtio_blk_stress_start(void) {
  extern int process_create_kernel(void (*entry)(void *), void *arg);
  process_create_kernel(blk_stress_thread, 0);
}
#else
void virtio_blk_stress_tick(void) {
}

void virtio_blk_stress_start(void) {
}
#endif

/* L67: the census controller-state row (see the header).  Reads only. */
void virtio_blk_diag_row(void) {
  if (!nvme_regs)
    return;
  /* Skip 5 NVMe BAR0 MMIO reads + 39 console calls (and avoided kconsole
     dropped-line summary churn) when CONS_D_BLKD is masked off. */
  if (cons_diag_mask & CONS_D_BLKD) {
    uart_puts("[BLKD] cc=");
    uart_print_hex(nvme_regs[5]);
    uart_puts(" csts=");
    uart_print_hex(nvme_regs[7]);
    uart_puts(" cap=");
    uart_print_hex(nvme_regs[0]);
    uart_puts("/");
    uart_print_hex(nvme_regs[1]);
    uart_puts(" vs=");
    uart_print_hex(nvme_regs[2]);
    uart_puts(" regs=");
    uart_print_hex((uint64_t)(uintptr_t)nvme_regs);
    uart_puts(" reqs=");
    print_int((int)blk_requests);
    uart_puts(" stalls=");
    print_int((int)blk_stalls);
    uart_puts(" devoff=");
    print_int((int)blk_dev_off);
    uart_puts(" cc0=");
    print_int((int)blk_cc_zero);
    uart_puts(" cc0_ms=");
    print_int((int)blk_cc_zero_ms);
    uart_puts(" resets=");
    print_int((int)blk_resets);
    uart_puts(" pre=");
    print_int((int)blk_prerepair);
    uart_puts(" recover_us=");
    print_int((int)blk_recover_us);
    /* L75: the frame pool's own state, on the same timeline as the device. */
    uart_puts(" fr_used=");
    print_int(frame_used_count());
    uart_puts(" fr_high=");
    print_int(frame_high_water());
    uart_puts(" hole=");
    print_int(frame_hole_allocs());
    uart_puts(" fr_hi=");
    print_int((int)frame_hi_allocs());
    uart_puts(" mmio=");
    print_int((int)blk_mmio_changes);
    uart_puts("\n");
  }
  /* cp-fat: token wait-time distribution on the census timeline (only
     when it changed). */
  {
    extern void blk_token_wait_row(void);
    blk_token_wait_row();
  }
}

int virtio_blk_init(void) {
  spinlock_init(&blk_lock);
  spinlock_init(&blk_request_lock);

  // Scan PCI bus for primary NVMe controller
  int found = 0;
  uint8_t nvme_bus = 0, nvme_slot = 0, nvme_func = 0;
  for (uint32_t bus = 0; bus < 256 && !found; bus++) {
    for (uint32_t slot = 0; slot < 32 && !found; slot++) {
      uint32_t id0 = pci_read_config(bus, slot, 0, 0);
      if ((id0 & 0xFFFF) == 0xFFFF) continue;
      uint32_t hdr = pci_read_config(bus, slot, 0, 0x0C);
      uint8_t nfuncs = ((hdr >> 16) & 0x80) ? 8 : 1;
      for (uint8_t fn = 0; fn < nfuncs; fn++) {
        uint32_t id = pci_read_config(bus, slot, fn, 0);
        if ((id & 0xFFFF) == 0xFFFF) continue;
        uint32_t class_rev = pci_read_config(bus, slot, fn, 0x08);
        uint8_t base_class = (class_rev >> 24) & 0xFF;
        uint8_t sub_class = (class_rev >> 16) & 0xFF;
        if (base_class == 0x01 && sub_class == 0x08) {
          nvme_bus = (uint8_t)bus;
          nvme_slot = (uint8_t)slot;
          nvme_func = fn;
          found = 1;
          break;
        }
      }
    }
  }

  if (!found) {
    uart_puts("NVMe controller not found on PCI bus!\n");
    return -1;
  }

  uart_puts("Found NVMe controller on PCI bus!\n");

  uart_puts("PCI Config Space of NVMe:\n");
  for (int i = 0; i < 16; i++) {
    uart_print_hex(pci_read_config(nvme_bus, nvme_slot, nvme_func, i * 4));
    uart_puts(" ");
    if ((i + 1) % 4 == 0) uart_puts("\n");
  }

  // Do NOT reprogram BAR0 to a safe 32-bit physical address. Keep the original high 64-bit BAR address assigned by UEFI/OVMF.
  // pci_write_config(nvme_bus, nvme_slot, 0, 0x10, 0xE0000000);
  // pci_write_config(nvme_bus, nvme_slot, 0, 0x14, 0x00000000); // Clear high 32-bits

  // Enable Memory Space and Bus Mastering
  uint32_t cmd = pci_read_config(nvme_bus, nvme_slot, nvme_func, 0x04);
  pci_write_config(nvme_bus, nvme_slot, nvme_func, 0x04, cmd | 0x06);

  // Read BAR0 back to verify
  uint32_t bar0_low = pci_read_config(nvme_bus, nvme_slot, nvme_func, 0x10);
  uint32_t bar0_high = pci_read_config(nvme_bus, nvme_slot, nvme_func, 0x14);
  uint64_t nvme_regs_phys = (bar0_low & 0xFFFFFFF0) | ((uint64_t)bar0_high << 32);

  /* P1 (S4): the register file is an uncached ioremap window (PML4[257],
     shared by every root).  It used to re-point identity PD7[480] at VA
     0x1FC000000, which hid the RAM at that physical 2 MiB and was not
     reachable from a root without the identity map. */
  nvme_regs = (volatile uint32_t *)ioremap(nvme_regs_phys, 0x4000);

  uart_puts("NVMe BAR0 Phys: ");
  uart_print_hex(nvme_regs_phys);
  uart_puts(" (Mapped to Virtual: ");
  uart_print_hex((uint64_t)nvme_regs);
  uart_puts(")\n");

  /* L75: say out loud whether the pool's own extent covers the BAR (it must
     not: that is the L65-L73 bug, where a page-cache frame was the
     controller's register file).  P1 (S4): the window no longer shadows any
     RAM (ioremap area), so there is no shadow range to reserve. */
  {
    extern int frame_hole_allocs(void);
    uint64_t win = nvme_regs_phys & 0xFFFFFFFFFFE00000ULL;
    uart_puts("[BLKQ] mmio win=");
    uart_print_hex(win);
    uart_puts("-");
    uart_print_hex(win + 0x200000);
    uart_puts(" bar_in_pool=");
    /* A BAR inside the frame pool is the whole bug; the extents put the pool
       at 0x20000000-0x70000000 and 0x100000000-0x200000000 with the MMIO
       shadow reserved, so this must read 0. */
    print_int(frame_phys_in_pool(win));
    /* And the physical page really is the controller: read CAP through the
       identity map of the window's own physical address and compare with the
       register file.  Equal means "this RAM frame would have been the NVMe
       BAR", which is what the old pool (extent 1 = 0x80000000..) handed out.
       Skip when OVMF places the 64-bit NVMe BAR above 4 GiB (e.g. alongside
       a 32 GiB ReBAR GPU where PCI MMIO lands far above DMAP), since normal
       NVMe MMIO always uses the ioremap()'d nvme_regs pointer. */
    static const uint64_t NVME_DMAP_ALIAS_LIMIT = 0x100000000ULL;
    uart_puts(" alias_read=");
    if (win < NVME_DMAP_ALIAS_LIMIT) {
      uart_print_hex(*(volatile uint32_t *)phys_to_virt(win));
    } else {
      uart_puts("n/a(hi64)");
    }
    uart_puts(" cap=");
    uart_print_hex(nvme_regs[0]);
    uart_puts(" hole_allocs=");
    print_int(frame_hole_allocs());
    uart_puts("\n");
  }

#ifdef RW_ALIAS_PROBE
  /* L75 diagnostic (never in a shipped build): if the frame pool still
     covers the BAR's physical page, a plain 4 KiB memory write into the
     frame the allocator would hand out IS a write to AQA/ASQ/ACQ/CC.  This
     is the direct reproducer for the L65-L73 resets: no MMIO instruction,
     just a page write. */
  {
    uint64_t awin = nvme_regs_phys & 0xFFFFFFFFFFE00000ULL;
    uart_puts("[BLKQ] alias-probe pa=");
    uart_print_hex(awin);
    uart_puts(" cc_before=");
    uart_print_hex(nvme_regs[5]);
    uart_puts(" csts_before=");
    uart_print_hex(nvme_regs[7]);
    uart_puts("\n");
    /* 32-bit stores, exactly what a page-cache memcpy ends up doing. */
    for (int i = 0; i < 1024; i++)
      ((volatile uint32_t *)phys_to_virt(awin))[i] = 0;
    uart_puts("[BLKQ] alias-probe wrote 4 KiB of zeros (32-bit stores) through the pool frame; cc_after=");
    uart_print_hex(nvme_regs[5]);
    uart_puts(" csts_after=");
    uart_print_hex(nvme_regs[7]);
    uart_puts(" pa_cc_read=");
    uart_print_hex(*(volatile uint32_t *)phys_to_virt(awin + 0x14));
    uart_puts(" pa_cap_read=");
    uart_print_hex(*(volatile uint32_t *)phys_to_virt(awin));
    uart_puts(" bar_cc_read=");
    uart_print_hex(nvme_regs[0]);
    uart_puts("\n");
  }
#endif

  // Reset/Disable Controller
  nvme_regs[5] = 0; // CC = 0 (disables controller)
  uart_puts("Resetting controller, waiting for CSTS.RDY = 0...\n");
  int wait_loops = 0;
  while (nvme_regs[7] & 1) { // Wait for CSTS.RDY = 0
    __asm__ volatile("pause");
    wait_loops++;
    if (wait_loops == 10000000) {
      uart_puts("CSTS=");
      uart_print_hex(nvme_regs[7]);
      uart_puts(" CC=");
      uart_print_hex(nvme_regs[5]);
      uart_puts("\n");
      wait_loops = 0;
    }
  }
  uart_puts("Controller reset complete!\n");

  // Configure Admin Queues
  // AQA: ASQS = 1 (2 entries), ACQS = 1 (2 entries)
  nvme_regs[9] = 0x00010001;

  // Initialize Admin Queue memory
  for (int i = 0; i < 2; i++) {
    admin_cq[i].cid = 0xFFFF;
    io_cq[i].cid = 0xFFFF;
  }

  // ASQ
  uint64_t admin_sq_phys = kimg_pa(&admin_sq);
  nvme_regs[10] = (uint32_t)admin_sq_phys;
  nvme_regs[11] = (uint32_t)(admin_sq_phys >> 32);
  (void)nvme_regs[11]; // Flush write

  // ACQ
  uint64_t admin_cq_phys = kimg_pa(&admin_cq);
  nvme_regs[12] = (uint32_t)admin_cq_phys;
  nvme_regs[13] = (uint32_t)(admin_cq_phys >> 32);
  (void)nvme_regs[13]; // Flush write

  // Configure CC: EN=1, CSS=0 (NVM), MPS=CAP.MPSMIN, AMS=0,
  // IOSQES=6 (64-byte commands, bits 19:16), IOCQES=4 (16-byte
  // completions, bits 23:20).  L75: the fields are derived from CAP here and
  // re-derived by nvme_admin_enable() on every re-initialisation, so the boot
  // path and the recovery path cannot encode them differently.
  nvme_read_cap();
  {
    uint32_t cc_boot = 1u | ((nvme_id.mpsmin & 0x7) << 7) |
                       (6u << 16) | (4u << 20);
    nvme_regs[5] = cc_boot;
    (void)nvme_regs[5]; // Flush write
  }

  // Wait for CSTS.RDY = 1
  uart_puts("Enabling controller... CC=");
  uart_print_hex(nvme_regs[5]);
  uart_puts(" CSTS=");
  uart_print_hex(nvme_regs[7]);
  uart_puts("\n");

  wait_loops = 0;
  while (!(nvme_regs[7] & 1)) {
    __asm__ volatile("pause");
    wait_loops++;
    if (wait_loops == 10000000) {
      uart_puts("CSTS=");
      uart_print_hex(nvme_regs[7]);
      uart_puts(" CC=");
      uart_print_hex(nvme_regs[5]);
      uart_puts("\n");
      wait_loops = 0;
    }
  }
  uart_puts("Controller enabled successfully!\n");

  // Determine Doorbell Stride
  uint32_t dstrd = (nvme_regs[1] >> 0) & 0xF;
  uint32_t stride_words = (4 << dstrd) / 4;

  admin_sq_db = &nvme_regs[1024 + 0 * 2 * stride_words];
  admin_cq_db = &nvme_regs[1024 + (0 * 2 + 1) * stride_words];
  io_sq_db    = &nvme_regs[1024 + 1 * 2 * stride_words];
  io_cq_db    = &nvme_regs[1024 + (1 * 2 + 1) * stride_words];

  /* L55: one place creates CQ/SQ 1 (also used by the reset path).  The ring
     is cleared first: a fresh controller's CQ phase starts at 1 and every
     entry must read "not written" until the device posts into it. */
  for (int i = 0; i < NVME_IOQ_DEPTH; i++) {
    io_cq[i].result = 0;
    io_cq[i].rsvd = 0;
    io_cq[i].sq_head = 0;
    io_cq[i].sq_id = 0;
    io_cq[i].cid = 0xFFFF;
    io_cq[i].status = 0;
    io_sq[i].cid = 0xFFFF;
  }
  io_sq_tail = 0;
  io_cq_head = 0;
  io_cq_phase = 1;
  int qcreat = nvme_io_queues_create();
  uart_puts("[BLKI] nvme ioq depth=");
  print_int(NVME_IOQ_DEPTH);
  uart_puts(" sq_tail=");
  print_int((int)io_sq_tail);
  uart_puts(" cq_head=");
  print_int((int)io_cq_head);
  uart_puts(" phase=");
  print_int((int)io_cq_phase);
  uart_puts(" sq_db=");
  uart_print_hex((uint64_t)io_sq_db);
  uart_puts(" cq_db=");
  uart_print_hex((uint64_t)io_cq_db);
  uart_puts(" create=");
  print_int(qcreat);
  uart_puts("\n");
  if (qcreat != 0) return -1;

  /* L75: the namespace geometry is the controller's answer, not a constant.
     Record it once at boot (and again on every re-initialisation) so a read
     past the end of the namespace is a driver bug, not a device surprise. */
  if (nvme_ns_validate(1) != 0) {
    uart_puts("NVMe namespace validation failed!\n");
    return -1;
  }

  {
    extern int x64_nvme_blk_read_ns1(void *ctx, uint64_t sector, void *buf, uint32_t count);
    extern int x64_nvme_blk_write_ns1(void *ctx, uint64_t sector, const void *buf, uint32_t count);
    struct blkdev_ops ns1_ops = { x64_nvme_blk_read_ns1, x64_nvme_blk_write_ns1 };
    g_primary_blkdev_id = blkdev_register(BLKDEV_BUS_NVME, nvme_ctrl_model,
                                          nvme_id.nsze, 512, 0, 0, &ns1_ops, NULL);
    g_boot_blkdev_id = g_primary_blkdev_id;
  }

  nvme_ns2_probe(); /* cp/ext2: optional data disk (namespace 2); silent when absent */
  {
    extern void nvme_extra_probe(uint8_t prim_bus, uint8_t prim_slot, uint8_t prim_func);
    nvme_extra_probe(nvme_bus, nvme_slot, nvme_func);
  }
  uart_puts("NVMe driver initialized successfully!\n");
  virtio_blk_stress_start();
  return 0;
}

/* L55: single-in-flight token.  It is a plain flag, not a lock: it is never
 * held while a *lock* is held across the device wait, so the spinlock stall
 * breaker (which frees a lock whose owner stopped taking timer interrupts)
 * cannot admit a second driver entrant — the exact mechanism that used to
 * desynchronize the completion ring.  A waiter POLLS (cp-fat, see below).
 *
 * cp-fat (P9-8): WHO holds it.  The token is shared by the boot volume (FAT,
 * namespace 1) and the cp/ext2 data disk (namespace 2), and a FAT directory
 * operation (rename, unlink, create) takes it while holding fat_lock.  A token
 * whose holder never runs again therefore surfaces as a fat_lock (or ext2_lock)
 * wedge whose owner is "RUNNING" on a CPU that is only halting here, with no
 * [BLKQ] row, because the waiter never reaches a device wait.  Measured shape:
 * [YLOCK-OWNER] fat_lock pid=10 cpu=4 ost=3 osys=23 with CPU 4 in HLT.  The
 * waiter names the holder after BLK_TOKEN_REPORT_MS; the wait itself is not
 * bounded (a FAT metadata write has no error path that leaves the volume
 * consistent), so this is evidence, not recovery. */
#define BLK_TOKEN_REPORT_MS 2000u
static volatile int32_t blk_tok_pid = -1;   /* holder's pid, -1 = none */
static volatile int32_t blk_tok_cpu = -1;   /* holder's CPU at acquire */
static volatile uint64_t blk_tok_ms;        /* acquire time */
static volatile uint64_t blk_tok_site;      /* acquire return address */
static volatile uint32_t blk_tok_long_waits; /* waits past the report mark */

static void blk_token_note_owner(uint64_t site) {
  uint32_t c = get_cpuid();
  blk_tok_cpu = (int32_t)c;
  blk_tok_pid = (c < MAX_CPUS) ? cpu_current_pids[c] : -1;
  blk_tok_ms = timer_get_ms();
  blk_tok_site = site;
}

/* One record: the token's holder, where (if anywhere) it is running, and the
 * caller's own context.  Usable from any context (no lock taken; the fields
 * are a racy snapshot, which is all a wedge report needs). */
void blk_token_diag_row(const char *why) {
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[BLKTOK] ");
  kl_s(&kl, why ? why : "state");
  kl_s(&kl, " in_use=");
  kl_i(&kl, (long)blk_in_use);
  kl_s(&kl, " inside=");
  kl_i(&kl, (long)blk_inside);
  int32_t hp = blk_tok_pid;
  kl_s(&kl, " holder pid=");
  kl_i(&kl, (long)hp);
  kl_s(&kl, " cpu=");
  kl_i(&kl, (long)blk_tok_cpu);
  if (blk_in_use) {
    kl_s(&kl, " held_ms=");
    kl_i(&kl, (long)(timer_get_ms() - blk_tok_ms));
  }
  kl_s(&kl, " site=");
  kl_hex(&kl, blk_tok_site);
  struct process *hpcb = (hp >= 0) ? process_get_pcb((int)hp) : 0;
  if (hpcb) {
    kl_s(&kl, " st=");
    kl_i(&kl, (long)hpcb->state);
    kl_s(&kl, " kern=");
    kl_i(&kl, (long)hpcb->is_kernel_process);
    kl_s(&kl, " osys=");
    kl_i(&kl, (long)hpcb->last_syscall);
  }
  /* Is the holder on a CPU right now?  -1: on none (preempted or lost). */
  int on = -1;
  if (hp >= 0)
    for (uint32_t c = 0; c < MAX_CPUS; c++)
      if (cpu_current_pids[c] == hp) { on = (int)c; break; }
  kl_s(&kl, " on_cpu=");
  kl_i(&kl, (long)on);
  uint32_t me = get_cpuid();
  kl_s(&kl, " me pid=");
  kl_i(&kl, (long)((me < MAX_CPUS) ? cpu_current_pids[me] : -1));
  kl_s(&kl, " cpu=");
  kl_i(&kl, (long)me);
  kl_s(&kl, " holds=");
  kl_s(&kl, lock_audit_held_outermost());
  kl_s(&kl, " long_waits=");
  kl_i(&kl, (long)blk_tok_long_waits);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

/* cp-fat (P9-8): the token wait.
 *
 * It was safe_wfi() in a loop, rechecking only at the CPU's next interrupt,
 * and blk_token_release() woke nobody.  On x86_64 an AP's only periodic
 * interrupt was CPU 0's broadcast 0x81, and CPU 0 stops sending it whenever it
 * spins in ylock_acquire inside a syscall (SFMASK masks IF).  The waiter here
 * usually holds the very lock CPU 0 spins on (fat_lock / fat_wr_lock around
 * directory and FAT-sector I/O, ext2_lock around ext2 I/O): the token was
 * released, the halted holder never woke, nothing moved again.  Measured with
 * linux_probe_fatren (3 of 4 boots wedged): CPU 0 RFL=0x97 spinning on
 * fat_wr_lock, the holder in HLT here, [BLKTOK] in_use=0.
 *
 * C1-k6 (9d47b051) bounds every task halt to 1 ms (safe_wfi arms this CPU's
 * one-shot), which ends the wedge by itself.  On top of that, with
 * BLK_TOKEN_RELEASE_WAKE (default on): a USER waiter that finds the token
 * busy twice registers its CPU in blk_tok_sleepers and halts; the release
 * sends a directed 0x81 to every registered CPU, so the waiter sees the token
 * in microseconds instead of at the next 1 ms bound (linux_probe_fatren on
 * integ10 + 9d47b051: +30-45 % FAT ops, halted waits 0.1-1 ms instead of
 * >= 1 ms.  A 50 us pause-spin before the halt was measured too: renames a
 * little faster, but 4x the wake IPIs and up to 50 us of burnt vCPU per
 * wait, and Venus/P9 boots are vCPU-bound, so there is none).  Registration and the last recheck run with
 * interrupts off and safe_wfi() halts with "sti; hlt", so a wake sent in
 * between is held pending and ends the halt: no lost wake.  (0x81 on a CPU
 * whose user thread is in kernel mode only ends the halt -- trap.c returns at
 * once.)  A KERNEL TASK never registers: 0x81 on a kernel task is a
 * reschedule, which preempted the ext2 flusher holding ext2_lock while every
 * other CPU spun unpreemptibly on it (measured: [YLOCK-OWNER] ext2_lock pid=1
 * ost=2), and a task resumed elsewhere would clear a bit no longer its own.
 * Kernel tasks halt in plain safe_wfi(), bounded by C1-k6.  The caller's
 * interrupt state is restored on the way out. */
#ifndef BLK_TOKEN_RELEASE_WAKE
#define BLK_TOKEN_RELEASE_WAKE 1
#endif
static volatile uint32_t blk_tok_sleepers;   /* CPUs halted on the token */
/* Wait-time distribution (all waits that did not get the token at once). */
static volatile uint64_t blk_tw_n, blk_tw_halts, blk_tw_ipis, blk_tw_max_us,
    blk_tw_sum_us;
static volatile uint64_t blk_tw_hist[6]; /* <10us <100us <1ms <10ms <100ms >= */

static inline uint64_t blk_irq_save_off(void) {
  uint64_t fl;
  __asm__ volatile("pushfq; popq %0; cli" : "=r"(fl) : : "memory");
  return fl;
}
static inline void blk_irq_restore(uint64_t fl) {
  if (fl & 0x200) __asm__ volatile("sti" ::: "memory");
  else __asm__ volatile("cli" ::: "memory");
}

/* Directed 0x81 to one CPU via x2APIC MSR or xAPIC MMIO (gic.c). */
static void blk_wake_cpu(uint32_t c) {
  extern void lapic_send_ipi(uint32_t dest_apic_id, uint32_t icr_lo);
  lapic_send_ipi(c, 0x00000081u);
}

void blk_token_wait_row(void);
static void blk_tw_account(uint64_t us, int halted) {
  uint64_t n = __atomic_add_fetch(&blk_tw_n, 1, __ATOMIC_RELAXED);
  __atomic_add_fetch(&blk_tw_sum_us, us, __ATOMIC_RELAXED);
  if (halted) __atomic_add_fetch(&blk_tw_halts, 1, __ATOMIC_RELAXED);
  int b = us < 10 ? 0 : us < 100 ? 1 : us < 1000 ? 2 : us < 10000 ? 3
        : us < 100000 ? 4 : 5;
  __atomic_add_fetch(&blk_tw_hist[b], 1, __ATOMIC_RELAXED);
  uint64_t m = blk_tw_max_us;
  while (us > m && !__atomic_compare_exchange_n(&blk_tw_max_us, &m, us, 0,
                                                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
  }
  if ((n & 1023) == 0) blk_token_wait_row(); /* a bounded running record */
}

/* One [BLKTOKW] row: how long token waiters waited (cp-fat). */
void blk_token_wait_row(void) {
  static uint64_t last_n;
  uint64_t n = blk_tw_n;
  if (n == last_n) return;
  last_n = n;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[BLKTOKW] waits=");
  kl_i(&kl, (long)n);
  kl_s(&kl, " halts=");
  kl_i(&kl, (long)blk_tw_halts);
  kl_s(&kl, " ipis=");
  kl_i(&kl, (long)blk_tw_ipis);
  kl_s(&kl, " mean_us=");
  kl_i(&kl, (long)(n ? blk_tw_sum_us / n : 0));
  kl_s(&kl, " max_us=");
  kl_i(&kl, (long)blk_tw_max_us);
  kl_s(&kl, " hist(<10us,<100us,<1ms,<10ms,<100ms,more)=");
  for (int i = 0; i < 6; i++) {
    kl_i(&kl, (long)blk_tw_hist[i]);
    if (i < 5) kl_c(&kl, ',');
  }
  kl_c(&kl, '\n');
  kl_emit(&kl);
}

static void blk_token_acquire(void) {
  uint64_t site = (uint64_t)(uintptr_t)__builtin_return_address(0);
  uint64_t t0 = 0, t0us = 0;
  int reported = 0, halted = 0;
  uint64_t entry_fl = blk_irq_save_off();
  blk_irq_restore(entry_fl);
  /* Kernel tasks never register for the release wake (see above). */
  int kern = 1;
  {
    struct process *cp = current_process();
    if (cp && !cp->is_kernel_process) kern = 0;
  }
  for (;;) {
    if (!t0us) t0us = timer_get_us();
    int sleep = BLK_TOKEN_RELEASE_WAKE && t0 && !kern;
    uint32_t mybit = 0;
    /* Interrupts off from the last check to the halt (see above); the CPU is
       read with them off, so a kernel-task waiter cannot migrate meanwhile. */
    if (sleep) {
      (void)blk_irq_save_off();
      uint32_t me = get_cpuid();
      mybit = (me < 32) ? (1u << me) : 0;
      if (!mybit) sleep = 0;
      else __atomic_or_fetch(&blk_tok_sleepers, mybit, __ATOMIC_SEQ_CST);
    }
    uint64_t flags = spinlock_acquire_irqsave(&blk_request_lock);
    if (!blk_in_use) {
      blk_in_use = 1;
      blk_token_note_owner(site);
      spinlock_release_irqrestore(&blk_request_lock, flags);
      if (sleep)
        __atomic_and_fetch(&blk_tok_sleepers, ~mybit, __ATOMIC_SEQ_CST);
      break;
    }
    spinlock_release_irqrestore(&blk_request_lock, flags);
    uint64_t now = timer_get_ms();
    if (!t0) {
      t0 = now;
    } else if (!reported && now - t0 >= BLK_TOKEN_REPORT_MS) {
      reported = 1;
      uint32_t n = __atomic_add_fetch(&blk_tok_long_waits, 1, __ATOMIC_SEQ_CST);
      if (n <= 8 || (n & 63) == 0)
        blk_token_diag_row("wait>2s");
    }
    if (sleep) {
      halted = 1;
      safe_wfi(); /* sti; hlt -- a wake IPI pending since the cli ends it */
      __atomic_and_fetch(&blk_tok_sleepers, ~mybit, __ATOMIC_SEQ_CST);
    } else if (t0 && (kern || !BLK_TOKEN_RELEASE_WAKE)) {
      halted = 1;
      safe_wfi(); /* kernel task, or no release wake: C1-k6's 1 ms bound */
    }
    /* else: a user waiter's FIRST failed check retries at once and registers
       on the next pass -- it must never halt unregistered, because nothing
       would wake it (measured: that halt was every lost wake of the first cut
       of this loop, and the 1-10 ms bucket once C1-k6's bound covered it). */
  }
  blk_irq_restore(entry_fl);
  if (t0us) blk_tw_account(timer_get_us() - t0us, halted);
  if (reported)
    blk_token_diag_row("wait-ended");
  if (__atomic_add_fetch(&blk_inside, 1, __ATOMIC_SEQ_CST) > 1) {
    uart_puts("[BLKRACE] two drivers inside the queue, inside=");
    print_int((int)blk_inside);
    uart_puts("\n");
  }
}

static void blk_token_release(void) {
  __atomic_sub_fetch(&blk_inside, 1, __ATOMIC_SEQ_CST);
  uint64_t flags = spinlock_acquire_irqsave(&blk_request_lock);
  blk_tok_pid = -1;
  blk_tok_cpu = -1;
  blk_in_use = 0;
  spinlock_release_irqrestore(&blk_request_lock, flags);
  /* Wake every halted waiter (wake-all: they race for the token as usual).
     The set is TAKEN, not read: a woken waiter that loses the race registers
     again before it halts again, so no CPU is sent a second IPI for a halt it
     has already left. */
  uint32_t sl = __atomic_exchange_n(&blk_tok_sleepers, 0, __ATOMIC_SEQ_CST);
  uint32_t self = get_cpuid();
  while (sl) {
    uint32_t c = (uint32_t)__builtin_ctz(sl);
    sl &= sl - 1;
    if (c == self || c >= MAX_CPUS) continue;
    blk_wake_cpu(c);
    __atomic_add_fetch(&blk_tw_ipis, 1, __ATOMIC_RELAXED);
  }
}

int blk_token_is_held_by(int pid) {
  if (pid < 0) return 0;
  return (__atomic_load_n(&blk_in_use, __ATOMIC_ACQUIRE) &&
          __atomic_load_n(&blk_tok_pid, __ATOMIC_ACQUIRE) == (int32_t)pid)
             ? 1
             : 0;
}

/* L78: bounded token wait (see the prototype).  It polls with a pause until
 * the deadline (cp-fat: it used to halt after ~200 polls, and a halt whose
 * wake never comes has no deadline at all); a kernel-thread caller stays
 * preemptible by the tick.  Never call this with the token already held. */
static int blk_token_try_acquire(uint32_t timeout_ms) {
  uint64_t t0 = timer_get_ms();
  for (;;) {
    uint64_t flags = spinlock_acquire_irqsave(&blk_request_lock);
    if (!blk_in_use) {
      blk_in_use = 1;
      blk_token_note_owner((uint64_t)(uintptr_t)__builtin_return_address(0));
      spinlock_release_irqrestore(&blk_request_lock, flags);
      break;
    }
    spinlock_release_irqrestore(&blk_request_lock, flags);
    if (timer_get_ms() - t0 >= timeout_ms)
      return 0;
    /* cp-fat (P9-8): poll, never halt -- a halt is only bounded if some
       interrupt arrives, and none may (see blk_token_acquire). */
    __asm__ volatile("pause" ::: "memory");
  }
  if (__atomic_add_fetch(&blk_inside, 1, __ATOMIC_SEQ_CST) > 1) {
    uart_puts("[BLKRACE] two drivers inside the queue, inside=");
    print_int((int)blk_inside);
    uart_puts("\n");
  }
  return 1;
}

/* Primary-controller multi-block NVMe engine (shared by namespace 1 and
 * namespace 2 under the single blk_token). Transfers > 8 sectors use a
 * physically contiguous static .bss bounce region (512 KiB) and PRP list
 * (4 KiB), bounded by the controller's MDTS and CAP.MPSMIN. Keeping the
 * bounce region in .bss avoids frame_alloc() side effects during early boot,
 * OOM swap-out, and unit-test pool invariants. Transfers <= 8 sectors stay
 * in bounce_buf[4096] (PRP1 only). */
#define NVME_BIG_MAX_PAGES 128u /* 512 KiB: QEMU default MDTS (7) at 4 KiB */
static uint8_t nvme_big_bounce[NVME_BIG_MAX_PAGES * 4096u] __attribute__((aligned(4096)));
static uint64_t nvme_big_prpl[512] __attribute__((aligned(4096)));
static int nvme_big_logged = 0;
static uint64_t ns1_cmds, ns1_secs;
static uint32_t ns1_max_secs;
static uint64_t ns2_cmds, ns2_secs;
static uint32_t ns2_max_secs;

static void nvme_big_setup_locked(void) {
  if (nvme_big_max_pages) return;
  uint32_t lim = NVME_BIG_MAX_PAGES;
  if (nvme_id.mpsmin != 0) {
    /* PRP-list entries advance by 4 KiB; fall back to 1 page if MPS > 4 KiB. */
    lim = 1u;
  } else if (nvme_mdts != 0xFF && nvme_mdts != 0) {
    uint32_t m = nvme_mdts > 16u ? 0x10000u : (1u << nvme_mdts);
    if (m < lim) lim = m;
  }
  if (lim < 1u) lim = 1u;
  if (lim > 1u) {
    uint64_t base_pa = kimg_pa(&nvme_big_bounce[0]);
    for (uint32_t i = 1u; i < lim; i++)
      nvme_big_prpl[i - 1u] = base_pa + (uint64_t)i * 4096u;
  }
  nvme_big_max_pages = lim;
  if (!nvme_big_logged) {
    nvme_big_logged = 1;
    uart_puts("[BLKD] nvme multi-block commands: up to ");
    print_int((int)(lim * 8u));
    uart_puts(" sectors (mdts=");
    print_int((int)nvme_mdts);
    uart_puts(")\n");
  }
}

/* One NVMe I/O command on `nsid`: `nsec` sectors at `lba`, data in either
 * bounce_buf (use_big == 0, nsec <= 8) or nvme_big_bounce (use_big == 1,
 * nsec <= nvme_big_max_pages * 8). Caller holds blk_token. Enforces M6/L69
 * epoch discipline: a completion overlapping a controller reset is re-issued
 * once; a second epoch move fails the transfer instead of returning stale
 * bytes or a silent write hole. */
static int nvme_cmd_locked(uint32_t nsid, uint64_t lba, uint32_t nsec, int wr,
                           int use_big) {
  struct nvme_cmd cmd = {0};
  cmd.opcode = wr ? 0x01 : 0x02;
  cmd.nsid = nsid;
  cmd.cid = next_io_cid();
  if (use_big) {
    uint32_t pages = (nsec * 512u + 4095u) / 4096u;
    uint64_t base_pa = kimg_pa(&nvme_big_bounce[0]);
    cmd.prp1 = base_pa;
    if (pages == 2u)
      cmd.prp2 = base_pa + 4096u;
    else if (pages > 2u)
      cmd.prp2 = kimg_pa(&nvme_big_prpl[0]);
  } else {
    cmd.prp1 = kimg_pa(&bounce_buf[0]);
  }
  cmd.cdw10 = (uint32_t)lba;
  cmd.cdw11 = (uint32_t)(lba >> 32);
  cmd.cdw12 = nsec - 1u;

  uint64_t ep0 = blk_dev_epoch;
  if (!nvme_ready_now()) {
    nvme_reinit();
    ep0 = blk_dev_epoch;
    blk_prerepair++;
  }
  uint16_t status = submit_io_cmd(&cmd);
  if (status == 0 && !nvme_ready_now())
    __atomic_add_fetch(&blk_dev_epoch, 1, __ATOMIC_SEQ_CST);
  if (status == 0 && blk_dev_epoch != ep0) {
    /* Payload is still in the bounce region: re-issue once under a fresh cid. */
    ep0 = blk_dev_epoch;
    cmd.cid = next_io_cid();
    status = submit_io_cmd(&cmd);
    blk_untrusted++;
    if (nsid == 1u && !wr &&
        (blk_untrusted_rows < 12u || (blk_untrusted & 0x3Fu) == 0)) {
      blk_untrusted_rows++;
      uart_puts("[BLKQ] untrusted completion re-read lba=");
      uart_print_hex(lba);
      uart_puts(" n=");
      print_int((int)blk_untrusted);
      uart_puts(" status=");
      uart_print_hex(status);
      uart_puts("\n");
    }
    if (status == 0 && blk_dev_epoch != ep0)
      status = 0x7FFF;
  }
  if (nsid == 2u) {
    ns2_cmds++;
    ns2_secs += nsec;
    if (nsec > ns2_max_secs) ns2_max_secs = nsec;
  } else if (nsid == 1u) {
    ns1_cmds++;
    ns1_secs += nsec;
    if (nsec > ns1_max_secs) ns1_max_secs = nsec;
  }
  return status == 0 ? 0 : -1;
}

#ifdef KERNEL_MODE_UNIT_TEST
/* M6/L69 unit-test abort-seam fallback for ns1 reads: executes `n` sectors
 * one 512-byte command at a time in bounce_buf[0..511] so virtio_blk_test_abort
 * snapshots/restores the exact pre-command bounce sector. Caller holds token. */
static int nvme_ns1_read_abort_locked(uint64_t sector, void *const *bufs,
                                      uint32_t each, uint32_t *bi_io,
                                      uint32_t *boff_io, uint32_t n) {
  uint32_t bi = *bi_io;
  uint32_t boff = *boff_io;
  for (uint32_t i = 0; i < n; i++) {
    struct nvme_cmd cmd = {0};
    cmd.opcode = 0x02;
    cmd.nsid = 1u;
    cmd.cid = next_io_cid();
    cmd.prp1 = kimg_pa(&bounce_buf[0]);
    cmd.cdw10 = (uint32_t)(sector + i);
    cmd.cdw11 = (uint32_t)((sector + i) >> 32);
    cmd.cdw12 = 0;

    uint8_t pre_bounce[512];
    int abort_this = blk_test_abort_armed(sector + i, pre_bounce);

    uint64_t ep0 = blk_dev_epoch;
    if (!nvme_ready_now()) {
      nvme_reinit();
      ep0 = blk_dev_epoch;
      blk_prerepair++;
    }
    uint16_t status = submit_io_cmd(&cmd);
    if (status == 0 && !nvme_ready_now())
      __atomic_add_fetch(&blk_dev_epoch, 1, __ATOMIC_SEQ_CST);
    blk_test_abort_apply(abort_this, pre_bounce);
    if (status == 0 && blk_dev_epoch != ep0) {
      ep0 = blk_dev_epoch;
      cmd.cid = next_io_cid();
      abort_this = blk_test_abort_armed(sector + i, pre_bounce);
      status = submit_io_cmd(&cmd);
      blk_test_abort_apply(abort_this, pre_bounce);
      blk_untrusted++;
      if (blk_untrusted_rows < 12u || (blk_untrusted & 0x3Fu) == 0) {
        blk_untrusted_rows++;
        uart_puts("[BLKQ] untrusted completion re-read lba=");
        uart_print_hex(sector + i);
        uart_puts(" n=");
        print_int((int)blk_untrusted);
        uart_puts(" status=");
        uart_print_hex(status);
        uart_puts("\n");
      }
      if (status == 0 && blk_dev_epoch != ep0)
        status = 0x7FFF;
    }
    if (status != 0)
      return -1;
    memcpy((uint8_t *)bufs[bi] + (uint64_t)boff * 512u,
           (const void *)&bounce_buf[0], 512u);
    boff++;
    if (boff == each) {
      boff = 0;
      bi++;
    }
  }
  *bi_io = bi;
  *boff_io = boff;
  return 0;
}
#endif

/* Vectored primary-controller NVMe transfer on namespace `nsid`: `nbuf`
 * buffers of `each` sectors each, starting at `sector`. */
static int nvme_rw_vec_ns(uint32_t nsid, uint64_t nsze, uint64_t sector,
                          void *const *bufs, uint32_t nbuf, uint32_t each,
                          int wr) {
  if (!nsze || !bufs || nbuf == 0 || each == 0) return -1;
  uint64_t total = (uint64_t)nbuf * (uint64_t)each;
  if (total / (uint64_t)each != (uint64_t)nbuf) return -1;
  if (sector >= nsze || total > nsze - sector) return -1;
  for (uint32_t i = 0; i < nbuf; i++) {
    if (!bufs[i]) return -1;
  }

  blk_token_acquire();
  int res = 0;
  uint32_t bi = 0, boff = 0;
  while (total > 0) {
    /* Re-check every iteration: nvme_reinit() inside nvme_cmd_locked() or
     * submit_io_cmd() resets nvme_big_max_pages to 0, so cap/n/use_big/bb
     * must always be derived from a freshly configured nvme_big_max_pages. */
    nvme_big_setup_locked();
    uint32_t cap = (nvme_big_max_pages > 1u) ? (nvme_big_max_pages * 8u) : 8u;
    uint32_t n = total > (uint64_t)cap ? cap : (uint32_t)total;
#ifdef KERNEL_MODE_UNIT_TEST
    if (nsid == 1u && !wr && blk_test_abort_overlaps(sector, n)) {
      if (nvme_ns1_read_abort_locked(sector, bufs, each, &bi, &boff, n) != 0) {
        res = -1;
        break;
      }
      sector += n;
      total -= n;
      {
        extern volatile uint64_t cpu_heartbeat_ms[];
        cpu_heartbeat_ms[get_cpuid()] = timer_get_ms();
      }
      continue;
    }
#endif
    int use_big = (n > 8u && nvme_big_max_pages > 1u);
    uint8_t *bb = use_big ? &nvme_big_bounce[0] : (uint8_t *)&bounce_buf[0];
    uint32_t sbi = bi, sboff = boff;
    if (wr) {
      for (uint32_t done = 0; done < n;) {
        uint32_t take = each - sboff;
        if (take > n - done) take = n - done;
        memcpy(bb + (uint64_t)done * 512u,
               (const uint8_t *)bufs[sbi] + (uint64_t)sboff * 512u,
               (size_t)take * 512u);
        done += take;
        sboff += take;
        if (sboff == each) {
          sboff = 0;
          sbi++;
        }
      }
    }
    if (nvme_cmd_locked(nsid, sector, n, wr, use_big) != 0) {
      res = -1;
      break;
    }
    if (!wr) {
      sbi = bi;
      sboff = boff;
      for (uint32_t done = 0; done < n;) {
        uint32_t take = each - sboff;
        if (take > n - done) take = n - done;
        memcpy((uint8_t *)bufs[sbi] + (uint64_t)sboff * 512u,
               bb + (uint64_t)done * 512u, (size_t)take * 512u);
        done += take;
        sboff += take;
        if (sboff == each) {
          sboff = 0;
          sbi++;
        }
      }
    }
    bi = sbi;
    boff = sboff;
    sector += n;
    total -= n;
    /* L9 liveness: this core is provably alive after a completed command. */
    {
      extern volatile uint64_t cpu_heartbeat_ms[];
      cpu_heartbeat_ms[get_cpuid()] = timer_get_ms();
    }
  }
  blk_token_release();
  return res;
}

static int nvme_ns1_read_internal(uint64_t sector, void* buf, uint32_t count) {
  if (count == 0) count = 1;
  void *b[1] = {buf};
  return nvme_rw_vec_ns(1u, nvme_id.valid ? nvme_id.nsze : 0u, sector, b, 1u,
                        count, 0);
}

int virtio_blk_read_raw(uint64_t sector, void* buf, uint32_t count) {
  if (g_boot_blkdev_id >= 0 && g_boot_blkdev_id != g_primary_blkdev_id) {
    return blkdev_read(g_boot_blkdev_id, sector, buf, count ? count : 1) == 0 ? 0 : -1;
  }
  return nvme_ns1_read_internal(sector, buf, count);
}

int x64_nvme_blk_read_ns1(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  (void)ctx;
  return nvme_ns1_read_internal(sector, buf, count);
}

static int nvme_ns1_write_internal(uint64_t sector, const void* buf, uint32_t count) {
  if (count == 0) count = 1;
  void *b[1];
  memcpy(&b[0], &buf, sizeof b); /* drop const: a write only reads it */
  return nvme_rw_vec_ns(1u, nvme_id.valid ? nvme_id.nsze : 0u, sector, b, 1u,
                        count, 1);
}

int virtio_blk_write_raw(uint64_t sector, const void* buf, uint32_t count) {
  /* Hard invariant: LBA 0 is the FAT boot sector (eb 3c 90 ...); no kernel
     path may ever write it.  The observed post-wave corruption -- a
     32-byte zeroed-name directory entry spliced over the boot sector -- is
     exactly a read-modify-write whose sector base resolved to 0.  Refuse
     (and attribute, bounded) instead of destroying the volume. */
  if (sector == 0 && count > 0) {
    static int guard_once;
    if (guard_once++ < 4) {
      uart_puts("[BLK-GUARD] refused write to sector 0, caller LR=");
      uart_print_hex((uint64_t)__builtin_return_address(0));
      uart_puts("\n");
    }
    return -1;
  }
  if (g_boot_blkdev_id >= 0 && g_boot_blkdev_id != g_primary_blkdev_id) {
    return blkdev_write_kernel(g_boot_blkdev_id, sector, buf, count ? count : 1) == 0 ? 0 : -1;
  }
  return nvme_ns1_write_internal(sector, buf, count);
}

int x64_nvme_blk_write_ns1(void *ctx, uint64_t sector, const void *buf, uint32_t count) {
  (void)ctx;
  return nvme_ns1_write_internal(sector, buf, count);
}

/* ---------------------------------------------------------------------------
 * cp/ext2 (docs/cp-ext2.md): the optional DATA disk = NVMe namespace 2 of the
 * boot controller.
 *
 * Why a namespace and not a second controller: everything above is a
 * single-controller driver (one BAR window, one admin/IO queue pair, one
 * in-flight token, one reset/epoch machine).  A second namespace on the same
 * controller reuses all of it unchanged: the same token serialises both
 * disks, a controller reset recovers both, and the epoch rule ("never trust a
 * completion that overlapped a device event") covers both.  QEMU attaches it
 * as `-drive ...,id=cpdata,if=none -device nvme-ns,drive=cpdata,nsid=2`
 * (Makefile CPDATA hook).  Without that device, Identify(nsid=2) fails or
 * reports nsze=0, nothing is printed and the namespace stays absent, so a
 * boot without the data disk behaves exactly as before.
 *
 * Transfers are up to 8 sectors (one 4 KiB bounce page, PRP1 only), the same
 * bounce discipline as namespace 1.  Namespace 2 never goes through the
 * block cache: blk_cache is keyed by namespace-1 sectors.
 * ------------------------------------------------------------------------- */
static uint64_t ns2_nsze;    /* sectors; 0 = no data disk */

static int x64_nvme_blk_read_ns2(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  (void)ctx;
  return blk_data_read(sector, buf, count);
}

static int x64_nvme_blk_write_ns2(void *ctx, uint64_t sector, const void *buf, uint32_t count) {
  (void)ctx;
  return blk_data_write(sector, buf, count);
}

static void nvme_ns2_probe(void) {
  ns2_nsze = 0;
  uint16_t st = nvme_identify_ns(2, id_ns);
  if (st != 0) return;
  uint64_t nsze = 0;
  for (int i = 7; i >= 0; i--)
    nsze = (nsze << 8) | id_ns[i];
  uint32_t nlbaf = id_ns[25];
  uint32_t flbas = id_ns[26] & 0x0F;
  uint32_t lbads = 0;
  if (flbas <= nlbaf)
    lbads = id_ns[128 + 4 * flbas + 2];
  if (nsze == 0) return;
  if (lbads != 9) {
    uart_puts("[BLKD] ns2 ignored: lbads=");
    print_int((int)lbads);
    uart_puts(" (only 512-byte sectors are supported)\n");
    return;
  }
  ns2_nsze = nsze;
  {
    struct blkdev_ops ns2_ops = { x64_nvme_blk_read_ns2, x64_nvme_blk_write_ns2 };
    int id2 = blkdev_register(BLKDEV_BUS_NVME, nvme_ctrl_model, ns2_nsze, 512, 0, 0, &ns2_ops, NULL);
    uart_puts("[BLKD] data disk nsid=2 -> /dev/disk");
    print_int(id2);
    uart_puts(" sectors=");
    uart_print_hex(nsze);
    uart_puts("\n");
  }
}

int blk_data_present(void) { return ns2_nsze != 0; }
uint64_t blk_data_sectors(void) { return ns2_nsze; }

/* Vectored transfer on namespace 2: shares the primary-controller multi-block
 * PRP-list engine (nvme_rw_vec_ns) with namespace 1. */
static int ns2_rw_vec(uint64_t sector, void *const *bufs, uint32_t nbuf,
                      uint32_t each, int wr) {
  return nvme_rw_vec_ns(2u, ns2_nsze, sector, bufs, nbuf, each, wr);
}

int blk_data_read(uint64_t sector, void *buf, uint32_t count) {
  void *b[1] = {buf};
  return ns2_rw_vec(sector, b, 1, count, 0);
}

int blk_data_write(uint64_t sector, const void *buf, uint32_t count) {
  void *b[1];
  memcpy(&b[0], &buf, sizeof buf); /* drop const: a write only reads it */
  return ns2_rw_vec(sector, b, 1, count, 1);
}

int blk_data_rw_vec(uint64_t sector, void *const *bufs, uint32_t nbuf,
                    uint32_t nsec_each, int wr) {
  return ns2_rw_vec(sector, bufs, nbuf, nsec_each, wr);
}

void blk_data_stats(uint64_t *cmds, uint64_t *sectors, uint32_t *max_sectors) {
  if (cmds) *cmds = ns2_cmds;
  if (sectors) *sectors = ns2_secs;
  if (max_sectors) *max_sectors = ns2_max_secs;
}

uint64_t virtio_blk_sectors(void) {
  if (g_boot_blkdev_id >= 0 && g_boot_blkdev_id != g_primary_blkdev_id) {
    const struct blkdev_info *d = blkdev_get(g_boot_blkdev_id);
    return d ? d->sectors : 0;
  }
  return nvme_id.valid ? nvme_id.nsze : 0;
}

/* Additional NVMe namespaces (NS3..NN on primary controller) and
 * additional PCI NVMe controllers (frame-allocated queues, zero .bss). */
struct nvme_prim_extra_ns {
  uint32_t nsid;
  uint64_t nsze;
};

#define NVME_PRIM_EXTRA_MAX 6
static struct nvme_prim_extra_ns g_prim_extra_ns[NVME_PRIM_EXTRA_MAX];

static int nvme_prim_extra_rw(void *ctx, uint64_t sector, void *buf, uint32_t count, int wr) {
  struct nvme_prim_extra_ns *ns = (struct nvme_prim_extra_ns *)ctx;
  if (!ns || !ns->nsze || !buf || count == 0) return -1;
  if (sector >= ns->nsze || (uint64_t)count > ns->nsze - sector) return -1;
  blk_token_acquire();
  int res = 0;
  for (uint32_t i = 0; i < count; i++) {
    if (wr) memcpy((void *)&bounce_buf[0], (const uint8_t *)buf + i * 512u, 512u);
    struct nvme_cmd cmd = {0};
    cmd.opcode = wr ? 0x01 : 0x02;
    cmd.nsid = ns->nsid;
    cmd.cid = next_io_cid();
    cmd.prp1 = kimg_pa(&bounce_buf[0]);
    cmd.cdw10 = (uint32_t)(sector + i);
    cmd.cdw11 = (uint32_t)((sector + i) >> 32);
    cmd.cdw12 = 0;
    uint64_t ep0 = blk_dev_epoch;
    if (!nvme_ready_now()) {
      nvme_reinit();
      ep0 = blk_dev_epoch;
    }
    uint16_t status = submit_io_cmd(&cmd);
    if (status == 0 && !nvme_ready_now())
      __atomic_add_fetch(&blk_dev_epoch, 1, __ATOMIC_SEQ_CST);
    if (status == 0 && blk_dev_epoch != ep0) {
      ep0 = blk_dev_epoch;
      cmd.cid = next_io_cid();
      status = submit_io_cmd(&cmd);
      if (status == 0 && blk_dev_epoch != ep0) status = 0x7FFF;
    }
    if (status != 0) { res = -1; break; }
    if (!wr) memcpy((uint8_t *)buf + i * 512u, (const void *)&bounce_buf[0], 512u);
  }
  blk_token_release();
  return res;
}

static int nvme_prim_extra_read(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  return nvme_prim_extra_rw(ctx, sector, buf, count, 0);
}

static int nvme_prim_extra_write(void *ctx, uint64_t sector, const void *buf, uint32_t count) {
  void *b;
  memcpy(&b, &buf, sizeof(b));
  return nvme_prim_extra_rw(ctx, sector, b, count, 1);
}

#define NVME_EXTRA_CTRL_MAX 3
#define NVME_EXTRA_NS_MAX   8

struct nvme_extra_ctrl {
  int active;
  volatile uint32_t *regs;
  volatile uint32_t *asq_db;
  volatile uint32_t *acq_db;
  volatile uint32_t *io_sq_db;
  volatile uint32_t *io_cq_db;
  volatile struct nvme_cmd *asq;
  volatile struct nvme_cqe *acq;
  volatile struct nvme_cmd *io_sq;
  volatile struct nvme_cqe *io_cq;
  uint64_t asq_pa, acq_pa, io_sq_pa, io_cq_pa, bounce_pa;
  uint8_t *bounce_va;
  uint16_t asq_tail, acq_head, acq_phase;
  uint16_t io_sq_tail, io_cq_head, io_cq_phase;
  uint16_t next_cid;
  char model[48];
  spinlock_t lock;
};

struct nvme_extra_ns {
  struct nvme_extra_ctrl *ctrl;
  uint32_t nsid;
  uint64_t nsze;
};

static struct nvme_extra_ctrl g_extra_ctrls[NVME_EXTRA_CTRL_MAX];
static struct nvme_extra_ns g_extra_ns[NVME_EXTRA_CTRL_MAX * NVME_EXTRA_NS_MAX];
static int g_extra_ctrl_cnt = 0;
static int g_extra_ns_cnt = 0;

static uint16_t nvme_ex_admin(struct nvme_extra_ctrl *c, struct nvme_cmd *cmd) {
  uint16_t slot = c->asq_tail;
  volatile struct nvme_cmd *dst = &c->asq[slot];
  const uint32_t *s = (const uint32_t *)cmd;
  volatile uint32_t *d = (volatile uint32_t *)dst;
  for (int i = 0; i < 16; i++) d[i] = s[i];
  c->asq_tail = (uint16_t)((c->asq_tail + 1u) % 2u);
  __asm__ volatile("sfence" ::: "memory");
  *c->asq_db = c->asq_tail;

  uint64_t t0 = timer_get_ms();
  for (uint32_t i = 0; i < 20000000u; i++) {
    uint16_t st = c->acq[c->acq_head].status;
    if ((st & 1u) == c->acq_phase) {
      uint16_t res = (uint16_t)(st >> 1);
      c->acq_head = (uint16_t)((c->acq_head + 1u) % 2u);
      if (c->acq_head == 0) c->acq_phase ^= 1u;
      *c->acq_db = c->acq_head;
      return res;
    }
    if ((i & 0xFFF) == 0 && (timer_get_ms() - t0) > 2000u) break;
    __asm__ volatile("pause");
  }
  return 0xFFFFu;
}

static uint16_t nvme_ex_io(struct nvme_extra_ctrl *c, struct nvme_cmd *cmd) {
  uint16_t slot = c->io_sq_tail;
  volatile struct nvme_cmd *dst = &c->io_sq[slot];
  const uint32_t *s = (const uint32_t *)cmd;
  volatile uint32_t *d = (volatile uint32_t *)dst;
  for (int i = 0; i < 16; i++) d[i] = s[i];
  c->io_sq_tail = (uint16_t)((c->io_sq_tail + 1u) % 16u);
  __asm__ volatile("sfence" ::: "memory");
  *c->io_sq_db = c->io_sq_tail;

  uint64_t t0 = timer_get_ms();
  for (uint32_t i = 0; i < 50000000u; i++) {
    uint16_t st = c->io_cq[c->io_cq_head].status;
    if ((st & 1u) == c->io_cq_phase) {
      uint16_t res = (uint16_t)(st >> 1);
      c->io_cq_head = (uint16_t)((c->io_cq_head + 1u) % 16u);
      if (c->io_cq_head == 0) c->io_cq_phase ^= 1u;
      *c->io_cq_db = c->io_cq_head;
      return res;
    }
    if ((i & 0xFFF) == 0 && (timer_get_ms() - t0) > 5000u) break;
    __asm__ volatile("pause");
  }
  return 0xFFFFu;
}

static int nvme_ex_rw(void *ctx, uint64_t sector, void *buf, uint32_t count, int wr) {
  struct nvme_extra_ns *ns = (struct nvme_extra_ns *)ctx;
  if (!ns || !ns->ctrl || !ns->ctrl->active || !buf || count == 0) return -1;
  if (sector >= ns->nsze || (uint64_t)count > ns->nsze - sector) return -1;
  struct nvme_extra_ctrl *c = ns->ctrl;
  uint64_t fl = spinlock_acquire_irqsave(&c->lock);
  int res = 0;
  for (uint32_t i = 0; i < count; i++) {
    if (wr) memcpy(c->bounce_va, (const uint8_t *)buf + i * 512u, 512u);
    struct nvme_cmd cmd = {0};
    cmd.opcode = wr ? 0x01 : 0x02;
    cmd.nsid = ns->nsid;
    cmd.cid = ++c->next_cid;
    cmd.prp1 = c->bounce_pa;
    cmd.cdw10 = (uint32_t)(sector + i);
    cmd.cdw11 = (uint32_t)((sector + i) >> 32);
    cmd.cdw12 = 0;
    if (nvme_ex_io(c, &cmd) != 0) { res = -1; break; }
    if (!wr) memcpy((uint8_t *)buf + i * 512u, c->bounce_va, 512u);
  }
  spinlock_release_irqrestore(&c->lock, fl);
  return res;
}

static int nvme_ex_read(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  return nvme_ex_rw(ctx, sector, buf, count, 0);
}

static int nvme_ex_write(void *ctx, uint64_t sector, const void *buf, uint32_t count) {
  void *b;
  memcpy(&b, &buf, sizeof(b));
  return nvme_ex_rw(ctx, sector, b, count, 1);
}

static void nvme_setup_extra_ctrl(uint8_t bus, uint8_t slot, uint8_t fn) {
  if (g_extra_ctrl_cnt >= NVME_EXTRA_CTRL_MAX) return;
  uint32_t cmd = pci_read_config(bus, slot, fn, 0x04);
  pci_write_config(bus, slot, fn, 0x04, cmd | 0x06);
  uint32_t bar0_lo = pci_read_config(bus, slot, fn, 0x10);
  uint32_t bar0_hi = pci_read_config(bus, slot, fn, 0x14);
  uint64_t phys = (bar0_lo & 0xFFFFFFF0u) | ((uint64_t)bar0_hi << 32);
  if (!phys) return;
  volatile uint32_t *regs = (volatile uint32_t *)ioremap(phys, 0x4000u);
  if (!regs) return;

  uint64_t asq_pa = frame_alloc_zeroed();
  uint64_t acq_pa = frame_alloc_zeroed();
  uint64_t isq_pa = frame_alloc_zeroed();
  uint64_t icq_pa = frame_alloc_zeroed();
  uint64_t bnc_pa = frame_alloc_zeroed();
  if (!asq_pa || !acq_pa || !isq_pa || !icq_pa || !bnc_pa) return;

  struct nvme_extra_ctrl *c = &g_extra_ctrls[g_extra_ctrl_cnt];
  for (size_t z = 0; z < sizeof(*c); z++) ((uint8_t *)c)[z] = 0;
  spinlock_init(&c->lock);
  c->regs = regs;
  c->asq_pa = asq_pa; c->acq_pa = acq_pa;
  c->io_sq_pa = isq_pa; c->io_cq_pa = icq_pa;
  c->bounce_pa = bnc_pa;
  c->asq = (volatile struct nvme_cmd *)phys_to_virt(asq_pa);
  c->acq = (volatile struct nvme_cqe *)phys_to_virt(acq_pa);
  c->io_sq = (volatile struct nvme_cmd *)phys_to_virt(isq_pa);
  c->io_cq = (volatile struct nvme_cqe *)phys_to_virt(icq_pa);
  c->bounce_va = (uint8_t *)phys_to_virt(bnc_pa);
  c->acq_phase = 1;
  c->io_cq_phase = 1;

  regs[5] = 0;
  uint64_t t0 = timer_get_ms();
  for (uint32_t i = 0; i < 5000000u; i++) {
    if ((regs[7] & 1u) == 0) break;
    if ((i & 0xFFF) == 0 && (timer_get_ms() - t0) > 1000u) return;
    __asm__ volatile("pause");
  }
  uint32_t cap_hi = regs[1];
  uint32_t dstrd = cap_hi & 0xFu;
  uint32_t mpsmin = (cap_hi >> 16) & 0xFu;
  uint32_t stride = (4u << dstrd) / 4u;
  c->asq_db = &regs[1024 + 0 * 2 * stride];
  c->acq_db = &regs[1024 + 1 * stride];
  c->io_sq_db = &regs[1024 + 2 * stride];
  c->io_cq_db = &regs[1024 + 3 * stride];

  regs[9] = 0x00010001u;
  regs[10] = (uint32_t)asq_pa; regs[11] = (uint32_t)(asq_pa >> 32);
  regs[12] = (uint32_t)acq_pa; regs[13] = (uint32_t)(acq_pa >> 32);
  regs[5] = 1u | ((mpsmin & 0x7u) << 7) | (6u << 16) | (4u << 20);
  t0 = timer_get_ms();
  for (uint32_t i = 0; i < 5000000u; i++) {
    if (regs[7] & 1u) break;
    if ((i & 0xFFF) == 0 && (timer_get_ms() - t0) > 1000u) return;
    __asm__ volatile("pause");
  }
  if ((regs[7] & 1u) == 0) return;

  struct nvme_cmd ccq = {0};
  ccq.opcode = 0x05; ccq.cid = 1; ccq.prp1 = icq_pa;
  ccq.cdw10 = ((16u - 1u) << 16) | 1u; ccq.cdw11 = 1u;
  if (nvme_ex_admin(c, &ccq) != 0) return;

  struct nvme_cmd csq = {0};
  csq.opcode = 0x01; csq.cid = 2; csq.prp1 = isq_pa;
  csq.cdw10 = ((16u - 1u) << 16) | 1u; csq.cdw11 = (1u << 16) | 1u;
  if (nvme_ex_admin(c, &csq) != 0) return;

  struct nvme_cmd idc = {0};
  idc.opcode = 0x06; idc.cid = 3; idc.prp1 = bnc_pa; idc.cdw10 = 1u;
  if (nvme_ex_admin(c, &idc) != 0) return;

  int mp = 0;
  for (int i = 0; i < 40 && mp < 47; i++) {
    char ch = (char)c->bounce_va[24 + i];
    if (ch != '\0') c->model[mp++] = ch;
  }
  c->model[mp] = '\0';
  if (!c->model[0]) {
    const char *fb = "NVMe_Ctrl";
    for (int i = 0; fb[i]; i++) c->model[i] = fb[i];
  }
  uint32_t nn = (uint32_t)c->bounce_va[516] | ((uint32_t)c->bounce_va[517] << 8) |
                ((uint32_t)c->bounce_va[518] << 16) | ((uint32_t)c->bounce_va[519] << 24);
  if (nn == 0) nn = 1;
  if (nn > NVME_EXTRA_NS_MAX) nn = NVME_EXTRA_NS_MAX;

  c->active = 1;
  g_extra_ctrl_cnt++;

  for (uint32_t nsid = 1; nsid <= nn && g_extra_ns_cnt < NVME_EXTRA_CTRL_MAX * NVME_EXTRA_NS_MAX; nsid++) {
    struct nvme_cmd idn = {0};
    idn.opcode = 0x06; idn.nsid = nsid; idn.cid = (uint16_t)(10 + nsid);
    idn.prp1 = bnc_pa; idn.cdw10 = 0;
    if (nvme_ex_admin(c, &idn) != 0) continue;
    uint64_t nsze = 0;
    for (int i = 7; i >= 0; i--) nsze = (nsze << 8) | c->bounce_va[i];
    uint32_t nlbaf = c->bounce_va[25];
    uint32_t flbas = c->bounce_va[26] & 0x0Fu;
    uint32_t lbads = (flbas <= nlbaf) ? c->bounce_va[128 + 4 * flbas + 2] : 0;
    if (nsze == 0 || lbads != 9) continue;
    struct nvme_extra_ns *ns = &g_extra_ns[g_extra_ns_cnt++];
    ns->ctrl = c;
    ns->nsid = nsid;
    ns->nsze = nsze;
    struct blkdev_ops ops = { nvme_ex_read, nvme_ex_write };
    int rid = blkdev_register(BLKDEV_BUS_NVME, c->model, nsze, 512, 0, 0, &ops, ns);
    if (rid >= 0) {
      uart_puts("[NVMe] extra ctrl ns -> /dev/disk");
      print_int(rid);
      uart_puts(" sectors=");
      uart_print_hex(nsze);
      uart_puts("\n");
    }
  }
}

void nvme_extra_probe(uint8_t prim_bus, uint8_t prim_slot, uint8_t prim_func) {
  uint32_t max_nn = nvme_ctrl_nn > 8 ? 8 : nvme_ctrl_nn;
  int extra_idx = 0;
  for (uint32_t nsid = 3; nsid <= max_nn && extra_idx < NVME_PRIM_EXTRA_MAX; nsid++) {
    if (nvme_identify_ns(nsid, id_ns) != 0) continue;
    uint64_t nsze = 0;
    for (int i = 7; i >= 0; i--) nsze = (nsze << 8) | id_ns[i];
    uint32_t nlbaf = id_ns[25];
    uint32_t flbas = id_ns[26] & 0x0Fu;
    uint32_t lbads = (flbas <= nlbaf) ? id_ns[128 + 4 * flbas + 2] : 0;
    if (nsze == 0 || lbads != 9) continue;
    struct nvme_prim_extra_ns *ns = &g_prim_extra_ns[extra_idx++];
    ns->nsid = nsid;
    ns->nsze = nsze;
    struct blkdev_ops ops = { nvme_prim_extra_read, nvme_prim_extra_write };
    (void)blkdev_register(BLKDEV_BUS_NVME, nvme_ctrl_model, nsze, 512, 0, 0, &ops, ns);
  }

  for (uint32_t bus = 0; bus < 256 && g_extra_ctrl_cnt < NVME_EXTRA_CTRL_MAX; bus++) {
    for (uint32_t slot = 0; slot < 32 && g_extra_ctrl_cnt < NVME_EXTRA_CTRL_MAX; slot++) {
      uint32_t id0 = pci_read_config(bus, slot, 0, 0);
      if ((id0 & 0xFFFF) == 0xFFFF) continue;
      uint32_t hdr = pci_read_config(bus, slot, 0, 0x0C);
      uint8_t nfuncs = ((hdr >> 16) & 0x80) ? 8 : 1;
      for (uint8_t fn = 0; fn < nfuncs; fn++) {
        if (bus == prim_bus && slot == prim_slot && fn == prim_func) continue;
        uint32_t id = pci_read_config(bus, slot, fn, 0);
        if ((id & 0xFFFF) == 0xFFFF) continue;
        uint32_t class_rev = pci_read_config(bus, slot, fn, 0x08);
        if (((class_rev >> 24) & 0xFF) == 0x01 && ((class_rev >> 16) & 0xFF) == 0x08) {
          nvme_setup_extra_ctrl((uint8_t)bus, (uint8_t)slot, fn);
        }
      }
    }
  }
}

#else

/* M6/L69: the MMIO transport has no controller reset to announce, so the
 * generation never moves.  Defined here so the interface (and the block
 * cache's publish gate) links on every architecture. */
volatile uint64_t blk_dev_epoch = 1;
volatile uint32_t blk_untrusted;

/* L75: the MMIO state-change watcher and the re-init self-check are x86-only
 * (there is no NVMe controller here). */
void virtio_blk_watch_mmio(void) {
}

void virtio_blk_selfcheck(void) {
}

void virtio_blk_stress_tick(void) {
}

#ifdef KERNEL_MODE_UNIT_TEST
void virtio_blk_test_abort(int mode, uint64_t sector, int times) {
  (void)mode;
  (void)sector;
  (void)times;
}
#endif

// VirtIO MMIO offsets
#define VIRTIO_MAGIC        0x000
#define VIRTIO_VERSION      0x004
#define VIRTIO_DEVICE_ID    0x008
#define VIRTIO_VENDOR_ID    0x00C
#define VIRTIO_DEVICE_FEAT  0x010
#define VIRTIO_DEVICE_FEAT_SEL 0x014
#define VIRTIO_DRIVER_FEAT  0x020
#define VIRTIO_DRIVER_FEAT_SEL 0x024
#define VIRTIO_GUEST_PAGE_SIZE 0x028
#define VIRTIO_QUEUE_SEL    0x030
#define VIRTIO_QUEUE_NUM_MAX 0x034
#define VIRTIO_QUEUE_NUM    0x038
#define VIRTIO_QUEUE_ALIGN  0x03C
#define VIRTIO_QUEUE_PFN    0x040
#define VIRTIO_QUEUE_NOTIFY 0x050
#define VIRTIO_INTERRUPT_STATUS 0x060
#define VIRTIO_INTERRUPT_ACK 0x064
#define VIRTIO_STATUS       0x070

#define MMIO_BASE(slot) ((uint8_t*)0x0A000000 + (slot) * 0x200)

// VirtIO Block types
#define VIRTIO_BLK_T_IN  0
#define VIRTIO_BLK_T_OUT 1

struct virtq_desc {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;
  uint16_t next;
} __attribute__((packed));

struct virtq_avail {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[8];
  uint16_t used_event;
} __attribute__((packed));

struct virtq_used_elem {
  uint32_t id;
  uint32_t len;
} __attribute__((packed));

struct virtq_used {
  uint16_t flags;
  uint16_t idx;
  struct virtq_used_elem ring[8];
  uint16_t avail_event;
} __attribute__((packed));

// VirtIO MMIO V1 (Legacy) strictly dictates that the descriptor, available ring,
// and used ring arrays MUST be allocated contiguously in physical memory.
// The `used` ring must further strictly start on a Page Aligned boundary matching
// the `VIRTIO_QUEUE_ALIGN` configuration (typically 4096).
// We simulate this by defining a solitary struct, padding out the internal gap manually.
struct virtq {
  struct virtq_desc desc[8];
  struct virtq_avail avail;
  uint8_t padding[4096 - (128 + sizeof(struct virtq_avail))];
  struct virtq_used used;
} __attribute__((aligned(4096)));

struct virtio_blk_req {
  uint32_t type;
  uint32_t reserved;
  uint64_t sector;
} __attribute__((packed));

#define ARM_STATIC_VQ_COUNT 4
static struct virtq arm_static_vqs[ARM_STATIC_VQ_COUNT] __attribute__((aligned(4096)));

struct arm_vblk_dev {
  int active;
  int slot;
  int irq;
  uint8_t *mmio;
  struct virtq *vq;
  struct virtio_blk_req req;
  uint8_t status;
  uint16_t ack_used_idx;
  uint64_t capacity_sectors;
  spinlock_t lock;
  spinlock_t req_lock;
  volatile int in_use;
};

static struct arm_vblk_dev arm_vblks[BLKDEV_MAX];
static int arm_vblk_count = 0;

static uint64_t blk_capacity_sectors = 0;
int virtio_blk_irq = -1;

static inline void vblk_reg_write32(uint8_t *mmio, uint32_t offset, uint32_t val) {
  *(volatile uint32_t*)(mmio + offset) = val;
}

static inline uint32_t vblk_reg_read32(uint8_t *mmio, uint32_t offset) {
  return *(volatile uint32_t*)(mmio + offset);
}

/**
 * Handles interrupts from all active VirtIO block devices.
 * Acknowledges the interrupt in each device's status register.
 */
void virtio_blk_handle_irq(void) {
  for (int i = 0; i < arm_vblk_count; i++) {
    struct arm_vblk_dev *d = &arm_vblks[i];
    if (!d->active || !d->mmio) continue;
    uint64_t flags = spinlock_acquire_irqsave(&d->lock);
    uint32_t status = vblk_reg_read32(d->mmio, VIRTIO_INTERRUPT_STATUS);
    if (status) {
      vblk_reg_write32(d->mmio, VIRTIO_INTERRUPT_ACK, status);
    }
    spinlock_release_irqrestore(&d->lock, flags);
  }
}

/* L67: no NVMe controller state on the MMIO transport. */
void virtio_blk_diag_row(void) {
}

int virtio_blk_health(void) {
  return 0;
}

static int arm_vblk_do_op(struct arm_vblk_dev *d, uint64_t sector, void* buf,
                          uint32_t type, uint32_t count);

static int arm_vblk_rw_dev(struct arm_vblk_dev *d, uint64_t sector, void *buf,
                           uint32_t count, uint32_t type) {
  if (!d || !d->active || !buf) return -1;
  uint64_t flags;
  while (1) {
    flags = spinlock_acquire_irqsave(&d->req_lock);
    if (!d->in_use) {
      d->in_use = 1;
      spinlock_release_irqrestore(&d->req_lock, flags);
      break;
    }
    spinlock_release_irqrestore(&d->req_lock, flags);
    safe_wfi();
  }

  int res = 0;
  if (count == 0) count = 1;
  if (arm_vblk_do_op(d, sector, buf, type, count) != 0) {
    res = -1;
  }
  {
    extern volatile uint64_t cpu_heartbeat_ms[];
    extern uint64_t timer_get_ms(void);
    cpu_heartbeat_ms[get_cpuid()] = timer_get_ms();
  }

  flags = spinlock_acquire_irqsave(&d->req_lock);
  d->in_use = 0;
  spinlock_release_irqrestore(&d->req_lock, flags);
  process_wake_all_deferred();
  return res;
}

static int arm_vblk_blk_read(void *ctx, uint64_t sector, void *buf, uint32_t count) {
  return arm_vblk_rw_dev((struct arm_vblk_dev *)ctx, sector, buf, count, VIRTIO_BLK_T_IN);
}

static int arm_vblk_blk_write(void *ctx, uint64_t sector, const void *buf, uint32_t count) {
  void *b = (void *)(uintptr_t)buf;
  return arm_vblk_rw_dev((struct arm_vblk_dev *)ctx, sector, b, count, VIRTIO_BLK_T_OUT);
}

/* NOTE: Do not place function pointers in static const .rodata on ARM64 —
 * Limine loads hobbyos.bin at a relocated physical address without ELF
 * relocations, so .rodata function pointers would hold unrelocated link-time
 * addresses. Build arm_vblk_ops on the stack inside virtio_blk_init(). */

static int arm_vblk_init_slot(int slot_idx, struct arm_vblk_dev *d, int dev_idx) {
  uint8_t *mmio = MMIO_BASE(slot_idx);
  spinlock_init(&d->lock);
  spinlock_init(&d->req_lock);
  d->in_use = 0;
  d->slot = slot_idx;
  d->mmio = mmio;
  d->irq = 48 + slot_idx;

  if (dev_idx >= 0 && dev_idx < ARM_STATIC_VQ_COUNT) {
    d->vq = &arm_static_vqs[dev_idx];
  } else {
    uint64_t pa = frame_alloc_contig(2);
    if (!pa) return -1;
    volatile uint8_t *zb = (volatile uint8_t *)pa;
    for (uint32_t z = 0; z < 8192u; z++) zb[z] = 0;
    d->vq = (struct virtq *)pa;
  }

  uint32_t status = 0;
  vblk_reg_write32(mmio, VIRTIO_STATUS, status);
  status |= 1; vblk_reg_write32(mmio, VIRTIO_STATUS, status);
  status |= 2; vblk_reg_write32(mmio, VIRTIO_STATUS, status);

  vblk_reg_write32(mmio, VIRTIO_DRIVER_FEAT_SEL, 1);
  vblk_reg_write32(mmio, VIRTIO_DRIVER_FEAT, 1);
  vblk_reg_write32(mmio, VIRTIO_DRIVER_FEAT_SEL, 0);
  vblk_reg_write32(mmio, VIRTIO_DRIVER_FEAT, 0);

  status |= 8; vblk_reg_write32(mmio, VIRTIO_STATUS, status);
  if (!(vblk_reg_read32(mmio, VIRTIO_STATUS) & 8)) return -1;

  vblk_reg_write32(mmio, VIRTIO_GUEST_PAGE_SIZE, 4096);
  vblk_reg_write32(mmio, VIRTIO_QUEUE_SEL, 0);
  uint32_t max_size = vblk_reg_read32(mmio, VIRTIO_QUEUE_NUM_MAX);
  if (max_size == 0) return -1;

  vblk_reg_write32(mmio, VIRTIO_QUEUE_NUM, 8);
  vblk_reg_write32(mmio, VIRTIO_QUEUE_ALIGN, 4096);

  uint32_t pfn = (uint32_t)((uint64_t)d->vq / 4096);
  vblk_reg_write32(mmio, VIRTIO_QUEUE_PFN, pfn);

  status |= 4; vblk_reg_write32(mmio, VIRTIO_STATUS, status);

  uint32_t cap_lo = vblk_reg_read32(mmio, 0x100);
  uint32_t cap_hi = vblk_reg_read32(mmio, 0x104);
  d->capacity_sectors = ((uint64_t)cap_hi << 32) | (uint64_t)cap_lo;
  d->ack_used_idx = 0;
  d->active = 1;
  return 0;
}

/**
 * Scans all VirtIO MMIO slots for VirtIO block devices, initializes each,
 * and registers them with blkdev_register().
 */
int virtio_blk_init(void) {
  struct blkdev_ops arm_vblk_ops;
  arm_vblk_ops.read = arm_vblk_blk_read;
  arm_vblk_ops.write = arm_vblk_blk_write;

  arm_vblk_count = 0;
  for (int i = 0; i < 32 && arm_vblk_count < BLKDEV_MAX; i++) {
    uint8_t* mmio = MMIO_BASE(i);
    uint32_t magic = *(volatile uint32_t*)(mmio + VIRTIO_MAGIC);
    uint32_t devid = *(volatile uint32_t*)(mmio + VIRTIO_DEVICE_ID);
    if (magic == 0x74726976 && devid == 2) {
      struct arm_vblk_dev *d = &arm_vblks[arm_vblk_count];
      if (arm_vblk_init_slot(i, d, arm_vblk_count) != 0) continue;
      if (arm_vblk_count == 0) {
        virtio_blk_irq = d->irq;
        blk_capacity_sectors = d->capacity_sectors;
      }
      int rid = blkdev_register(BLKDEV_BUS_VIRTIO, "VirtIO_Block",
                                d->capacity_sectors, 512, 0, 0,
                                &arm_vblk_ops, d);
      if (arm_vblk_count == 0 && rid >= 0) {
        g_primary_blkdev_id = rid;
        g_boot_blkdev_id = rid;
      }
      arm_vblk_count++;
    }
  }
  return arm_vblk_count > 0 ? 0 : -1;
}

extern void uart_puts(const char* s);
extern void uart_print_hex(uint64_t val);
extern void safe_wfi(void);
extern int print_int(int val);

/**
 * Internal helper to perform a block operation (Read or Write) over
 * `count` consecutive sectors in ONE device request.  Sets up the
 * 3-descriptor chain (Header, Data, Status) and notifies the device.
 * The virtio-blk data descriptor length covers count * 512 bytes; the
 * device reads/writes `count` sectors starting at `sector`.  buf must be
 * physically contiguous (all callers use identity-mapped kernel or
 * physical-block memory).
 *
 * Parameters:
 *   sector - First target sector index on disk.
 *   buf    - Data buffer in memory.
 *   type   - VIRTIO_BLK_T_IN or VIRTIO_BLK_T_OUT.
 *   count  - Number of consecutive sectors (>= 1).
 *
 * Returns:
 *   0 on success, -1 on failure.
 */
static int arm_vblk_do_op(struct arm_vblk_dev *d, uint64_t sector, void* buf,
                          uint32_t type, uint32_t count) {
  uint64_t flags = spinlock_acquire_irqsave(&d->lock);
  if (!d->mmio || !d->vq) {
    spinlock_release_irqrestore(&d->lock, flags);
    return -1;
  }
  if (count == 0) count = 1;
  if (count > 1024) count = 1024; /* 512 KiB cap per request */

  struct virtq *dvq = d->vq;
  d->req.type = type;
  d->req.reserved = 0;
  d->req.sector = sector;

  // Descriptor 0: The request header
  dvq->desc[0].addr = (uint64_t)&d->req;
  dvq->desc[0].len = sizeof(struct virtio_blk_req);
  dvq->desc[0].flags = 1; // VIRTQ_DESC_F_NEXT
  dvq->desc[0].next = 1;

  // Descriptor 1: The data buffer (count sectors)
  dvq->desc[1].addr = (uint64_t)buf;
  dvq->desc[1].len = 512 * count;
  dvq->desc[1].flags = 1 | (type == VIRTIO_BLK_T_IN ? 2 : 0); // VIRTQ_DESC_F_NEXT | VIRTQ_DESC_F_WRITE
  dvq->desc[1].next = 2;

  // Descriptor 2: The status byte
  dvq->desc[2].addr = (uint64_t)&d->status;
  dvq->desc[2].len = 1;
  dvq->desc[2].flags = 2; // VIRTQ_DESC_F_WRITE
  dvq->desc[2].next = 0;

  // Publish to available ring
  uint16_t head_idx = dvq->avail.idx;
  dvq->avail.ring[head_idx % 8] = 0; // head descriptor is 0

  arch_memory_barrier();
  dvq->avail.idx++;
  arch_memory_barrier();

  // Notify device
  vblk_reg_write32(d->mmio, VIRTIO_QUEUE_NOTIFY, 0);

  spinlock_release_irqrestore(&d->lock, flags);

  uint64_t wait_guard = 0;
  while (*(volatile uint16_t*)&dvq->used.idx == d->ack_used_idx) {
    if ((wait_guard & 0xFFF) == 0) {
      extern volatile uint64_t cpu_heartbeat_ms[];
      extern uint64_t timer_get_ms(void);
      cpu_heartbeat_ms[get_cpuid()] = timer_get_ms();
    }
    arch_memory_barrier();
    if ((++wait_guard & 0xFFFFFFF) == 0) {
      uart_puts("[BLKDIAG] waiting used.idx=");
      uart_print_hex(dvq->used.idx);
      uart_puts(" ack=");
      uart_print_hex(d->ack_used_idx);
      uart_puts("\n");
    }
  }

  uint64_t relock_flags = spinlock_acquire_irqsave(&d->lock);

  d->ack_used_idx = dvq->used.idx;
  arch_memory_barrier();

  uint32_t int_status = vblk_reg_read32(d->mmio, VIRTIO_INTERRUPT_STATUS);
  if (int_status) {
    vblk_reg_write32(d->mmio, VIRTIO_INTERRUPT_ACK, int_status);
  }

  int res = (d->status == 0 ? 0 : -1);
  spinlock_release_irqrestore(&d->lock, relock_flags);
  return res;
}

int virtio_blk_read_raw(uint64_t sector, void* buf, uint32_t count) {
  if (g_boot_blkdev_id >= 0 && g_boot_blkdev_id != g_primary_blkdev_id) {
    return blkdev_read(g_boot_blkdev_id, sector, buf, count ? count : 1) == 0 ? 0 : -1;
  }
  if (arm_vblk_count == 0) return -1;
  return arm_vblk_rw_dev(&arm_vblks[0], sector, buf, count, VIRTIO_BLK_T_IN);
}

int virtio_blk_write_raw(uint64_t sector, const void* buf, uint32_t count) {
  if (sector == 0) {
    static int guard_once;
    if (guard_once++ < 4) {
      uart_puts("[BLK-GUARD] refused write to sector 0, caller LR=");
      uart_print_hex((uint64_t)__builtin_return_address(0));
      uart_puts("\n");
    }
    return -1;
  }
  if (g_boot_blkdev_id >= 0 && g_boot_blkdev_id != g_primary_blkdev_id) {
    return blkdev_write_kernel(g_boot_blkdev_id, sector, buf, count ? count : 1) == 0 ? 0 : -1;
  }
  if (arm_vblk_count == 0) return -1;
  return arm_vblk_rw_dev(&arm_vblks[0], sector, (void*)buf, count, VIRTIO_BLK_T_OUT);
}

#endif

/* ---------------------------------------------------------------------
 * Public block API (shared, arch-neutral): routes reads through the
 * block-level read cache (docs/blk-cache.md) when it is ready, and keeps
 * cached copies coherent on writes (raw write COMMITS first, then the
 * written range is invalidated — never the reverse, otherwise a
 * concurrent reader could refill stale data between the two).
 * ------------------------------------------------------------------- */

int virtio_blk_read_sector(uint64_t sector, void* buf, uint32_t count) {
  if (blk_cache_is_ready())
    return blk_cache_read(sector, buf, count);
  return virtio_blk_read_raw(sector, buf, count);
}

int virtio_blk_write_sector(uint64_t sector, const void* buf, uint32_t count) {
  int rc = virtio_blk_write_raw(sector, buf, count);
  blk_cache_invalidate(sector, count);
  return rc;
}

int virtio_blk_read_part(uint64_t part_lba, uint64_t part_sectors,
                         uint64_t sector, void *buf, uint32_t count) {
  if (!buf || count == 0) return -1;
  if (part_sectors > 0 &&
      (sector >= part_sectors || (uint64_t)count > part_sectors - sector))
    return -1;
  return virtio_blk_read_sector(part_lba + sector, buf, count);
}

int virtio_blk_write_part(uint64_t part_lba, uint64_t part_sectors,
                          uint64_t sector, const void *buf, uint32_t count) {
  if (!buf || count == 0) return -1;
  if (part_sectors > 0 &&
      (sector >= part_sectors || (uint64_t)count > part_sectors - sector))
    return -1;
  return virtio_blk_write_sector(part_lba + sector, buf, count);
}

int virtio_blk_rw_part_vec(uint64_t part_lba, uint64_t part_sectors,
                           uint64_t sector, void *const *bufs, uint32_t nbuf,
                           uint32_t nsec_each, int wr) {
  if (!bufs || nbuf == 0 || nsec_each == 0) return -1;
  uint64_t total = (uint64_t)nbuf * (uint64_t)nsec_each;
  if (total / (uint64_t)nsec_each != (uint64_t)nbuf) return -1;
  if (part_sectors > 0 &&
      (sector >= part_sectors || total > part_sectors - sector))
    return -1;
  if (part_lba > UINT64_MAX - sector) return -1;
  uint64_t lba = part_lba + sector;
  if (lba > UINT64_MAX - total) return -1;
  for (uint32_t i = 0; i < nbuf; i++) {
    if (!bufs[i]) return -1;
  }
  if (wr && lba == 0) {
    static int guard_once;
    if (guard_once++ < 4) {
      uart_puts("[BLK-GUARD] refused vectored write to sector 0, caller LR=");
      uart_print_hex((uint64_t)__builtin_return_address(0));
      uart_puts("\n");
    }
    return -1;
  }
#ifdef __x86_64__
  if (g_boot_blkdev_id < 0 || g_boot_blkdev_id == g_primary_blkdev_id) {
    int rc = nvme_rw_vec_ns(1u, nvme_id.valid ? nvme_id.nsze : 0u, lba, bufs,
                            nbuf, nsec_each, wr);
    if (wr) {
      uint64_t inv_lba = lba;
      uint64_t inv_rem = total;
      while (inv_rem > 0) {
        uint32_t chunk =
            inv_rem > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)inv_rem;
        blk_cache_invalidate(inv_lba, chunk);
        inv_lba += chunk;
        inv_rem -= chunk;
      }
    }
    return rc;
  }
#endif
  for (uint32_t i = 0; i < nbuf; i++) {
    uint64_t off = (uint64_t)i * (uint64_t)nsec_each;
    int rc = wr ? virtio_blk_write_sector(lba + off, bufs[i], nsec_each)
                : virtio_blk_read_raw(lba + off, bufs[i], nsec_each);
    if (rc != 0) return -1;
  }
  return 0;
}

#ifndef __x86_64__
uint64_t virtio_blk_sectors(void) {
  if (g_boot_blkdev_id >= 0 && g_boot_blkdev_id != g_primary_blkdev_id) {
    const struct blkdev_info *d = blkdev_get(g_boot_blkdev_id);
    return d ? d->sectors : 0;
  }
  return blk_capacity_sectors;
}
/* cp/ext2: the data disk is an x86_64 NVMe namespace (see the x86 section);
 * the ARM virtio-mmio transport is single-device, so ARM has none. */
int blk_data_present(void) { return 0; }
uint64_t blk_data_sectors(void) { return 0; }
int blk_data_read(uint64_t sector, void *buf, uint32_t count) {
  (void)sector; (void)buf; (void)count;
  return -1;
}
int blk_data_write(uint64_t sector, const void *buf, uint32_t count) {
  (void)sector; (void)buf; (void)count;
  return -1;
}
int blk_data_rw_vec(uint64_t sector, void *const *bufs, uint32_t nbuf,
                    uint32_t nsec_each, int wr) {
  (void)sector; (void)bufs; (void)nbuf; (void)nsec_each; (void)wr;
  return -1;
}
void blk_data_stats(uint64_t *cmds, uint64_t *sectors, uint32_t *max_sectors) {
  if (cmds) *cmds = 0;
  if (sectors) *sectors = 0;
  if (max_sectors) *max_sectors = 0;
}
/* cp-fat: the ARM transport has no shared token holder to name. */
void blk_token_diag_row(const char *why) { (void)why; }
void blk_token_wait_row(void) {}
int blk_token_is_held_by(int pid) { (void)pid; return 0; }
#endif
