#ifdef __x86_64__

#include "nv_priv.h"
#include "nv_internal.h"
#include "frame.h"
#include "kmem.h"
#include "lock.h"
#include "timer.h"
#include "process.h"

#define GSP_PAGE_SIZE 4096U
#define GSP_MSG_MAX_PAGES 16U
#define GSP_MSG_MAX_SIZE (GSP_PAGE_SIZE * GSP_MSG_MAX_PAGES)
#define GSP_MSG_MIN_SIZE 64U

#define NV_VGPU_MSG_FUNCTION_FREE                10U
#define NV_VGPU_MSG_FUNCTION_UPDATE_BAR_PDE      70U
#define NV_VGPU_MSG_FUNCTION_CONTINUATION_RECORD 71U
#define NV_VGPU_MSG_FUNCTION_GSP_RM_CONTROL      76U
#define NV_VGPU_MSG_FUNCTION_GSP_RM_ALLOC        103U

#define NV_VGPU_MSG_EVENT_GSP_INIT_DONE               0x1001U
#define NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER       0x1002U
#define NV_VGPU_MSG_EVENT_POST_EVENT                  0x1003U
#define NV_VGPU_MSG_EVENT_RC_TRIGGERED                0x1004U
#define NV_VGPU_MSG_EVENT_MMU_FAULT_QUEUED            0x1005U
#define NV_VGPU_MSG_EVENT_OS_ERROR_LOG                0x1006U
#define NV_VGPU_MSG_EVENT_UCODE_LIBOS_PRINT           0x100CU
#define NV_VGPU_MSG_EVENT_PERF_BRIDGELESS_INFO_UPDATE 0x100FU
#define NV_VGPU_MSG_EVENT_GSP_SEND_USER_SHARED_DATA   0x101BU

#define GSP_SEQ_OP_REG_WRITE          0U
#define GSP_SEQ_OP_REG_MODIFY         1U
#define GSP_SEQ_OP_REG_POLL           2U
#define GSP_SEQ_OP_DELAY_US           3U
#define GSP_SEQ_OP_REG_STORE          4U
#define GSP_SEQ_OP_CORE_RESET         5U
#define GSP_SEQ_OP_CORE_START         6U
#define GSP_SEQ_OP_CORE_WAIT_FOR_HALT 7U
#define GSP_SEQ_OP_CORE_RESUME        8U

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
  uint8_t auth_tag_buffer[16];
  uint8_t aad_buffer[16];
  uint32_t checksum;
  uint32_t sequence;
  uint32_t elem_count;
  uint32_t pad;
  uint8_t data[];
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
  uint8_t data[];
};

#define GSP_MSG_HDR_SIZE ((uint32_t)sizeof(struct nv_gsp_msg_hdr))
#define GSP_RPC_HDR_SIZE ((uint32_t)sizeof(struct nv_gsp_rpc_hdr))

struct nv_rpc_alloc_entry {
  void *ptr;
  uint64_t phys;
  uint32_t pages;
};

#define NV_RPC_ALLOC_SLOTS 32
static struct nv_rpc_alloc_entry g_alloc_slots[NV_RPC_ALLOC_SLOTS];
static spinlock_t g_alloc_lock;
static ylock_t g_rpc_lock;

static uint8_t *g_cmdq_base;
static uint8_t *g_msgq_base;
static volatile uint32_t *g_cmdq_wptr;
static volatile uint32_t *g_cmdq_rptr;
static volatile uint32_t *g_msgq_wptr;
static volatile uint32_t *g_msgq_rptr;
static uint32_t g_q_cnt;
static uint32_t g_cmdq_seq;
static uint32_t g_rpc_seq;

static volatile uint32_t g_gsp_irq_seq;
static volatile int32_t g_gsp_waiter_pid;
static volatile int32_t g_gsp_waiter_cpu = -1;
static volatile int g_init_done;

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
  case 0x00:
    return 0;
  case 0x55: /* NV_ERR_NOT_READY */
  case 0x66: /* NV_ERR_TIMEOUT_RETRY */
    return -16; /* -EBUSY */
  case 0x51: /* NV_ERR_NO_MEMORY */
    return -12; /* -ENOMEM */
  default:
    return -22; /* -EINVAL */
  }
}

