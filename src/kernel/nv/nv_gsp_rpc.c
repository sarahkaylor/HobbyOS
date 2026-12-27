/*
 * nv_gsp_rpc.c - Shared-memory ring transport and synchronous RPC layer for
 *                NVIDIA Ada (AD102) and Blackwell (GB202) GSP-RM (r535 / r570).
 *
 * Transport overview:
 *   - Two lock-free page-granular circular queues live in DMA-coherent shared
 *     memory (`cmdq` for CPU->GSP requests, `msgq` for GSP->CPU replies and
 *     async events). Each queue reserves page 0 for its TX/RX control header
 *     and pages 1..msgCount for 4 KiB ring elements.
 *   - Header pointers are crossed by NVIDIA's msgq protocol:
 *       * CPU owns `cmdq.tx.writePtr` and `cmdq.rx.readPtr` (which is the
 *         consumer index for GSP->CPU `msgq`, kept on the CPU-written header
 *         page to avoid false cache-line sharing with GSP).
 *       * GSP owns `msgq.tx.writePtr` and `msgq.rx.readPtr` (which is the
 *         consumer index for CPU->GSP `cmdq`).
 *   - Large RPCs (> 64 KiB minus headers) are split across a primary message
 *     followed by one or more `CONTINUATION_RECORD` messages on send, and
 *     reassembled back into a single contiguous buffer on receive.
 */

#ifdef __x86_64__

#include "nv_priv.h"
#include "nv_internal.h"
#include "nv_core.h"
#include "errno.h"
#include "frame.h"
#include "kmem.h"
#include "lock.h"
#include "gic.h"
#include "timer.h"
#include "process.h"

/* ---- GSP shared-memory ring geometry & framing --------------------------- */
static constexpr uint32_t GSP_PAGE_SIZE     = 4096U;
static constexpr uint32_t GSP_PAGE_MASK     = GSP_PAGE_SIZE - 1U;
static constexpr uint32_t GSP_MSG_MAX_PAGES = 16U;
static constexpr uint32_t GSP_MSG_MAX_SIZE  = GSP_PAGE_SIZE * GSP_MSG_MAX_PAGES;
static constexpr uint32_t GSP_MSG_MIN_SIZE  = 64U;

static constexpr uint32_t GSP_MSGQ_VERSION       = 0U;
static constexpr uint32_t GSP_MSGQ_FLAGS_DEFAULT = 1U;

static constexpr uint32_t GSP_MSG_AUTH_TAG_BYTES = 16U;
static constexpr uint32_t GSP_MSG_AAD_BYTES      = 16U;

static constexpr uint32_t GSP_RPC_ALIGN          = 8U;
static constexpr uint32_t GSP_RPC_ALIGN_MASK     = GSP_RPC_ALIGN - 1U;
static constexpr uint32_t GSP_RPC_HEADER_VERSION = 0x03000000U;
/* Little-endian ASCII "VRPC" magic required in every GSP RPC header. */
static constexpr uint32_t GSP_RPC_SIGNATURE =
    ((uint32_t)'C' << 24) | ((uint32_t)'P' << 16) |
    ((uint32_t)'R' << 8)  |  (uint32_t)'V';
static constexpr uint32_t GSP_RPC_RESULT_UNSET   = 0xFFFFFFFFU;

static constexpr uint32_t GSP_CSUM_STRIDE        = (uint32_t)sizeof(uint64_t);
static constexpr uint32_t GSP_CSUM_FOLD_SHIFT    = 32U;
static constexpr uint64_t GSP_CSUM_LO_MASK       = 0xFFFFFFFFULL;

/* ---- GSP-RM vGPU RPC function IDs & async event IDs ---------------------- */
static constexpr uint32_t NV_VGPU_MSG_FUNCTION_FREE                = 10U;
static constexpr uint32_t NV_VGPU_MSG_FUNCTION_UPDATE_BAR_PDE      = 70U;
static constexpr uint32_t NV_VGPU_MSG_FUNCTION_CONTINUATION_RECORD = 71U;
static constexpr uint32_t NV_VGPU_MSG_FUNCTION_GSP_RM_CONTROL      = 76U;
static constexpr uint32_t NV_VGPU_MSG_FUNCTION_GSP_RM_ALLOC        = 103U;

static constexpr uint32_t NV_VGPU_MSG_EVENT_GSP_INIT_DONE               = 0x1001U;
static constexpr uint32_t NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER       = 0x1002U;
static constexpr uint32_t NV_VGPU_MSG_EVENT_POST_EVENT                  = 0x1003U;
static constexpr uint32_t NV_VGPU_MSG_EVENT_RC_TRIGGERED                = 0x1004U;
static constexpr uint32_t NV_VGPU_MSG_EVENT_MMU_FAULT_QUEUED            = 0x1005U;
static constexpr uint32_t NV_VGPU_MSG_EVENT_OS_ERROR_LOG                = 0x1006U;
static constexpr uint32_t NV_VGPU_MSG_EVENT_UCODE_LIBOS_PRINT           = 0x100CU;
static constexpr uint32_t NV_VGPU_MSG_EVENT_PERF_BRIDGELESS_INFO_UPDATE = 0x100FU;
static constexpr uint32_t NV_VGPU_MSG_EVENT_GSP_SEND_USER_SHARED_DATA   = 0x101BU;
static constexpr uint32_t NV_VGPU_MSG_EVENT_GSP_LOCKDOWN_NOTICE         = 0x101CU;
static constexpr uint32_t NV_VGPU_MSG_EVENT_GSP_POST_NOCAT_RECORD       = 0x1020U;

/* ---- GSP RM status codes mapped to kernel -errno ------------------------- */
static constexpr uint32_t NV_RM_OK                = 0x00U;
static constexpr uint32_t NV_RM_ERR_NO_MEMORY     = 0x51U;
static constexpr uint32_t NV_RM_ERR_NOT_READY     = 0x55U;
static constexpr uint32_t NV_RM_ERR_TIMEOUT_RETRY = 0x66U;

/* ---- GSP CPU sequencer opcodes & command-stream layout ------------------- */
static constexpr uint32_t GSP_SEQ_OP_REG_WRITE          = 0U;
static constexpr uint32_t GSP_SEQ_OP_REG_MODIFY         = 1U;
static constexpr uint32_t GSP_SEQ_OP_REG_POLL           = 2U;
static constexpr uint32_t GSP_SEQ_OP_DELAY_US           = 3U;
static constexpr uint32_t GSP_SEQ_OP_REG_STORE          = 4U;
static constexpr uint32_t GSP_SEQ_OP_CORE_RESET         = 5U;
static constexpr uint32_t GSP_SEQ_OP_CORE_START         = 6U;
static constexpr uint32_t GSP_SEQ_OP_CORE_WAIT_FOR_HALT = 7U;
static constexpr uint32_t GSP_SEQ_OP_CORE_RESUME        = 8U;

static constexpr uint32_t GSP_SEQ_DWORDS_REG_WRITE  = 2U;
static constexpr uint32_t GSP_SEQ_DWORDS_REG_MODIFY = 3U;
static constexpr uint32_t GSP_SEQ_DWORDS_REG_POLL   = 5U;
static constexpr uint32_t GSP_SEQ_DWORDS_DELAY_US   = 1U;
static constexpr uint32_t GSP_SEQ_DWORDS_REG_STORE  = 2U;

static constexpr uint32_t GSP_SEQ_HDR_BYTES         = 40U;
static constexpr uint32_t GSP_SEQ_HDR_CMD_INDEX_DW  = 1U;
static constexpr uint32_t GSP_SEQ_HDR_REGSAVE_DW    = 2U;
static constexpr uint32_t GSP_SEQ_HDR_REGSAVE_SLOTS = 8U;
static constexpr uint32_t GSP_SEQ_HDR_CMDS_DW       = 10U;
static constexpr uint32_t GSP_SEQ_POLL_DEFAULT_US   = 4000000U;
static constexpr uint32_t GSP_SEQ_POLL_STEP_US      = 10U;
static constexpr int      GSP_SEQ_HALT_POLL_ITERS   = 200000;

/* ---- GSP Falcon / RISC-V register offsets (relative to NV_FLCN_GSP_BASE) - */
static constexpr uint32_t NV_FLCN_MAILBOX0                   = 0x040U;
static constexpr uint32_t NV_FLCN_MAILBOX1                   = 0x044U;
static constexpr uint32_t NV_FLCN_CPUCTL                     = 0x100U;
static constexpr uint32_t NV_FLCN_CPUCTL_STARTCPU            = 0x00000002U;
static constexpr uint32_t NV_FLCN_CPUCTL_HALTED              = 0x00000010U;
static constexpr uint32_t NV_FLCN_CPUCTL_ALIAS_EN            = 0x00000040U;
static constexpr uint32_t NV_FLCN_DMACTL                     = 0x10CU;
static constexpr uint32_t NV_FLCN_CPUCTL_ALIAS               = 0x130U;
static constexpr uint32_t NV_FLCN_FBIF_CTL                   = 0x624U;
static constexpr uint32_t NV_FLCN_FBIF_CTL_ALLOW_PHYS_NO_CTX = 0x00000080U;
static constexpr uint32_t NV_FLCN_QUEUE_HEAD0                = 0x0C00U;
static constexpr uint32_t NV_FLCN_RISCV_CPUCTL               = 0x1388U;
static constexpr uint32_t GSP_CMDQ_DOORBELL_VAL              = 0x00000000U;

/* ---- Local APIC IPI constants for waking cross-CPU RPC waiters ----------- */
static constexpr uint32_t LAPIC_MAX_CPUS        = 64U;
static constexpr uint32_t LAPIC_IPI_WAKE_VECTOR = 0x00000081U;
static constexpr int32_t  GSP_NO_WAITER_CPU     = -1;

/* ---- Polling, drain, and diagnostic bounds ------------------------------- */
static constexpr int      GSP_FAST_POLL_ITERS       = 50;
static constexpr uint64_t GSP_FAST_POLL_STEP_US     = 10ULL;
static constexpr int      GSP_CMDQ_SPACE_POLL_ITERS = 1000000;
static constexpr uint64_t GSP_CMDQ_SPACE_POLL_US    = 2ULL;
static constexpr uint32_t GSP_RPC_REPLY_TIMEOUT_MS  = 10000U;
static constexpr uint32_t GSP_DRAIN_TIMEOUT_MS      = 50U;
static constexpr int      GSP_DRAIN_MAX_EVENTS      = 32;
static constexpr uint32_t GSP_BUF_GROWTH_FACTOR     = 2U;
static constexpr uint32_t GSP_OS_ERROR_LOG_STR_OFF  = 12U;
static constexpr uint32_t GSP_OS_ERROR_LOG_MAX_STR  = 255U;
static constexpr uint32_t GSP_ERR_DUMP_MAX_BYTES    = 64U;
static constexpr uint32_t GSP_HEX_NIBBLE_SHIFT      = 4U;
static constexpr uint8_t  GSP_HEX_NIBBLE_MASK       = 0x0FU;
static constexpr int      GSP_ALLOC_ERR_LOG_LIMIT   = 8;
static constexpr int      GSP_ALLOC_ERR_DUMP_LIMIT  = 2;
static constexpr int      GSP_CTRL_ERR_LOG_LIMIT    = 16;
static constexpr int      GSP_FAULT_LOG_LIMIT       = 16;
static constexpr int      GSP_RC_LOG_LIMIT          = 16;
static constexpr int      GSP_NOCAT_LOG_LIMIT       = 16;
static constexpr int      GSP_UNKNOWN_EVT_LOG_LIMIT = 16;
static constexpr uint32_t GSP_RC_HDR_BYTES          = 48U;
static constexpr uint32_t GSP_RC_DUMP_DWORDS        = 16U;
static constexpr uint32_t GSP_NOCAT_DUMP_DWORDS     = 12U;
static constexpr uint32_t GSP_FAULT_DUMP_DWORDS     = 8U;
static constexpr uint32_t GSP_RC_ASCII_MAX          = 256U;
static constexpr uint32_t GSP_NOCAT_ASCII_MAX       = 192U;
static constexpr uint32_t GSP_ASCII_MIN_RUN         = 6U;
static constexpr uint8_t  GSP_ASCII_PRINT_LO        = 0x20U;
static constexpr uint8_t  GSP_ASCII_PRINT_HI        = 0x7EU;
static constexpr uint8_t  GSP_NVCD_GROUP_RM         = 1U;
static constexpr uint8_t  GSP_RMCD_TYPE_RCDIAG      = 147U; /* 0x93 RmRcDiagReport */
static constexpr uint32_t GSP_RCDIAG_MAX_ENTRIES    = 200U;
static constexpr uint32_t GSP_RCDIAG_REPORT_BYTES   = 3272U;
static constexpr uint32_t GSP_RCDIAG_LOG_MAX_RECS   = 8U;
static constexpr uint32_t GSP_RCDIAG_LOG_MAX_FIELDS = 48U;

/* OpenRM 570.144 rpc_rc_triggered_v17_02 header (48B) + RmRcDiagReport (3272B). */
struct gsp_rc_triggered_hdr {
  uint32_t engine_type;
  uint32_t chid;
  uint32_t gfid;
  uint32_t except_level;
  uint32_t except_type;
  uint32_t scope;
  uint16_t partition_attr_id;
  uint16_t _pad0;
  uint32_t mmu_fault_addr_lo;
  uint32_t mmu_fault_addr_hi;
  uint32_t mmu_fault_type;
  uint8_t  callback_needed;
  uint8_t  _pad1[3];
  uint32_t journal_buf_size;
};
_Static_assert(sizeof(struct gsp_rc_triggered_hdr) == GSP_RC_HDR_BYTES,
               "rpc_rc_triggered_v17_02 header must be 48 bytes");

struct gsp_nvcd_hdr {
  uint8_t  record_group;
  uint8_t  record_type;
  uint16_t record_size;
};

struct gsp_rc_journal_common {
  struct gsp_nvcd_hdr hdr;
  uint32_t gpu_tag;
  uint64_t cpu_tag;
  uint64_t timestamp;
  uint64_t state_mask;
  uint64_t p_next;
};
_Static_assert(sizeof(struct gsp_rc_journal_common) == 40U,
               "RmRCCommonJournal_RECORD must be 40 bytes");

struct gsp_rc_diag_entry {
  uint32_t offset;
  uint32_t tag;
  uint32_t value;
  uint32_t attribute;
};

struct gsp_rc_diag_hdr {
  uint16_t idx;
  uint16_t _pad0;
  uint32_t timestamp;
  uint16_t type;
  uint16_t _pad1;
  uint32_t flags;
  uint16_t count;
  uint16_t _pad2;
  uint32_t owner;
  uint32_t process_id;
};
_Static_assert(sizeof(struct gsp_rc_diag_hdr) == 28U,
               "RmRcDiag_RECORD header must be 28 bytes");

struct gsp_rc_diag_record {
  struct gsp_rc_diag_hdr   hdr;
  struct gsp_rc_diag_entry data[GSP_RCDIAG_MAX_ENTRIES];
};

struct gsp_rc_diag_report {
  struct gsp_rc_journal_common common;
  struct gsp_rc_diag_record    diag;
};
_Static_assert(sizeof(struct gsp_rc_diag_report) == GSP_RCDIAG_REPORT_BYTES,
               "RmRcDiagReport must be 3272 bytes (0x0CC8)");

/*
 * `wait_reply == GSP_RPC_PUSH_INIT_NOSEQ` marks pre-boot bootstrap RPCs
 * (`SET_SYSTEM_INFO`, `SET_REGISTRY`) queued before GSP RISC-V starts: they
 * must carry sequence=0 and do not wait for a response.
 */
static constexpr int GSP_RPC_PUSH_INIT_NOSEQ = 2;

/* ---- UPDATE_BAR_PDE & BAR2 instance-block diagnostics -------------------- */
static constexpr uint32_t GSP_BAR_IDX_1              = 1U;
static constexpr uint32_t GSP_BAR_IDX_2              = 2U;
static constexpr uint32_t GSP_BAR_TYPE_1             = 0U;
static constexpr uint32_t GSP_BAR_TYPE_2             = 1U;
static constexpr uint64_t GSP_BAR_PDE_DEFAULT_SHIFT  = 12ULL;
static constexpr uint32_t GSP_BAR2_DIAG_QWORDS       = 2U;
static constexpr uint32_t NV_VFN_BUS_BAR2_BLOCK      = 0xB80F48U;
static constexpr uint32_t NV_BUS_BAR_BLOCK_PTR_MASK  = 0x0FFFFFFFU;
static constexpr uint32_t NV_BUS_BAR_BLOCK_PTR_SHIFT = 12U;
static constexpr uint64_t NV_INST_PDB_OFF            = 0x200ULL;

/* ---- Wire-format queue & RPC structures ---------------------------------- */
struct nv_msgq_tx_hdr {
  uint32_t version;
  uint32_t size;
  uint32_t msgSize;
  uint32_t msgCount;
  uint32_t writePtr;
  uint32_t flags;
  uint32_t rxHdrOff;
  uint32_t entryOff;
};

struct nv_msgq_rx_hdr {
  uint32_t readPtr;
};

struct nv_gsp_msg_hdr {
  uint8_t  auth_tag_buffer[GSP_MSG_AUTH_TAG_BYTES];
  uint8_t  aad_buffer[GSP_MSG_AAD_BYTES];
  uint32_t checksum;
  uint32_t sequence;
  uint32_t elem_count;
  uint32_t pad;
  uint8_t  data[];
};

struct nv_gsp_rpc_hdr {
  uint32_t header_version;
  uint32_t signature;
  uint32_t length;
  uint32_t function;
  uint32_t rpc_result;
  uint32_t rpc_result_private;
  uint32_t sequence;
  uint32_t spare;
  uint8_t  data[];
};

static constexpr uint32_t GSP_MSG_HDR_SIZE =
    (uint32_t)sizeof(struct nv_gsp_msg_hdr);
static constexpr uint32_t GSP_RPC_HDR_SIZE =
    (uint32_t)sizeof(struct nv_gsp_rpc_hdr);
static constexpr uint32_t GSP_MAX_SINGLE_RPC_SIZE =
    GSP_MSG_MAX_SIZE - GSP_MSG_HDR_SIZE;
static constexpr uint32_t GSP_MAX_SINGLE_PAYLOAD_SIZE =
    GSP_MAX_SINGLE_RPC_SIZE - GSP_RPC_HDR_SIZE;

struct nv_rpc_alloc_entry {
  void    *ptr;
  uint64_t phys;
  uint32_t pages;
};

static constexpr int NV_RPC_ALLOC_SLOTS = 32;
static struct nv_rpc_alloc_entry g_alloc_slots[NV_RPC_ALLOC_SLOTS];
static spinlock_t g_alloc_lock;
static ylock_t    g_rpc_lock;

static uint8_t          *g_cmdq_base;
static uint8_t          *g_msgq_base;
static volatile uint32_t *g_cmdq_wptr;
static volatile uint32_t *g_cmdq_rptr;
static volatile uint32_t *g_msgq_wptr;
static volatile uint32_t *g_msgq_rptr;
static uint32_t           g_q_cnt;
static uint32_t           g_cmdq_seq;
static uint32_t           g_rpc_seq;

static volatile uint32_t g_gsp_irq_seq;
static volatile int32_t  g_gsp_waiter_pid;
static volatile int32_t  g_gsp_waiter_cpu = GSP_NO_WAITER_CPU;
static volatile int      g_init_done;
static volatile uint32_t g_rc_fault_pending;
static volatile uint32_t g_rc_fault_chid;