void nv_gsp_irq_notify(void) {
  g_gsp_irq_seq++;
  int32_t pid = g_gsp_waiter_pid;
  if (pid > 0)
    process_wakeup(pid);

  int32_t wcpu = g_gsp_waiter_cpu;
  if (wcpu >= 0 && (uint32_t)wcpu != get_cpuid() && (uint32_t)wcpu < 64U) {
    volatile uint32_t *icr_hi = (volatile uint32_t *)phys_to_virt(0xFEE00310ULL);
    volatile uint32_t *icr_lo = (volatile uint32_t *)phys_to_virt(0xFEE00300ULL);
    uint64_t rf;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(rf)::"memory");
    for (int i = 0; i < 100000; i++) {
      if ((*icr_lo & (1U << 12)) == 0)
        break;
      __asm__ volatile("pause" ::: "memory");
    }
    *icr_hi = ((uint32_t)wcpu << 24);
    *icr_lo = 0x00000081U;
    for (int i = 0; i < 10000; i++) {
      if ((*icr_lo & (1U << 12)) == 0)
        break;
      __asm__ volatile("pause" ::: "memory");
    }
    if (rf & 0x200ULL)
      __asm__ volatile("sti" ::: "memory");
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

  cmd_tx->version = 0;
  cmd_tx->size = q_size;
  cmd_tx->entryOff = GSP_PAGE_SIZE;
  cmd_tx->msgSize = GSP_PAGE_SIZE;
  cmd_tx->msgCount = (q_size - GSP_PAGE_SIZE) / GSP_PAGE_SIZE;
  cmd_tx->writePtr = 0;
  cmd_tx->flags = 1;
  cmd_tx->rxHdrOff = (uint32_t)sizeof(struct nv_msgq_tx_hdr);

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
  uint32_t needed = (GSP_MSG_HDR_SIZE + gsp_rpc_len + GSP_PAGE_SIZE - 1U) /
                    GSP_PAGE_SIZE;
  if (!needed || needed >= g_q_cnt)
    return -22;

  /* Fast micro-poll first so sub-ms RPCs complete without sleep overhead. */
  for (int i = 0; i < 50; i++) {
    uint32_t used = msgq_used_pages();
    if (used >= needed)
      return (int)used;
    nv_udelay(10);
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
      g_gsp_waiter_cpu = -1;
      g_gsp_waiter_pid = 0;
      return (int)used;
    }

    if ((timer_get_ms() - start_ms) >= (uint64_t)timeout_ms) {
      g_gsp_waiter_cpu = -1;
      g_gsp_waiter_pid = 0;
      return -110;
    }

    safe_wfi();
    g_gsp_waiter_cpu = -1;
    g_gsp_waiter_pid = 0;
  }
}

static struct nv_gsp_msg_hdr *msgq_entry(void) {
  uint32_t rptr = *g_msgq_rptr;
  return (struct nv_gsp_msg_hdr *)(g_msgq_base + GSP_PAGE_SIZE +
                                   rptr * GSP_PAGE_SIZE);
}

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
      return -5;
    }
  }

  uint32_t rptr = *g_msgq_rptr;
  uint32_t total_pages =
      (GSP_MSG_HDR_SIZE + expected + GSP_PAGE_SIZE - 1U) / GSP_PAGE_SIZE;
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