static void *rpc_alloc(uint32_t size) {
  uint32_t pages = (size + FRAME_SIZE - 1U) / FRAME_SIZE;
  if (pages == 0)
    pages = 1;
  uint64_t phys = (pages == 1) ? frame_alloc() : frame_alloc_contig((int)pages);
  if (!phys)
    return 0;
  void *virt = phys_to_virt(phys);
  memset(virt, 0, (uint64_t)pages * FRAME_SIZE);

  spinlock_acquire(&g_alloc_lock);
  int slot = -1;
  for (int i = 0; i < NV_RPC_ALLOC_SLOTS; i++) {
    if (!g_alloc_slots[i].ptr) {
      g_alloc_slots[i].ptr = virt;
      g_alloc_slots[i].phys = phys;
      g_alloc_slots[i].pages = pages;
      slot = i;
      break;
    }
  }
  spinlock_release(&g_alloc_lock);

  if (slot < 0) {
    for (uint32_t i = 0; i < pages; i++)
      frame_free(phys + (uint64_t)i * FRAME_SIZE);
    return 0;
  }
  return virt;
}

static void rpc_free(void *ptr) {
  if (!ptr)
    return;
  uint64_t phys = 0;
  uint32_t pages = 0;
  spinlock_acquire(&g_alloc_lock);
  for (int i = 0; i < NV_RPC_ALLOC_SLOTS; i++) {
    if (g_alloc_slots[i].ptr == ptr) {
      phys = g_alloc_slots[i].phys;
      pages = g_alloc_slots[i].pages;
      g_alloc_slots[i].ptr = 0;
      g_alloc_slots[i].phys = 0;
      g_alloc_slots[i].pages = 0;
      break;
    }
  }
  spinlock_release(&g_alloc_lock);
  for (uint32_t i = 0; i < pages; i++)
    frame_free(phys + (uint64_t)i * FRAME_SIZE);
}

static int rm_status_to_errno(uint32_t status) {
  switch (status) {
  case NV_RM_OK:
    return 0;
  case NV_RM_ERR_NOT_READY:
  case NV_RM_ERR_TIMEOUT_RETRY:
    return -EBUSY;
  case NV_RM_ERR_NO_MEMORY:
    return -ENOMEM;
  default:
    return -EINVAL;
  }
}

/*
 * Called from the GPU MSI interrupt handler when GSP asserts its stall/msgq
 * vector. Wakes any sleeping waiter task and, if the waiter is halted in
 * `safe_wfi()` on a different CPU, kicks that core with a fixed LAPIC IPI.
 */
void nv_gsp_irq_notify(void) {
  g_gsp_irq_seq++;
  int32_t pid = g_gsp_waiter_pid;
  if (pid > 0)
    process_wakeup(pid);

  int32_t wcpu = g_gsp_waiter_cpu;
  if (wcpu >= 0 && (uint32_t)wcpu != get_cpuid() &&
      (uint32_t)wcpu < LAPIC_MAX_CPUS) {
    lapic_send_ipi((uint32_t)wcpu, LAPIC_IPI_WAKE_VECTOR);
  }
}

int nv_gsp_rpc_init(struct nv_dma_buf *shm_buf, uint32_t cmdq_off,
                    uint32_t msgq_off, uint32_t q_size) {
  spinlock_init(&g_alloc_lock);
  lock_register(&g_alloc_lock, "nv_rpc_alloc", LOCK_RANK_BACKEND,
                LOCK_CLASS_PROCESS);
  ylock_init(&g_rpc_lock);

  g_cmdq_base = shm_buf->virt + cmdq_off;
  g_msgq_base = shm_buf->virt + msgq_off;

  struct nv_msgq_tx_hdr *cmd_tx = (struct nv_msgq_tx_hdr *)g_cmdq_base;
  struct nv_msgq_rx_hdr *cmd_rx =
      (struct nv_msgq_rx_hdr *)(g_cmdq_base + sizeof(struct nv_msgq_tx_hdr));
  struct nv_msgq_tx_hdr *msg_tx = (struct nv_msgq_tx_hdr *)g_msgq_base;
  struct nv_msgq_rx_hdr *msg_rx =
      (struct nv_msgq_rx_hdr *)(g_msgq_base + sizeof(struct nv_msgq_tx_hdr));

  /* Page 0 holds the TX/RX header; pages 1..msgCount hold ring entries. */
  cmd_tx->version = GSP_MSGQ_VERSION;
  cmd_tx->size = q_size;
  cmd_tx->entryOff = GSP_PAGE_SIZE;
  cmd_tx->msgSize = GSP_PAGE_SIZE;
  cmd_tx->msgCount = (q_size - GSP_PAGE_SIZE) / GSP_PAGE_SIZE;
  cmd_tx->writePtr = 0;
  cmd_tx->flags = GSP_MSGQ_FLAGS_DEFAULT;
  cmd_tx->rxHdrOff = (uint32_t)sizeof(struct nv_msgq_tx_hdr);

  /*
   * Crossed RX pointers: GSP updates `msg_rx->readPtr` as it consumes `cmdq`,
   * while the CPU updates `cmd_rx->readPtr` as it consumes `msgq`.
   */
  g_q_cnt = cmd_tx->msgCount;
  g_cmdq_wptr = &cmd_tx->writePtr;
  g_cmdq_rptr = &msg_rx->readPtr;
  g_msgq_wptr = &msg_tx->writePtr;
  g_msgq_rptr = &cmd_rx->readPtr;

  g_cmdq_seq = 0;
  g_rpc_seq = 0;
  g_init_done = 0;
  nv_clflush_range(g_cmdq_base, GSP_PAGE_SIZE);
  nv_clflush_range(g_msgq_base, GSP_PAGE_SIZE);
  return 0;
}

static uint32_t msgq_used_pages(void) {
  uint32_t wptr = *g_msgq_wptr;
  uint32_t rptr = *g_msgq_rptr;
  uint32_t used = wptr + g_q_cnt - rptr;
  if (used >= g_q_cnt)
    used -= g_q_cnt;
  return used;
}

static int msgq_wait_pages(uint32_t gsp_rpc_len, uint32_t timeout_ms) {
  uint32_t needed = (GSP_MSG_HDR_SIZE + gsp_rpc_len + GSP_PAGE_MASK) /
                    GSP_PAGE_SIZE;
  if (!needed || needed >= g_q_cnt)
    return -EINVAL;

  /* Fast micro-poll first so sub-ms RPCs complete without sleep overhead. */
  for (int i = 0; i < GSP_FAST_POLL_ITERS; i++) {
    uint32_t used = msgq_used_pages();
    if (used >= needed)
      return (int)used;
    nv_udelay(GSP_FAST_POLL_STEP_US);
  }

  uint64_t start_ms = timer_get_ms();
  for (;;) {
    struct process *cur = current_process();
    if (cur)
      g_gsp_waiter_pid = cur->pid;
    g_gsp_waiter_cpu = (int32_t)get_cpuid();
    __asm__ volatile("mfence" ::: "memory");

    uint32_t used = msgq_used_pages();
    if (used >= needed) {
      g_gsp_waiter_cpu = GSP_NO_WAITER_CPU;
      g_gsp_waiter_pid = 0;
      return (int)used;
    }

    if ((timer_get_ms() - start_ms) >= (uint64_t)timeout_ms) {
      g_gsp_waiter_cpu = GSP_NO_WAITER_CPU;
      g_gsp_waiter_pid = 0;
      return -ETIMEDOUT;
    }

    safe_wfi();
    g_gsp_waiter_cpu = GSP_NO_WAITER_CPU;
    g_gsp_waiter_pid = 0;
  }
}

static struct nv_gsp_msg_hdr *msgq_entry(void) {
  uint32_t rptr = *g_msgq_rptr;
  return (struct nv_gsp_msg_hdr *)(g_msgq_base + GSP_PAGE_SIZE +
                                   rptr * GSP_PAGE_SIZE);
}

/*
 * Pop one msgq element (which may span multiple ring pages and wrap around the
 * end of the ring) into `dst`, then publish the updated `g_msgq_rptr`.
 * When `continuation` is set, validates the `CONTINUATION_RECORD` header and
 * strips `GSP_RPC_HDR_SIZE` so only the appended payload bytes are copied.
 */
static int msgq_recv_one(uint8_t *dst, uint32_t expected, int continuation,
                         uint32_t timeout_ms) {
  int rc = msgq_wait_pages(expected, timeout_ms);
  if (rc < 0)
    return rc;

  struct nv_gsp_msg_hdr *mqe = msgq_entry();
  if (continuation) {
    struct nv_gsp_rpc_hdr *crpc = (struct nv_gsp_rpc_hdr *)mqe->data;
    if (crpc->function != NV_VGPU_MSG_FUNCTION_CONTINUATION_RECORD) {
      uart_puts("[NV] FAIL: expected continuation record, got fn=");
      print_int((int)crpc->function);
      uart_puts("\n");
      return -EIO;
    }
  }

  uint32_t rptr = *g_msgq_rptr;
  uint32_t total_pages =
      (GSP_MSG_HDR_SIZE + expected + GSP_PAGE_MASK) / GSP_PAGE_SIZE;
  uint32_t linear_cap = ((g_q_cnt - rptr) * GSP_PAGE_SIZE) - GSP_MSG_HDR_SIZE;
  uint32_t chunk = (expected < linear_cap) ? expected : linear_cap;

  if (continuation)
    memcpy(dst, mqe->data + GSP_RPC_HDR_SIZE, chunk - GSP_RPC_HDR_SIZE);
  else
    memcpy(dst, mqe->data, chunk);

  uint32_t rem = expected - chunk;
  if (rem) {
    const uint8_t *wrap_src = g_msgq_base + GSP_PAGE_SIZE;
    memcpy(dst + (continuation ? (chunk - GSP_RPC_HDR_SIZE) : chunk),
           wrap_src, rem);
  }

  rptr = (rptr + total_pages) % g_q_cnt;
  __asm__ volatile("mfence" ::: "memory");
  *g_msgq_rptr = rptr;
  return 0;
}

/*
 * Receive a complete GSP RPC message, reassembling any trailing
 * `CONTINUATION_RECORD` elements into a single contiguous `rpc_alloc()` buffer.
 * A response larger than `GSP_MAX_SINGLE_RPC_SIZE` fills the first element to
 * capacity and streams remaining payload in subsequent continuation elements;
 * callers may also pass `(expected_fn, min_expected_len)` so `min_expected_len`
 * only enforces continuation reads for a matching reply and never misreads an
 * intervening shorter async event (e.g. `POST_NOCAT_RECORD`) as fragmented.
 */
static struct nv_gsp_rpc_hdr *msgq_recv_full(uint32_t expected_fn,
                                             uint32_t min_expected_len,
                                             uint32_t timeout_ms,
                                             int *err_out) {
  int rc = msgq_wait_pages(GSP_RPC_HDR_SIZE, timeout_ms);
  if (rc < 0) {
    *err_out = rc;
    return 0;
  }

  struct nv_gsp_msg_hdr *mqe = msgq_entry();
  struct nv_gsp_rpc_hdr *peek = (struct nv_gsp_rpc_hdr *)mqe->data;
  uint32_t first_len = peek->length;
  if (first_len > GSP_MAX_SINGLE_RPC_SIZE || first_len < GSP_RPC_HDR_SIZE) {
    *err_out = -EIO;
    return 0;
  }

  uint32_t want_min =
      (expected_fn != 0U && peek->function == expected_fn)
          ? min_expected_len
          : 0U;
  uint32_t alloc_sz = (first_len > want_min) ? first_len : want_min;
  uint8_t *buf = (uint8_t *)rpc_alloc(alloc_sz);
  if (!buf) {
    *err_out = -ENOMEM;
    return 0;
  }

  rc = msgq_recv_one(buf, first_len, 0, timeout_ms);
  if (rc < 0) {
    rpc_free(buf);
    *err_out = rc;
    return 0;
  }

  uint32_t got = first_len;
  uint32_t remain = (want_min > got) ? (want_min - got) : 0U;

  while (remain ||
         (first_len == GSP_MAX_SINGLE_RPC_SIZE && msgq_used_pages() >= 1U)) {
    if (!remain) {
      struct nv_gsp_rpc_hdr *next =
          (struct nv_gsp_rpc_hdr *)msgq_entry()->data;
      if (next->function != NV_VGPU_MSG_FUNCTION_CONTINUATION_RECORD)
        break;
    }

    rc = msgq_wait_pages(GSP_RPC_HDR_SIZE, timeout_ms);
    if (rc < 0) {
      rpc_free(buf);
      *err_out = rc;
      return 0;
    }
    struct nv_gsp_rpc_hdr *c = (struct nv_gsp_rpc_hdr *)msgq_entry()->data;
    uint32_t clen = c->length;
    if (clen <= GSP_RPC_HDR_SIZE || clen > GSP_MAX_SINGLE_RPC_SIZE) {
      rpc_free(buf);
      *err_out = -EIO;
      return 0;
    }

    uint32_t payload_got = clen - GSP_RPC_HDR_SIZE;
    if (got + payload_got > alloc_sz) {
      uint32_t new_sz = alloc_sz * GSP_BUF_GROWTH_FACTOR;
      if (new_sz < got + payload_got)
        new_sz = got + payload_got;
      uint8_t *nbuf = (uint8_t *)rpc_alloc(new_sz);
      if (!nbuf) {
        rpc_free(buf);
        *err_out = -ENOMEM;
        return 0;
      }
      memcpy(nbuf, buf, got);
      rpc_free(buf);
      buf = nbuf;
      alloc_sz = new_sz;
    }

    rc = msgq_recv_one(buf + got, clen, 1, timeout_ms);
    if (rc < 0) {
      rpc_free(buf);
      *err_out = rc;
      return 0;
    }
    got += payload_got;
    remain = (remain > payload_got) ? (remain - payload_got) : 0U;
  }
  ((struct nv_gsp_rpc_hdr *)buf)->length = got;

  *err_out = 0;
  return (struct nv_gsp_rpc_hdr *)buf;
}

static uint32_t seq_payload_dwords(uint32_t op) {
  switch (op) {
  case GSP_SEQ_OP_REG_WRITE:
    return GSP_SEQ_DWORDS_REG_WRITE;
  case GSP_SEQ_OP_REG_MODIFY:
    return GSP_SEQ_DWORDS_REG_MODIFY;
  case GSP_SEQ_OP_REG_POLL:
    return GSP_SEQ_DWORDS_REG_POLL;
  case GSP_SEQ_OP_DELAY_US:
    return GSP_SEQ_DWORDS_DELAY_US;
  case GSP_SEQ_OP_REG_STORE:
    return GSP_SEQ_DWORDS_REG_STORE;
  default:
    return 0;
  }
}

/*
 * Execute a GSP-emitted CPU sequencer program (`GSP_RUN_CPU_SEQUENCER`).
 * During GSP-RM boot/resume, GSP cannot reset or switch its own Falcon/RISC-V
 * core directly: it emits a bytecode buffer instructing the host CPU to write
 * BAR0 registers, reset/start/halt the GSP Falcon (`CORE_RESET`, `CORE_START`,
 * `CORE_WAIT_FOR_HALT`), and finally hand control back to GSP RISC-V via SEC2
 * (`CORE_RESUME` -> `nv_gsp_seq_core_resume()`).
 */
static int run_cpu_sequencer(const uint8_t *data, uint32_t len) {
  if (len < GSP_SEQ_HDR_BYTES)
    return -EINVAL;
  const uint32_t *seq = (const uint32_t *)data;
  uint32_t cmd_index = seq[GSP_SEQ_HDR_CMD_INDEX_DW];
  uint32_t *reg_save = (uint32_t *)&seq[GSP_SEQ_HDR_REGSAVE_DW];
  const uint32_t *cmds = &seq[GSP_SEQ_HDR_CMDS_DW];
  uint32_t ptr = 0;

  while (ptr < cmd_index) {
    uint32_t op = cmds[ptr++];
    uint32_t ndw = seq_payload_dwords(op);
    const uint32_t *arg = &cmds[ptr];
    ptr += ndw;

    switch (op) {
    case GSP_SEQ_OP_REG_WRITE:
      nv_wr32(arg[0], arg[1]);
      break;
    case GSP_SEQ_OP_REG_MODIFY:
      nv_mask32(arg[0], arg[1], arg[2]);
      break;
    case GSP_SEQ_OP_REG_POLL: {
      uint32_t addr = arg[0];
      uint32_t mask = arg[1];
      uint32_t val = arg[2];
      uint32_t usec = arg[3] ? arg[3] : GSP_SEQ_POLL_DEFAULT_US;
      (void)nv_rd32(addr);
      for (uint32_t t = 0; t < usec; t += GSP_SEQ_POLL_STEP_US) {
        if ((nv_rd32(addr) & mask) == val)
          break;
        nv_udelay(GSP_SEQ_POLL_STEP_US);
      }
      break;
    }
    case GSP_SEQ_OP_DELAY_US:
      nv_udelay(arg[0]);
      break;
    case GSP_SEQ_OP_REG_STORE:
      if (arg[1] < GSP_SEQ_HDR_REGSAVE_SLOTS)
        reg_save[arg[1]] = nv_rd32(arg[0]);
      break;
    case GSP_SEQ_OP_CORE_RESET:
      /* Reset GSP Falcon and allow physical DMA without a context ID. */
      nv_falcon_reset_and_enable(NV_FLCN_GSP_BASE, 0);
      nv_mask32(NV_FLCN_GSP_BASE + NV_FLCN_FBIF_CTL,
                NV_FLCN_FBIF_CTL_ALLOW_PHYS_NO_CTX,
                NV_FLCN_FBIF_CTL_ALLOW_PHYS_NO_CTX);
      nv_wr32(NV_FLCN_GSP_BASE + NV_FLCN_DMACTL, 0);
      break;
    case GSP_SEQ_OP_CORE_START:
      /* Use CPUCTL_ALIAS when alias mode is enabled (NS/HS secure boot). */
      if (nv_rd32(NV_FLCN_GSP_BASE + NV_FLCN_CPUCTL) & NV_FLCN_CPUCTL_ALIAS_EN)
        nv_wr32(NV_FLCN_GSP_BASE + NV_FLCN_CPUCTL_ALIAS, NV_FLCN_CPUCTL_STARTCPU);
      else
        nv_wr32(NV_FLCN_GSP_BASE + NV_FLCN_CPUCTL, NV_FLCN_CPUCTL_STARTCPU);
      break;
    case GSP_SEQ_OP_CORE_WAIT_FOR_HALT:
      for (int i = 0; i < GSP_SEQ_HALT_POLL_ITERS; i++) {
        if (nv_rd32(NV_FLCN_GSP_BASE + NV_FLCN_CPUCTL) & NV_FLCN_CPUCTL_HALTED)
          break;
        nv_udelay(GSP_SEQ_POLL_STEP_US);
      }
      break;
    case GSP_SEQ_OP_CORE_RESUME: {
      /* Hand GSP back to RISC-V mode and restart SEC2 to resume GSP-RM. */
      int rc = nv_gsp_seq_core_resume();
      if (rc < 0)
        return rc;
      break;
    }
    default:
      uart_puts("[NV] FAIL: unknown GSP sequencer opcode ");
      print_int((int)op);
      uart_puts("\n");
      return -EINVAL;
    }
  }
  return 0;
}

/*
 * Bounded hex dword dump of an async GSP event payload using memcpy so Clang
 * -O2 strict-aliasing optimization never miscompiles byte-buffer loads.
 */