static struct nv_gsp_rpc_hdr *msgq_recv_full(uint32_t min_expected_len,
                                             uint32_t timeout_ms,
                                             int *err_out) {
  const uint32_t max_single_rpc = GSP_MSG_MAX_SIZE - GSP_MSG_HDR_SIZE;
  int rc = msgq_wait_pages(GSP_RPC_HDR_SIZE, timeout_ms);
  if (rc < 0) {
    *err_out = rc;
    return 0;
  }

  struct nv_gsp_msg_hdr *mqe = msgq_entry();
  struct nv_gsp_rpc_hdr *peek = (struct nv_gsp_rpc_hdr *)mqe->data;
  uint32_t first_len = peek->length;
  if (first_len > max_single_rpc || first_len < GSP_RPC_HDR_SIZE) {
    *err_out = -5;
    return 0;
  }

  uint32_t alloc_sz =
      (first_len > min_expected_len) ? first_len : min_expected_len;
  uint8_t *buf = (uint8_t *)rpc_alloc(alloc_sz);
  if (!buf) {
    *err_out = -12;
    return 0;
  }

  rc = msgq_recv_one(buf, first_len, 0, timeout_ms);
  if (rc < 0) {
    rpc_free(buf);
    *err_out = rc;
    return 0;
  }

  uint32_t got = first_len;
  uint32_t remain =
      (min_expected_len > got) ? (min_expected_len - got) : 0U;

  while (remain || (first_len == max_single_rpc && msgq_used_pages() >= 1U)) {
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
    if (clen <= GSP_RPC_HDR_SIZE || clen > max_single_rpc) {
      rpc_free(buf);
      *err_out = -5;
      return 0;
    }

    uint32_t payload_got = clen - GSP_RPC_HDR_SIZE;
    if (got + payload_got > alloc_sz) {
      uint32_t new_sz = alloc_sz * 2U;
      if (new_sz < got + payload_got)
        new_sz = got + payload_got;
      uint8_t *nbuf = (uint8_t *)rpc_alloc(new_sz);
      if (!nbuf) {
        rpc_free(buf);
        *err_out = -12;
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
    return 2;
  case GSP_SEQ_OP_REG_MODIFY:
    return 3;
  case GSP_SEQ_OP_REG_POLL:
    return 5;
  case GSP_SEQ_OP_DELAY_US:
    return 1;
  case GSP_SEQ_OP_REG_STORE:
    return 2;
  default:
    return 0;
  }
}

static int run_cpu_sequencer(const uint8_t *data, uint32_t len) {
  if (len < 40U)
    return -22;
  const uint32_t *seq = (const uint32_t *)data;
  uint32_t cmd_index = seq[1];
  uint32_t *reg_save = (uint32_t *)&seq[2];
  const uint32_t *cmds = &seq[10];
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
      uint32_t usec = arg[3] ? arg[3] : 4000000U;
      (void)nv_rd32(addr);
      for (uint32_t t = 0; t < usec; t += 10U) {
        if ((nv_rd32(addr) & mask) == val)
          break;
        nv_udelay(10);
      }
      break;
    }
    case GSP_SEQ_OP_DELAY_US:
      nv_udelay(arg[0]);
      break;
    case GSP_SEQ_OP_REG_STORE:
      if (arg[1] < 8U)
        reg_save[arg[1]] = nv_rd32(arg[0]);
      break;
    case GSP_SEQ_OP_CORE_RESET:
      nv_falcon_reset_and_enable(NV_FLCN_GSP_BASE, 0);
      nv_mask32(NV_FLCN_GSP_BASE + 0x624U, 0x00000080U, 0x00000080U);
      nv_wr32(NV_FLCN_GSP_BASE + 0x10CU, 0);
      break;
    case GSP_SEQ_OP_CORE_START:
      if (nv_rd32(NV_FLCN_GSP_BASE + 0x100U) & 0x00000040U)
        nv_wr32(NV_FLCN_GSP_BASE + 0x130U, 0x00000002U);
      else
        nv_wr32(NV_FLCN_GSP_BASE + 0x100U, 0x00000002U);
      break;
    case GSP_SEQ_OP_CORE_WAIT_FOR_HALT:
      for (int i = 0; i < 200000; i++) {
        if (nv_rd32(NV_FLCN_GSP_BASE + 0x100U) & 0x00000010U)
          break;
        nv_udelay(10);
      }
      break;
    case GSP_SEQ_OP_CORE_RESUME: {
      int rc = nv_gsp_seq_core_resume();
      if (rc < 0)
        return rc;
      break;
    }
    default:
      uart_puts("[NV] FAIL: unknown GSP sequencer opcode ");
      print_int((int)op);
      uart_puts("\n");
      return -22;
    }
  }
  return 0;
}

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
    if (payload_len >= 12U) {
      uint32_t xid = *(const uint32_t *)rpc->data;
      const char *s = (const char *)(rpc->data + 12U);
      uart_puts("[NV] GSP Xid=");
      print_int((int)xid);
      uart_puts(" ");
      uart_puts(s);
      uart_puts("\n");
    }
    break;
  }
  case NV_VGPU_MSG_EVENT_MMU_FAULT_QUEUED:
    uart_puts("[NV] GSP MMU fault queued\n");
    break;
  case NV_VGPU_MSG_EVENT_UCODE_LIBOS_PRINT:
    uart_puts("[NV] GSP LIBOS_PRINT len=");
    print_int((int)payload_len);
    uart_puts("\n");
    break;
  default:
    break;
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
    uint32_t d = (plen > 64U) ? 64U : plen;
    uart_puts("[NV] GSP RPC payload:");
    for (uint32_t i = 0; i < d; i++) {
      static const char hex[] = "0123456789abcdef";
      char b[4] = {' ', hex[rpc->data[i] >> 4], hex[rpc->data[i] & 0xF], '\0'};
      uart_puts(b);
    }
    uart_puts("\n");
  }
}