static void gsp_dump_payload_dwords(const char *tag, const uint8_t *data,
                                    uint32_t len, uint32_t max_dwords) {
  uint32_t ndw = len / (uint32_t)sizeof(uint32_t);
  if (ndw == 0U)
    return;
  if (ndw > max_dwords)
    ndw = max_dwords;
  uart_puts("[NV] ");
  uart_puts(tag);
  uart_puts(" dw[0..");
  print_int((int)(ndw - 1U));
  uart_puts("]:");
  for (uint32_t i = 0; i < ndw; i++) {
    uint32_t dw = 0;
    memcpy(&dw, data + i * (uint32_t)sizeof(uint32_t), sizeof(dw));
    uart_puts(" ");
    uart_print_hex(dw);
  }
  uart_puts("\n");
}

/*
 * Scan an async GSP payload (such as RC_TRIGGERED or POST_NOCAT_RECORD) for
 * embedded printable ASCII diagnostic runs (>= GSP_ASCII_MIN_RUN chars) and
 * log them within a strict character budget so serial output stays bounded.
 */
static void gsp_dump_payload_ascii(const char *tag, const uint8_t *data,
                                   uint32_t len, uint32_t max_chars) {
  uint32_t printed = 0;
  uint32_t i = 0;
  while (i < len && printed < max_chars) {
    while (i < len &&
           (data[i] < GSP_ASCII_PRINT_LO || data[i] > GSP_ASCII_PRINT_HI))
      i++;
    uint32_t start = i;
    while (i < len &&
           data[i] >= GSP_ASCII_PRINT_LO && data[i] <= GSP_ASCII_PRINT_HI)
      i++;
    uint32_t run = i - start;
    if (run < GSP_ASCII_MIN_RUN)
      continue;
    if (printed == 0U) {
      uart_puts("[NV] ");
      uart_puts(tag);
      uart_puts(" str: ");
    } else {
      uart_puts(" | ");
    }
    uint32_t avail = max_chars - printed;
    if (run > avail)
      run = avail;
    char buf[65];
    uint32_t off = 0;
    while (off < run) {
      uint32_t chunk = run - off;
      if (chunk > 64U)
        chunk = 64U;
      memcpy(buf, data + start + off, chunk);
      buf[chunk] = '\0';
      uart_puts(buf);
      off += chunk;
    }
    printed += run;
  }
  if (printed > 0U)
    uart_puts("\n");
}

/*
 * Parse OpenRM 570.144 `rcJournalBuffer[]` trailing `rpc_rc_triggered_v17_02`.
 * Walks contiguous NVCD records (`RmRcDiagReport`, 3272 bytes each) directly
 * from `buf` via memcpy without allocating a 3 KiB record on the kernel stack,
 * dumping bounded hardware register snapshots `(offset, tag, value)`.
 */
static void gsp_dump_rc_journal(const uint8_t *buf, uint32_t len) {
  if (!buf || len < (uint32_t)sizeof(struct gsp_rc_journal_common))
    return;
  uint32_t pos = 0;
  uint32_t total_recs = 0;
  uint32_t logged_recs = 0;
  while (pos + (uint32_t)sizeof(struct gsp_nvcd_hdr) <= len) {
    struct gsp_nvcd_hdr nh;
    memcpy(&nh, buf + pos, sizeof(nh));
    if (nh.record_size < (uint32_t)sizeof(struct gsp_rc_journal_common) ||
        pos + (uint32_t)nh.record_size > len)
      break;
    total_recs++;
    if (nh.record_group == GSP_NVCD_GROUP_RM &&
        nh.record_type == GSP_RMCD_TYPE_RCDIAG &&
        nh.record_size >= GSP_RCDIAG_REPORT_BYTES) {
      uint32_t diag_off =
          pos + (uint32_t)__builtin_offsetof(struct gsp_rc_diag_report, diag);
      struct gsp_rc_diag_hdr dh;
      memcpy(&dh, buf + diag_off, sizeof(dh));
      uint32_t cnt = dh.count;
      if (cnt > GSP_RCDIAG_MAX_ENTRIES)
        cnt = GSP_RCDIAG_MAX_ENTRIES;
      if ((cnt > 0U || dh.type != 0U || dh.flags != 0U) &&
          logged_recs < GSP_RCDIAG_LOG_MAX_RECS) {
        logged_recs++;
        uart_puts("[NV] RC diag#");
        print_int((int)total_recs);
        uart_puts(" idx=");
        print_int((int)dh.idx);
        uart_puts(" type=");
        print_int((int)dh.type);
        uart_puts(" fl=");
        uart_print_hex(dh.flags);
        uart_puts(" cnt=");
        print_int((int)cnt);
        uart_puts(" pid=");
        print_int((int)dh.process_id);
        uint32_t data_off = diag_off + (uint32_t)sizeof(struct gsp_rc_diag_hdr);
        uint32_t printed = 0;
        uint32_t skipped_zero = 0;
        int filter_zero = (cnt > GSP_RCDIAG_LOG_MAX_FIELDS) ? 1 : 0;
        for (uint32_t k = 0; k < cnt && printed < GSP_RCDIAG_LOG_MAX_FIELDS; k++) {
          struct gsp_rc_diag_entry ent;
          memcpy(&ent, buf + data_off + k * (uint32_t)sizeof(ent), sizeof(ent));
          if (ent.offset == 0U && ent.value == 0U && ent.tag == 0U)
            continue;
          if (filter_zero && ent.value == 0U) {
            skipped_zero++;
            continue;
          }
          uart_puts(" [");
          uart_print_hex(ent.offset);
          if (ent.tag != 0U) {
            uart_puts(" t=");
            uart_print_hex(ent.tag);
          }
          uart_puts("]=");
          uart_print_hex(ent.value);
          printed++;
        }
        if (skipped_zero > 0U) {
          uart_puts(" (z=");
          print_int((int)skipped_zero);
          uart_puts(")");
        }
        uart_puts("\n");
      }
    } else if (logged_recs < GSP_RCDIAG_LOG_MAX_RECS) {
      logged_recs++;
      uart_puts("[NV] RC jrec#");
      print_int((int)total_recs);
      uart_puts(" grp=");
      print_int((int)nh.record_group);
      uart_puts(" type=");
      print_int((int)nh.record_type);
      uart_puts(" sz=");
      print_int((int)nh.record_size);
      uart_puts("\n");
    }
    pos += (uint32_t)nh.record_size;
  }
  if (total_recs > 0U && logged_recs == 0U) {
    uart_puts("[NV] RC journal: ");
    print_int((int)total_recs);
    uart_puts(" recs (0 populated)\n");
  }
}

/*
 * Dispatch an unsolicited GSP->CPU event popped from `msgq` while waiting for
 * a synchronous RPC reply or during explicit event draining. Fault, RC, Xid,
 * and NOCAT diagnostics are decoded with bounded serial output, while routine
 * telemetry events (RUSD/POST_EVENT/PERF) are drained silently so `msgq`
 * never stalls or overflows.
 */
static void handle_async_event(struct nv_gsp_rpc_hdr *rpc) {
  uint32_t payload_len =
      (rpc->length > GSP_RPC_HDR_SIZE) ? (rpc->length - GSP_RPC_HDR_SIZE) : 0;

  switch (rpc->function) {
  case NV_VGPU_MSG_EVENT_GSP_INIT_DONE:
    g_init_done = 1;
    break;
  case NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER:
    (void)run_cpu_sequencer(rpc->data, payload_len);
    break;
  case NV_VGPU_MSG_EVENT_OS_ERROR_LOG: {
    if (payload_len >= (uint32_t)sizeof(uint32_t)) {
      uint32_t xid = 0;
      memcpy(&xid, rpc->data, sizeof(xid));
      char sbuf[GSP_OS_ERROR_LOG_MAX_STR + 1U];
      uint32_t slen = 0;
      if (payload_len > GSP_OS_ERROR_LOG_STR_OFF) {
        slen = payload_len - GSP_OS_ERROR_LOG_STR_OFF;
        if (slen > GSP_OS_ERROR_LOG_MAX_STR)
          slen = GSP_OS_ERROR_LOG_MAX_STR;
        memcpy(sbuf, rpc->data + GSP_OS_ERROR_LOG_STR_OFF, slen);
      }
      sbuf[slen] = '\0';
      for (uint32_t k = 0; k < slen; k++) {
        if (sbuf[k] == '\0') {
          slen = k;
          break;
        }
      }
      while (slen > 0U &&
             (sbuf[slen - 1U] == '\n' || sbuf[slen - 1U] == '\r'))
        sbuf[--slen] = '\0';
      uart_puts("[NV] GSP Xid=");
      print_int((int)xid);
      if (slen > 0U) {
        uart_puts(" ");
        uart_puts(sbuf);
      }
      uart_puts("\n");
    }
    break;
  }
  case NV_VGPU_MSG_EVENT_MMU_FAULT_QUEUED: {
    static int fault_cnt;
    fault_cnt++;
    if (fault_cnt <= GSP_FAULT_LOG_LIMIT) {
      uart_puts("[NV] GSP MMU_FAULT_QUEUED #");
      print_int(fault_cnt);
      uart_puts(" plen=");
      print_int((int)payload_len);
      uart_puts("\n");
      if (payload_len >= (uint32_t)sizeof(uint32_t))
        gsp_dump_payload_dwords("MMU_FAULT", rpc->data, payload_len,
                                GSP_FAULT_DUMP_DWORDS);
      nv_chan_diag_lookup_fault(0ULL, 0ULL);
    }
    __atomic_store_n(&g_rc_fault_pending, 1U, __ATOMIC_RELEASE);
    break;
  }
  case NV_VGPU_MSG_EVENT_RC_TRIGGERED: {
    static int rc_cnt;
    rc_cnt++;
    uint32_t rc_chid = 0;
    uint64_t rc_fault_va = 0;
    if (rc_cnt <= GSP_RC_LOG_LIMIT) {
      uart_puts("[NV] GSP RC_TRIGGERED #");
      print_int(rc_cnt);
      uart_puts(" plen=");
      print_int((int)payload_len);
      if (payload_len >= (uint32_t)sizeof(struct gsp_rc_triggered_hdr)) {
        struct gsp_rc_triggered_hdr hdr;
        memcpy(&hdr, rpc->data, sizeof(hdr));
        rc_chid = hdr.chid;
        rc_fault_va = ((uint64_t)hdr.mmu_fault_addr_hi << GSP_CSUM_FOLD_SHIFT) |
                      (uint64_t)hdr.mmu_fault_addr_lo;
        uart_puts(" eng=");
        uart_print_hex(hdr.engine_type);
        uart_puts(" chid=");
        print_int((int)hdr.chid);
        uart_puts(" lvl=");
        print_int((int)hdr.except_level);
        uart_puts(" xid=");
        print_int((int)hdr.except_type);
        uart_puts(" scope=");
        print_int((int)hdr.scope);
        uart_puts(" part=");
        print_int((int)hdr.partition_attr_id);
        uart_puts(" fva=");
        uart_print_hex(rc_fault_va);
        uart_puts(" ftype=");
        print_int((int)hdr.mmu_fault_type);
        uart_puts(" jsz=");
        print_int((int)hdr.journal_buf_size);
        uart_puts("\n");
        gsp_dump_payload_dwords("RC", rpc->data, payload_len, GSP_RC_DUMP_DWORDS);
        uint32_t avail = payload_len - (uint32_t)sizeof(hdr);
        uint32_t jsz = (hdr.journal_buf_size < avail) ? hdr.journal_buf_size : avail;
        if (jsz > 0U)
          gsp_dump_rc_journal(rpc->data + sizeof(hdr), jsz);
      } else {
        uart_puts("\n");
        gsp_dump_payload_dwords("RC", rpc->data, payload_len, GSP_RC_DUMP_DWORDS);
      }
      gsp_dump_payload_ascii("RC", rpc->data, payload_len, GSP_RC_ASCII_MAX);
      nv_chan_diag_lookup_fault(0ULL, rc_fault_va);
    } else if (payload_len >= (uint32_t)sizeof(struct gsp_rc_triggered_hdr)) {
      struct gsp_rc_triggered_hdr hdr;
      memcpy(&hdr, rpc->data, sizeof(hdr));
      rc_chid = hdr.chid;
    }
    /* Defer NV906F_CTRL_CMD_GET_MMU_FAULT_INFO until outside g_rpc_lock. */
    __atomic_store_n(&g_rc_fault_chid, rc_chid, __ATOMIC_RELEASE);
    __atomic_store_n(&g_rc_fault_pending, 1U, __ATOMIC_RELEASE);
    break;
  }
  case NV_VGPU_MSG_EVENT_GSP_POST_NOCAT_RECORD: {
    static int nocat_cnt;
    nocat_cnt++;
    if (nocat_cnt <= GSP_NOCAT_LOG_LIMIT) {
      uart_puts("[NV] GSP NOCAT #");
      print_int(nocat_cnt);
      uart_puts(" plen=");
      print_int((int)payload_len);
      uart_puts("\n");
      gsp_dump_payload_dwords("NOCAT", rpc->data, payload_len,
                              GSP_NOCAT_DUMP_DWORDS);
      gsp_dump_payload_ascii("NOCAT", rpc->data, payload_len,
                             GSP_NOCAT_ASCII_MAX);
    }
    break;
  }
  case NV_VGPU_MSG_EVENT_UCODE_LIBOS_PRINT:
    uart_puts("[NV] GSP LIBOS_PRINT len=");
    print_int((int)payload_len);
    uart_puts("\n");
    break;
  case NV_VGPU_MSG_EVENT_POST_EVENT:
  case NV_VGPU_MSG_EVENT_PERF_BRIDGELESS_INFO_UPDATE:
  case NV_VGPU_MSG_EVENT_GSP_SEND_USER_SHARED_DATA:
  case NV_VGPU_MSG_EVENT_GSP_LOCKDOWN_NOTICE:
    break;
  default: {
    static int unk_cnt;
    if (unk_cnt < GSP_UNKNOWN_EVT_LOG_LIMIT) {
      unk_cnt++;
      uart_puts("[NV] GSP async event fn=");
      print_int((int)rpc->function);
      uart_puts(" len=");
      print_int((int)rpc->length);
      uart_puts("\n");
    }
    break;
  }
  }
}

static void dump_rpc_error_and_drain(struct nv_gsp_rpc_hdr *rpc) {
  uint32_t plen =
      (rpc->length > GSP_RPC_HDR_SIZE) ? (rpc->length - GSP_RPC_HDR_SIZE) : 0;
  uart_puts("[NV] GSP RPC error fn=");
  print_int((int)rpc->function);
  uart_puts(" res=0x");
  uart_print_hex(rpc->rpc_result);
  uart_puts(" len=");
  print_int((int)rpc->length);
  uart_puts(" seq=");
  print_int((int)rpc->sequence);
  uart_puts(" resp=0x");
  uart_print_hex(rpc->rpc_result_private);
  uart_puts("\n");
  if (plen) {
    uint32_t d =
        (plen > GSP_ERR_DUMP_MAX_BYTES) ? GSP_ERR_DUMP_MAX_BYTES : plen;
    uart_puts("[NV] GSP RPC payload:");
    for (uint32_t i = 0; i < d; i++) {
      static const char hex[] = "0123456789abcdef";
      char b[4] = {
          ' ',
          hex[rpc->data[i] >> GSP_HEX_NIBBLE_SHIFT],
          hex[rpc->data[i] & GSP_HEX_NIBBLE_MASK],
          '\0',
      };
      uart_puts(b);
    }
    uart_puts("\n");
  }
}

/*
 * Pump `msgq` until a message matching `fn` arrives (or until empty when
 * `fn == 0`), servicing any intervening async events (such as `GSP_INIT_DONE`,
 * `GSP_RUN_CPU_SEQUENCER`, `OS_ERROR_LOG`, or `POST_NOCAT`) along the way.
 */
static struct nv_gsp_rpc_hdr *msg_recv_match(uint32_t fn,
                                             uint32_t min_expected_len,
                                             uint32_t timeout_ms,
                                             int *err_out) {
  for (;;) {
    int err = 0;
    struct nv_gsp_rpc_hdr *rpc =
        msgq_recv_full(fn, min_expected_len, timeout_ms, &err);
    if (!rpc) {
      *err_out = err ? err : -EIO;
      return 0;
    }

    if (rpc->rpc_result) {
      dump_rpc_error_and_drain(rpc);
      int rc = rm_status_to_errno(rpc->rpc_result);
      rpc_free(rpc);
      /* Drain any queued log/error events still sitting in msgq. */
      while (g_msgq_rptr && g_msgq_wptr && *g_msgq_rptr != *g_msgq_wptr) {
        int derr = 0;
        struct nv_gsp_rpc_hdr *er =
            msgq_recv_full(0U, 0, GSP_DRAIN_TIMEOUT_MS, &derr);
        if (!er)
          break;
        if (er->rpc_result) {
          dump_rpc_error_and_drain(er);
        } else {
          uart_puts("[NV] GSP drained msg fn=");
          print_int((int)er->function);
          uart_puts(" len=");
          print_int((int)er->length);
          uart_puts("\n");
          handle_async_event(er);
        }
        rpc_free(er);
      }
      *err_out = rc;
      return 0;
    }

    if (fn && rpc->function == fn) {
      if (fn == NV_VGPU_MSG_EVENT_GSP_INIT_DONE)
        g_init_done = 1;
      if (min_expected_len && rpc->length < min_expected_len) {
        uart_puts("[NV] FAIL: short RPC reply fn=");
        print_int((int)fn);
        uart_puts(" len=");
        print_int((int)rpc->length);
        uart_puts("\n");
        rpc_free(rpc);
        *err_out = -EIO;
        return 0;
      }
      *err_out = 0;
      return rpc;
    }

    handle_async_event(rpc);
    rpc_free(rpc);

    if (!fn && *g_msgq_rptr == *g_msgq_wptr) {
      *err_out = 0;
      return 0;
    }
  }
}

/*
 * Finalize a staged cmdq message (header + 32-bit folded XOR checksum), copy
 * it across available `cmdq` ring pages (handling wrap-around), clflush the
 * payload and `writePtr`, and ring the GSP doorbell (`NV_FLCN_QUEUE_HEAD0`).
 */