static struct nv_gsp_rpc_hdr *msg_recv_match(uint32_t fn,
                                             uint32_t min_expected_len,
                                             uint32_t timeout_ms,
                                             int *err_out) {
  for (;;) {
    int err = 0;
    struct nv_gsp_rpc_hdr *rpc =
        msgq_recv_full(min_expected_len, timeout_ms, &err);
    if (!rpc) {
      *err_out = err ? err : -5;
      return 0;
    }

    if (rpc->rpc_result) {
      dump_rpc_error_and_drain(rpc);
      int rc = rm_status_to_errno(rpc->rpc_result);
      rpc_free(rpc);
      /* Drain any queued log/error events still sitting in msgq. */
      while (g_msgq_rptr && g_msgq_wptr && *g_msgq_rptr != *g_msgq_wptr) {
        int derr = 0;
        struct nv_gsp_rpc_hdr *er = msgq_recv_full(0, 50, &derr);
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
        *err_out = -5;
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

static int cmdq_push_raw(struct nv_gsp_msg_hdr *msg) {
  uint32_t gsp_rpc_len = msg->checksum;
  uint32_t aligned_len =
      (GSP_MSG_HDR_SIZE + gsp_rpc_len + GSP_PAGE_SIZE - 1U) &
      ~(GSP_PAGE_SIZE - 1U);

  msg->pad = 0;
  msg->checksum = 0;
  msg->sequence = g_cmdq_seq++;
  msg->elem_count = aligned_len / GSP_PAGE_SIZE;
  __asm__ volatile("" ::: "memory");

  const uint8_t *raw = (const uint8_t *)msg;
  uint64_t csum = 0;
  for (uint32_t c_off = 0; c_off < aligned_len; c_off += 8U) {
    uint64_t qw = 0;
    memcpy(&qw, raw + c_off, 8U);
    csum ^= qw;
  }
  msg->checksum = (uint32_t)(csum >> 32) ^ (uint32_t)(csum & 0xFFFFFFFFULL);

  uint32_t wptr = *g_cmdq_wptr;
  uint32_t off = 0;
  uint32_t rem = aligned_len;

  while (rem) {
    uint32_t free_pages = 0;
    for (int t = 0; t < 1000000; t++) {
      uint32_t rptr = *g_cmdq_rptr;
      free_pages = rptr + g_q_cnt - wptr - 1U;
      if (free_pages >= g_q_cnt)
        free_pages -= g_q_cnt;
      if (free_pages >= 1U)
        break;
      nv_udelay(2);
    }
    if (!free_pages) {
      rpc_free(msg);
      return -110;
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
  nv_clflush_range((const void *)g_cmdq_wptr, 64U);

  nv_wr32(NV_FLCN_GSP_BASE + 0x0C00U, 0x00000000U);
  rpc_free(msg);
  return 0;
}

void *nv_gsp_rpc_get(uint32_t fn, uint32_t payload_len) {
  uint32_t aligned_rpc = (GSP_RPC_HDR_SIZE + payload_len + 7U) & ~7U;
  uint32_t total = GSP_MSG_HDR_SIZE + aligned_rpc;
  if (total < GSP_MSG_MIN_SIZE)
    total = GSP_MSG_MIN_SIZE;

  struct nv_gsp_msg_hdr *msg = (struct nv_gsp_msg_hdr *)rpc_alloc(total);
  if (!msg)
    return 0;

  msg->checksum = aligned_rpc;
  struct nv_gsp_rpc_hdr *rpc = (struct nv_gsp_rpc_hdr *)msg->data;
  rpc->header_version = 0x03000000U;
  rpc->signature = ('C' << 24) | ('P' << 16) | ('R' << 8) | 'V';
  rpc->function = fn;
  rpc->rpc_result = 0xFFFFFFFFU;
  rpc->rpc_result_private = 0xFFFFFFFFU;
  rpc->length = GSP_RPC_HDR_SIZE + payload_len;
  return rpc->data;
}

void nv_gsp_rpc_done(void *payload) {
  if (!payload)
    return;
  uint8_t *rpc = (uint8_t *)payload - GSP_RPC_HDR_SIZE;
  rpc_free(rpc);
}

void *nv_gsp_rpc_push_reply(void *payload, int wait_reply, uint32_t expected_len,
                            uint32_t *actual_len, int *err_out) {
  struct nv_gsp_rpc_hdr *rpc =
      (struct nv_gsp_rpc_hdr *)((uint8_t *)payload - GSP_RPC_HDR_SIZE);
  struct nv_gsp_msg_hdr *msg =
      (struct nv_gsp_msg_hdr *)((uint8_t *)rpc - GSP_MSG_HDR_SIZE);

  const uint32_t max_rpc_size = GSP_MSG_MAX_SIZE - GSP_MSG_HDR_SIZE;
  const uint32_t max_payload = max_rpc_size - GSP_RPC_HDR_SIZE;
  uint32_t fn = rpc->function;
  uint32_t payload_size = rpc->length - GSP_RPC_HDR_SIZE;

  int local_err = 0;
  if (!err_out)
    err_out = &local_err;

  ylock_acquire(&g_rpc_lock);

  int rc = 0;
  if (payload_size > max_payload) {
    uint32_t rem = payload_size;
    const uint8_t *src = (const uint8_t *)payload;

    void *first = nv_gsp_rpc_get(fn, max_payload);
    if (!first) {
      rpc_free(msg);
      ylock_release(&g_rpc_lock);
      *err_out = -12;
      return 0;
    }
    struct nv_gsp_rpc_hdr *frpc =
        (struct nv_gsp_rpc_hdr *)(void *)((uint8_t *)first - GSP_RPC_HDR_SIZE);
    struct nv_gsp_msg_hdr *fmsg =
        (struct nv_gsp_msg_hdr *)(void *)((uint8_t *)frpc - GSP_MSG_HDR_SIZE);
    frpc->sequence = g_rpc_seq++;
    memcpy(first, src, max_payload);
    src += max_payload;
    rem -= max_payload;
    rc = cmdq_push_raw(fmsg);

    while (rc == 0 && rem) {
      uint32_t chunk = (rem > max_payload) ? max_payload : rem;
      void *cont =
          nv_gsp_rpc_get(NV_VGPU_MSG_FUNCTION_CONTINUATION_RECORD, chunk);
      if (!cont) {
        rc = -12;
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
    rpc->sequence = (wait_reply == 2) ? 0 : g_rpc_seq++;
    rc = cmdq_push_raw(msg);
  }

  if (rc < 0) {
    ylock_release(&g_rpc_lock);
    *err_out = rc;
    return 0;
  }

  if (!wait_reply || wait_reply == 2) {
    ylock_release(&g_rpc_lock);
    *err_out = 0;
    return 0;
  }

  uint32_t min_len = expected_len ? (GSP_RPC_HDR_SIZE + expected_len) : 0;
  struct nv_gsp_rpc_hdr *rep =
      msg_recv_match(fn, min_len, 10000, &rc);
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

void nv_gsp_drain_events(void) {
  if (!g_msgq_rptr || !g_msgq_wptr)
    return;
  ylock_acquire(&g_rpc_lock);
  for (int i = 0; i < 32 && *g_msgq_rptr != *g_msgq_wptr; i++) {
    int err = 0;
    struct nv_gsp_rpc_hdr *er = msgq_recv_full(0, 50, &err);
    if (!er)
      break;
    uart_puts("[NV] GSP async event fn=");
    print_int((int)er->function);
    uart_puts(" len=");
    print_int((int)er->length);
    uart_puts(" res=0x");
    uart_print_hex(er->rpc_result);
    uart_puts("\n");
    if (er->rpc_result)
      dump_rpc_error_and_drain(er);
    else
      handle_async_event(er);
    rpc_free(er);
  }
  ylock_release(&g_rpc_lock);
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
  uart_print_hex(nv_rd32(NV_FLCN_GSP_BASE + 0x040U));
  uart_puts(" mbox1=");
  uart_print_hex(nv_rd32(NV_FLCN_GSP_BASE + 0x044U));
  uart_puts(" riscv=");
  uart_print_hex(nv_rd32(NV_FLCN_GSP_BASE + 0x1388U));
  uart_puts("\n");
}

/* ---- Public GSP-RM RPC wrappers exposed in nv_priv.h ---- */

struct nv_rpc_alloc_params {
  uint32_t hClient;
  uint32_t hParent;
  uint32_t hObject;
  uint32_t hClass;
  uint32_t status;
  uint32_t paramsSize;
  uint32_t flags;
  uint8_t reserved[4];
  uint8_t params[];
};

struct nv_rpc_ctrl_params {
  uint32_t hClient;
  uint32_t hObject;
  uint32_t cmd;
  uint32_t status;
  uint32_t paramsSize;
  uint32_t flags;
  uint8_t params[];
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
    return -19;

  struct nv_rpc_alloc_params *req = (struct nv_rpc_alloc_params *)nv_gsp_rpc_get(
      NV_VGPU_MSG_FUNCTION_GSP_RM_ALLOC,
      (uint32_t)sizeof(*req) + params_len);
  if (!req)
    return -12;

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
    if (alloc_err_logs < 8) {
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
      if (alloc_err_logs <= 2)
        nv_gsp_dump_logs();
    }
  }
  return err;
}

int nv_gsp_rm_ctrl(uint32_t hClient, uint32_t hObject, uint32_t cmd,
                   void *params, uint32_t params_len) {
  if (!g_nv_hw.gsp_ready && !g_init_done)
    return -19;

  struct nv_rpc_ctrl_params *req = (struct nv_rpc_ctrl_params *)nv_gsp_rpc_get(
      NV_VGPU_MSG_FUNCTION_GSP_RM_CONTROL,
      (uint32_t)sizeof(*req) + params_len);
  if (!req)
    return -12;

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
    if (ctrl_err_logs < 16) {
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
    return -19;

  struct nv_rpc_free_params *req = (struct nv_rpc_free_params *)nv_gsp_rpc_get(
      NV_VGPU_MSG_FUNCTION_FREE, (uint32_t)sizeof(*req));
  if (!req)
    return -12;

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
    return -19;

  uint64_t b2_pre[2] = {0, 0};
  uint64_t inst_pdb = 0;
  uint32_t b2blk_pre = 0;
  if (bar_idx == 2U) {
    b2blk_pre = nv_rd32(0xB80F48U);
    uint64_t inst_pa = (uint64_t)(b2blk_pre & 0x0FFFFFFFU) << 12;
    if (inst_pa)
      nv_pramin_read(inst_pa + 0x200ULL, &inst_pdb, 8U);
    if (g_nv_hw.bar2_pde_base)
      nv_pramin_read(g_nv_hw.bar2_pde_base, b2_pre, sizeof(b2_pre));
  }

  struct nv_rpc_update_bar_pde *req =
      (struct nv_rpc_update_bar_pde *)nv_gsp_rpc_get(
          NV_VGPU_MSG_FUNCTION_UPDATE_BAR_PDE, (uint32_t)sizeof(*req));
  if (!req)
    return -12;

  req->barType = (bar_idx == 1U) ? 0U : 1U;
  req->entryValue = pde_phys;
  req->entryLevelShift = (is_pde3 > 1) ? (uint64_t)is_pde3 : 12ULL;

  int err = 0;
  void *rep = nv_gsp_rpc_push_reply(req, 1, 0, 0, &err);
  if (rep)
    nv_gsp_rpc_done(rep);

  if (bar_idx == 2U) {
    uint32_t b2blk_post = nv_rd32(0xB80F48U);
    uint64_t b2_post[2] = {0, 0};
    if (g_nv_hw.bar2_pde_base)
      nv_pramin_read(g_nv_hw.bar2_pde_base, b2_post, sizeof(b2_post));
    uart_puts("[NV] UPDATE_BAR2_PDE rc=");
    print_int(err);
    uart_puts(" val=");
    uart_print_hex(pde_phys);
    uart_puts(" shift=");
    print_int((int)((is_pde3 > 1) ? is_pde3 : 12));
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