static int cmdq_push_raw(struct nv_gsp_msg_hdr *msg) {
  uint32_t gsp_rpc_len = msg->checksum;
  uint32_t aligned_len =
      (GSP_MSG_HDR_SIZE + gsp_rpc_len + GSP_PAGE_MASK) & ~GSP_PAGE_MASK;

  msg->pad = 0;
  msg->checksum = 0;
  msg->sequence = g_cmdq_seq++;
  msg->elem_count = aligned_len / GSP_PAGE_SIZE;
  __asm__ volatile("" ::: "memory");

  /*
   * Compute the 64-bit XOR folded to 32-bit checksum over the page-padded
   * message using `memcpy` rather than a `const uint64_t *` cast. Because
   * `nv_gsp_rpc_get()` stashes `aligned_rpc` in `msg->checksum` and we overwrite
   * `msg->checksum` below, a strict-aliasing-violating pointer load lets Clang
   * -O2 dead-store-eliminate `msg->checksum = 0`, poisoning the checksum with
   * the stale length value.
   */
  const uint8_t *raw = (const uint8_t *)msg;
  uint64_t csum = 0;
  for (uint32_t c_off = 0; c_off < aligned_len; c_off += GSP_CSUM_STRIDE) {
    uint64_t qw = 0;
    memcpy(&qw, raw + c_off, GSP_CSUM_STRIDE);
    csum ^= qw;
  }
  msg->checksum = (uint32_t)(csum >> GSP_CSUM_FOLD_SHIFT) ^
                  (uint32_t)(csum & GSP_CSUM_LO_MASK);

  uint32_t wptr = *g_cmdq_wptr;
  uint32_t off = 0;
  uint32_t rem = aligned_len;

  while (rem) {
    uint32_t free_pages = 0;
    for (int t = 0; t < GSP_CMDQ_SPACE_POLL_ITERS; t++) {
      uint32_t rptr = *g_cmdq_rptr;
      free_pages = rptr + g_q_cnt - wptr - 1U;
      if (free_pages >= g_q_cnt)
        free_pages -= g_q_cnt;
      if (free_pages >= 1U)
        break;
      nv_udelay(GSP_CMDQ_SPACE_POLL_US);
    }
    if (!free_pages) {
      rpc_free(msg);
      return -ETIMEDOUT;
    }

    uint8_t *cqe = g_cmdq_base + GSP_PAGE_SIZE + wptr * GSP_PAGE_SIZE;
    uint32_t step = g_q_cnt - wptr;
    if (free_pages < step)
      step = free_pages;
    uint32_t chunk = step * GSP_PAGE_SIZE;
    if (rem < chunk)
      chunk = rem;

    memcpy(cqe, (const uint8_t *)msg + off, chunk);
    nv_clflush_range(cqe, chunk);
    wptr = (wptr + (chunk / GSP_PAGE_SIZE)) % g_q_cnt;
    off += chunk;
    rem -= chunk;
  }

  __asm__ volatile("mfence" ::: "memory");
  *g_cmdq_wptr = wptr;
  nv_clflush_range((const void *)g_cmdq_wptr, NV_CPU_CACHELINE_SIZE);

  /* Ring GSP's cmdq doorbell so RISC-V firmware wakes and consumes the ring. */
  nv_wr32(NV_FLCN_GSP_BASE + NV_FLCN_QUEUE_HEAD0, GSP_CMDQ_DOORBELL_VAL);
  rpc_free(msg);
  return 0;
}

void *nv_gsp_rpc_get(uint32_t fn, uint32_t payload_len) {
  uint32_t aligned_rpc =
      (GSP_RPC_HDR_SIZE + payload_len + GSP_RPC_ALIGN_MASK) &
      ~GSP_RPC_ALIGN_MASK;
  uint32_t total = GSP_MSG_HDR_SIZE + aligned_rpc;
  if (total < GSP_MSG_MIN_SIZE)
    total = GSP_MSG_MIN_SIZE;

  struct nv_gsp_msg_hdr *msg = (struct nv_gsp_msg_hdr *)rpc_alloc(total);
  if (!msg)
    return 0;

  /* Stash the 8-byte aligned RPC length in `checksum` until `cmdq_push_raw`. */
  msg->checksum = aligned_rpc;
  struct nv_gsp_rpc_hdr *rpc = (struct nv_gsp_rpc_hdr *)msg->data;
  rpc->header_version = GSP_RPC_HEADER_VERSION;
  rpc->signature = GSP_RPC_SIGNATURE;
  rpc->function = fn;
  rpc->rpc_result = GSP_RPC_RESULT_UNSET;
  rpc->rpc_result_private = GSP_RPC_RESULT_UNSET;
  rpc->length = GSP_RPC_HDR_SIZE + payload_len;
  return rpc->data;
}

void nv_gsp_rpc_done(void *payload) {
  if (!payload)
    return;
  uint8_t *rpc = (uint8_t *)payload - GSP_RPC_HDR_SIZE;
  rpc_free(rpc);
}

/*
 * Transmit an RPC staged by `nv_gsp_rpc_get()`, automatically fragmenting
 * payloads exceeding `GSP_MAX_SINGLE_PAYLOAD_SIZE` into a lead element plus
 * `CONTINUATION_RECORD` elements, and optionally await the matching reply.
 */
void *nv_gsp_rpc_push_reply(void *payload, int wait_reply, uint32_t expected_len,
                            uint32_t *actual_len, int *err_out) {
  struct nv_gsp_rpc_hdr *rpc =
      (struct nv_gsp_rpc_hdr *)((uint8_t *)payload - GSP_RPC_HDR_SIZE);
  struct nv_gsp_msg_hdr *msg =
      (struct nv_gsp_msg_hdr *)((uint8_t *)rpc - GSP_MSG_HDR_SIZE);

  uint32_t fn = rpc->function;
  uint32_t payload_size = rpc->length - GSP_RPC_HDR_SIZE;

  int local_err = 0;
  if (!err_out)
    err_out = &local_err;

  ylock_acquire(&g_rpc_lock);

  int rc = 0;
  if (payload_size > GSP_MAX_SINGLE_PAYLOAD_SIZE) {
    uint32_t rem = payload_size;
    const uint8_t *src = (const uint8_t *)payload;

    void *first = nv_gsp_rpc_get(fn, GSP_MAX_SINGLE_PAYLOAD_SIZE);
    if (!first) {
      rpc_free(msg);
      ylock_release(&g_rpc_lock);
      *err_out = -ENOMEM;
      return 0;
    }
    struct nv_gsp_rpc_hdr *frpc =
        (struct nv_gsp_rpc_hdr *)(void *)((uint8_t *)first - GSP_RPC_HDR_SIZE);
    struct nv_gsp_msg_hdr *fmsg =
        (struct nv_gsp_msg_hdr *)(void *)((uint8_t *)frpc - GSP_MSG_HDR_SIZE);
    frpc->sequence = g_rpc_seq++;
    memcpy(first, src, GSP_MAX_SINGLE_PAYLOAD_SIZE);
    src += GSP_MAX_SINGLE_PAYLOAD_SIZE;
    rem -= GSP_MAX_SINGLE_PAYLOAD_SIZE;
    rc = cmdq_push_raw(fmsg);

    while (rc == 0 && rem) {
      uint32_t chunk = (rem > GSP_MAX_SINGLE_PAYLOAD_SIZE)
                           ? GSP_MAX_SINGLE_PAYLOAD_SIZE
                           : rem;
      void *cont =
          nv_gsp_rpc_get(NV_VGPU_MSG_FUNCTION_CONTINUATION_RECORD, chunk);
      if (!cont) {
        rc = -ENOMEM;
        break;
      }
      struct nv_gsp_rpc_hdr *crpc =
          (struct nv_gsp_rpc_hdr *)(void *)((uint8_t *)cont - GSP_RPC_HDR_SIZE);
      struct nv_gsp_msg_hdr *cmsg =
          (struct nv_gsp_msg_hdr *)(void *)((uint8_t *)crpc - GSP_MSG_HDR_SIZE);
      crpc->sequence = g_rpc_seq++;
      memcpy(cont, src, chunk);
      src += chunk;
      rem -= chunk;
      rc = cmdq_push_raw(cmsg);
    }

    rpc_free(msg);
  } else {
    rpc->sequence =
        (wait_reply == GSP_RPC_PUSH_INIT_NOSEQ) ? 0 : g_rpc_seq++;
    rc = cmdq_push_raw(msg);
  }

  if (rc < 0) {
    ylock_release(&g_rpc_lock);
    *err_out = rc;
    return 0;
  }

  if (!wait_reply || wait_reply == GSP_RPC_PUSH_INIT_NOSEQ) {
    ylock_release(&g_rpc_lock);
    *err_out = 0;
    return 0;
  }

  uint32_t min_len = expected_len ? (GSP_RPC_HDR_SIZE + expected_len) : 0;
  struct nv_gsp_rpc_hdr *rep =
      msg_recv_match(fn, min_len, GSP_RPC_REPLY_TIMEOUT_MS, &rc);
  ylock_release(&g_rpc_lock);

  *err_out = rc;
  if (!rep)
    return 0;

  if (actual_len)
    *actual_len = rep->length - GSP_RPC_HDR_SIZE;
  return rep->data;
}

int nv_gsp_poll_msg(uint32_t fn, uint32_t timeout_ms) {
  ylock_acquire(&g_rpc_lock);
  int err = 0;
  struct nv_gsp_rpc_hdr *rep = msg_recv_match(fn, 0, timeout_ms, &err);
  if (rep)
    rpc_free(rep);
  ylock_release(&g_rpc_lock);
  return err;
}

int nv_gsp_has_pending_events(void) {
  if (!g_msgq_rptr || !g_msgq_wptr)
    return 0;
  return (*g_msgq_rptr != *g_msgq_wptr) ? 1 : 0;
}

void nv_gsp_drain_events(void) {
  if (!g_msgq_rptr || !g_msgq_wptr)
    return;
  ylock_acquire(&g_rpc_lock);
  for (int i = 0; i < GSP_DRAIN_MAX_EVENTS && *g_msgq_rptr != *g_msgq_wptr;
       i++) {
    int err = 0;
    struct nv_gsp_rpc_hdr *er = msgq_recv_full(0U, 0, GSP_DRAIN_TIMEOUT_MS, &err);
    if (!er)
      break;
    if (er->rpc_result)
      dump_rpc_error_and_drain(er);
    else
      handle_async_event(er);
    rpc_free(er);
  }
  ylock_release(&g_rpc_lock);
  if (__atomic_exchange_n(&g_rc_fault_pending, 0U, __ATOMIC_ACQ_REL) != 0U) {
    uint32_t chid = __atomic_load_n(&g_rc_fault_chid, __ATOMIC_ACQUIRE);
    nv_chan_query_mmu_fault_info(chid);
  }
}

void nv_gsp_rpc_dump_queues(void) {
  uart_puts("[NV] GSP DIAG: cmdq r/w=");
  print_int(g_cmdq_rptr ? (int)*g_cmdq_rptr : -1);
  uart_puts("/");
  print_int(g_cmdq_wptr ? (int)*g_cmdq_wptr : -1);
  uart_puts(" msgq r/w=");
  print_int(g_msgq_rptr ? (int)*g_msgq_rptr : -1);
  uart_puts("/");
  print_int(g_msgq_wptr ? (int)*g_msgq_wptr : -1);
  uart_puts(" mbox0=");
  uart_print_hex(nv_rd32(NV_FLCN_GSP_BASE + NV_FLCN_MAILBOX0));
  uart_puts(" mbox1=");
  uart_print_hex(nv_rd32(NV_FLCN_GSP_BASE + NV_FLCN_MAILBOX1));
  uart_puts(" riscv=");
  uart_print_hex(nv_rd32(NV_FLCN_GSP_BASE + NV_FLCN_RISCV_CPUCTL));
  uart_puts("\n");
}

/* ---- Public GSP-RM RPC wrappers exposed in nv_priv.h --------------------- */

static constexpr uint32_t NV_RPC_ALLOC_RESERVED_BYTES = 4U;

struct nv_rpc_alloc_params {
  uint32_t hClient;
  uint32_t hParent;
  uint32_t hObject;
  uint32_t hClass;
  uint32_t status;
  uint32_t paramsSize;
  uint32_t flags;
  uint8_t  reserved[NV_RPC_ALLOC_RESERVED_BYTES];
  uint8_t  params[];
};

struct nv_rpc_ctrl_params {
  uint32_t hClient;
  uint32_t hObject;
  uint32_t cmd;
  uint32_t status;
  uint32_t paramsSize;
  uint32_t flags;
  uint8_t  params[];
};

struct nv_rpc_free_params {
  uint32_t hRoot;
  uint32_t hObjectParent;
  uint32_t hObjectOld;
  uint32_t status;
};

struct nv_rpc_update_bar_pde {
  uint32_t barType;
  uint64_t entryValue;
  uint64_t entryLevelShift;
};

int nv_gsp_rm_alloc(uint32_t hClient, uint32_t hParent, uint32_t hObject,
                    uint32_t hClass, void *params, uint32_t params_len) {
  if (!g_nv_hw.gsp_ready && !g_init_done)
    return -ENODEV;

  struct nv_rpc_alloc_params *req = (struct nv_rpc_alloc_params *)nv_gsp_rpc_get(
      NV_VGPU_MSG_FUNCTION_GSP_RM_ALLOC,
      (uint32_t)sizeof(*req) + params_len);
  if (!req)
    return -ENOMEM;

  req->hClient = hClient;
  req->hParent = hParent;
  req->hObject = hObject;
  req->hClass = hClass;
  req->status = 0;
  req->paramsSize = params_len;
  req->flags = 0;
  if (params && params_len)
    memcpy(req->params, params, params_len);

  int err = 0;
  uint32_t actual = 0;
  uint32_t rm_status = 0;
  struct nv_rpc_alloc_params *rep = (struct nv_rpc_alloc_params *)
      nv_gsp_rpc_push_reply(req, 1, (uint32_t)sizeof(*rep), &actual, &err);
  if (rep) {
    rm_status = rep->status;
    if (rm_status)
      err = rm_status_to_errno(rm_status);
    else if (params && params_len &&
             actual >= sizeof(*rep) + params_len)
      memcpy(params, rep->params, params_len);
    nv_gsp_rpc_done(rep);
  }
  if (err != 0) {
    static int alloc_err_logs;
    if (alloc_err_logs < GSP_ALLOC_ERR_LOG_LIMIT) {
      alloc_err_logs++;
      uart_puts("[NV] GSP_RM_ALLOC FAIL class=");
      uart_print_hex(hClass);
      uart_puts(" obj=");
      uart_print_hex(hObject);
      uart_puts(" rm_status=");
      uart_print_hex(rm_status);
      uart_puts(" err=");
      print_int(err);
      uart_puts("\n");
      if (alloc_err_logs <= GSP_ALLOC_ERR_DUMP_LIMIT)
        nv_gsp_dump_logs();
    }
  }
  return err;
}

int nv_gsp_rm_ctrl(uint32_t hClient, uint32_t hObject, uint32_t cmd,
                   void *params, uint32_t params_len) {
  if (!g_nv_hw.gsp_ready && !g_init_done)
    return -ENODEV;

  struct nv_rpc_ctrl_params *req = (struct nv_rpc_ctrl_params *)nv_gsp_rpc_get(
      NV_VGPU_MSG_FUNCTION_GSP_RM_CONTROL,
      (uint32_t)sizeof(*req) + params_len);
  if (!req)
    return -ENOMEM;

  req->hClient = hClient;
  req->hObject = hObject;
  req->cmd = cmd;
  req->status = 0;
  req->paramsSize = params_len;
  req->flags = 0;
  if (params && params_len)
    memcpy(req->params, params, params_len);

  int err = 0;
  uint32_t actual = 0;
  uint32_t rm_status = 0;
  struct nv_rpc_ctrl_params *rep = (struct nv_rpc_ctrl_params *)
      nv_gsp_rpc_push_reply(req, 1, (uint32_t)sizeof(*rep) + params_len,
                            &actual, &err);
  if (rep) {
    rm_status = rep->status;
    if (rm_status)
      err = rm_status_to_errno(rm_status);
    else if (params && params_len && actual >= sizeof(*rep) + params_len)
      memcpy(params, rep->params, params_len);
    nv_gsp_rpc_done(rep);
  }
  if (err != 0) {
    static int ctrl_err_logs;
    if (ctrl_err_logs < GSP_CTRL_ERR_LOG_LIMIT) {
      ctrl_err_logs++;
      uart_puts("[NV] GSP_RM_CTRL FAIL cmd=");
      uart_print_hex(cmd);
      uart_puts(" obj=");
      uart_print_hex(hObject);
      uart_puts(" rm_status=");
      uart_print_hex(rm_status);
      uart_puts(" err=");
      print_int(err);
      uart_puts("\n");
    }
  }
  return err;
}

int nv_gsp_rm_free(uint32_t hClient, uint32_t hParent, uint32_t hObject) {
  if (!g_nv_hw.gsp_ready && !g_init_done)
    return -ENODEV;

  struct nv_rpc_free_params *req = (struct nv_rpc_free_params *)nv_gsp_rpc_get(
      NV_VGPU_MSG_FUNCTION_FREE, (uint32_t)sizeof(*req));
  if (!req)
    return -ENOMEM;

  req->hRoot = hClient;
  req->hObjectParent = hParent;
  req->hObjectOld = hObject;
  req->status = 0;

  int err = 0;
  struct nv_rpc_free_params *rep = (struct nv_rpc_free_params *)
      nv_gsp_rpc_push_reply(req, 1, (uint32_t)sizeof(*rep), 0, &err);
  if (rep) {
    if (rep->status)
      err = rm_status_to_errno(rep->status);
    nv_gsp_rpc_done(rep);
  }
  return err;
}

int nv_gsp_update_bar_pde(uint32_t bar_idx, uint64_t pde_phys, int is_pde3) {
  if (!g_nv_hw.gsp_ready && !g_init_done)
    return -ENODEV;

  uint64_t b2_pre[GSP_BAR2_DIAG_QWORDS] = {0, 0};
  uint64_t inst_pdb = 0;
  uint32_t b2blk_pre = 0;
  if (bar_idx == GSP_BAR_IDX_2) {
    b2blk_pre = nv_rd32(NV_VFN_BUS_BAR2_BLOCK);
    uint64_t inst_pa = (uint64_t)(b2blk_pre & NV_BUS_BAR_BLOCK_PTR_MASK)
                       << NV_BUS_BAR_BLOCK_PTR_SHIFT;
    if (inst_pa)
      nv_pramin_read(inst_pa + NV_INST_PDB_OFF, &inst_pdb,
                     (uint32_t)sizeof(inst_pdb));
    if (g_nv_hw.bar2_pde_base)
      nv_pramin_read(g_nv_hw.bar2_pde_base, b2_pre, (uint32_t)sizeof(b2_pre));
  }

  struct nv_rpc_update_bar_pde *req =
      (struct nv_rpc_update_bar_pde *)nv_gsp_rpc_get(
          NV_VGPU_MSG_FUNCTION_UPDATE_BAR_PDE, (uint32_t)sizeof(*req));
  if (!req)
    return -ENOMEM;

  req->barType = (bar_idx == GSP_BAR_IDX_1) ? GSP_BAR_TYPE_1 : GSP_BAR_TYPE_2;
  req->entryValue = pde_phys;
  req->entryLevelShift =
      (is_pde3 > 1) ? (uint64_t)is_pde3 : GSP_BAR_PDE_DEFAULT_SHIFT;

  int err = 0;
  void *rep = nv_gsp_rpc_push_reply(req, 1, 0, 0, &err);
  if (rep)
    nv_gsp_rpc_done(rep);

  if (bar_idx == GSP_BAR_IDX_2) {
    uint32_t b2blk_post = nv_rd32(NV_VFN_BUS_BAR2_BLOCK);
    uint64_t b2_post[GSP_BAR2_DIAG_QWORDS] = {0, 0};
    if (g_nv_hw.bar2_pde_base)
      nv_pramin_read(g_nv_hw.bar2_pde_base, b2_post, (uint32_t)sizeof(b2_post));
    uart_puts("[NV] UPDATE_BAR2_PDE rc=");
    print_int(err);
    uart_puts(" val=");
    uart_print_hex(pde_phys);
    uart_puts(" shift=");
    print_int((int)((is_pde3 > 1) ? (uint64_t)is_pde3
                                  : GSP_BAR_PDE_DEFAULT_SHIFT));
    uart_puts(" b2blk=");
    uart_print_hex(b2blk_pre);
    uart_puts("->");
    uart_print_hex(b2blk_post);
    uart_puts(" inst_pdb=");
    uart_print_hex(inst_pdb);
    uart_puts(" pde_base[0]=");
    uart_print_hex(b2_pre[0]);
    uart_puts("->");
    uart_print_hex(b2_post[0]);
    uart_puts("\n");
  }
  return err;
}

#endif /* __x86_64__ */
