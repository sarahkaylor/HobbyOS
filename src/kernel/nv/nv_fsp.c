#ifdef __x86_64__

/*
 * nv_fsp.c - NVIDIA Hopper/Blackwell Foundation Security Processor (FSP)
 *            Chain-of-Trust (COT) authentication and GSP-FMC boot transport.
 *
 * Unlike Ada (which runs VBIOS FWSEC-FRTS on GSP Falcon and SEC2 booter_load),
 * Hopper/Blackwell GPUs boot their internal FSP root-of-trust from ROM upon
 * power-on. Once NV_THERM_I2CS_SCRATCH reports FSP_BOOT_COMPLETE (0xFF), the
 * host driver sends an MCTP/NVDM Chain-of-Trust packet (type 0x14, COT v2 on
 * Blackwell GB10x/GB20x, COT v1 on Hopper GH100) through FSP EMEM PIO and
 * QUEUE_HEAD/TAIL(0). FSP cryptographically validates the GSP-FMC image, sets
 * up FRTS/WPR2 in VRAM, and hands execution to GSP-FMC -> GSP-RM.
 */

#include "nv_priv.h"
#include "nv_internal.h"

/* Negative errno values returned by FSP transport and validation helpers. */
static constexpr int NV_ERR_IO       = -5;
static constexpr int NV_ERR_INVAL    = -22;
static constexpr int NV_ERR_TIMEDOUT = -110;

static constexpr uint32_t NV_FSP_DWORD_BYTES = 4U;
static constexpr uint32_t NV_FSP_DWORD_MASK  = NV_FSP_DWORD_BYTES - 1U;
static constexpr uint32_t NV_FSP_BAD_RD32    = 0xFFFFFFFFU;

/* FSP Falcon BAR0 base, EMEM PIO window, and channel-0 command/message queues. */
static constexpr uint32_t NV_PFSP_BASE        = 0x008F2000U;
static constexpr uint32_t NV_PFSP_EMEMC0      = NV_PFSP_BASE + 0x0AC0U;
static constexpr uint32_t NV_PFSP_EMEMD0      = NV_PFSP_BASE + 0x0AC4U;
static constexpr uint32_t NV_PFSP_EMEMC_AINCW = 1U << 24; /* auto-increment write */
static constexpr uint32_t NV_PFSP_EMEMC_AINCR = 1U << 25; /* auto-increment read */
static constexpr uint32_t NV_PFSP_QUEUE_HEAD0 = 0x008F2C00U;
static constexpr uint32_t NV_PFSP_QUEUE_TAIL0 = 0x008F2C04U;
static constexpr uint32_t NV_PFSP_MSGQ_HEAD0  = 0x008F2C80U;
static constexpr uint32_t NV_PFSP_MSGQ_TAIL0  = 0x008F2C84U;

/* FSP ROM boot-complete status scratch register (relocated on GB202). */
static constexpr uint32_t NV_THERM_I2CS_SCRATCH_GH100   = 0x000200BCU;
static constexpr uint32_t NV_THERM_I2CS_SCRATCH_GB202   = 0x00AD00BCU;
static constexpr uint32_t NV_THERM_I2CS_SCRATCH_FSP_OK  = 0x000000FFU;

/* MCTP transport header and PCI-vendor NVDM message header bitfields. */
static constexpr uint32_t NV_MCTP_HDR_SOM_BIT        = 1U << 31;
static constexpr uint32_t NV_MCTP_HDR_EOM_BIT        = 1U << 30;
static constexpr uint32_t NV_MCTP_HDR_SOM_EOM_MASK   = NV_MCTP_HDR_SOM_BIT | NV_MCTP_HDR_EOM_BIT;

static constexpr uint32_t NV_MCTP_MSG_TYPE_MASK      = 0x0000007FU;
static constexpr uint32_t NV_MCTP_MSG_TYPE_VEND_PCI  = 0x0000007EU;
static constexpr uint32_t NV_MCTP_MSG_VEND_ID_SHIFT  = 8U;
static constexpr uint32_t NV_MCTP_MSG_VEND_ID_MASK   = 0x0000FFFFU;
static constexpr uint32_t NV_MCTP_MSG_NVDM_SHIFT     = 24U;
static constexpr uint32_t NV_MCTP_MSG_NVDM_MASK      = 0x000000FFU;

static constexpr uint8_t  NV_NVDM_TYPE_COT           = 0x14U;
static constexpr uint8_t  NV_NVDM_TYPE_FSP_RESPONSE  = 0x15U;

/* NVDM Chain-of-Trust (COT) payload parameters and ABI sizes. */
static constexpr uint16_t NV_FSP_COT_VER_GH100       = 1U;
static constexpr uint16_t NV_FSP_COT_VER_BLACKWELL   = 2U;
static constexpr uint32_t NV_FSP_COT_HASH_DWORDS     = 12U; /* 48 B SHA-384 */
static constexpr uint32_t NV_FSP_COT_PKEY_DWORDS     = 96U; /* 384 B max slot */
static constexpr uint32_t NV_FSP_COT_SIG_DWORDS      = 96U; /* 384 B max slot */
static constexpr uint32_t NV_FSP_COT_PAYLOAD_BYTES   = 860U;
static constexpr uint32_t NV_FSP_COT_MSG_BYTES       = 868U;
static constexpr uint32_t NV_FSP_REPLY_MSG_BYTES     = 20U;

static constexpr uint64_t NV_FSP_FRTS_OFFSET_ALIGN   = 0x200000ULL; /* 2 MiB */
static constexpr uint64_t NV_FSP_FRTS_ALIGN_MASK     = NV_FSP_FRTS_OFFSET_ALIGN - 1ULL;
static constexpr uint32_t NV_FSP_FRTS_VIDMEM_SIZE    = 0x100000U;   /* 1 MiB */

/* Polling timeouts (matching upstream Linux nouveau gh100/gb202 fsp drivers). */
static constexpr uint32_t NV_FSP_BOOT_TIMEOUT_MS     = 4000U;
static constexpr uint32_t NV_FSP_QUEUE_TIMEOUT_MS    = 1000U;
static constexpr uint64_t NV_FSP_POLL_STEP_MS        = 1ULL;

/* Packed NVDM Chain-of-Trust payload consumed by FSP ROM over channel 0 EMEM. */
struct nv_fsp_cot_payload {
  uint16_t version;
  uint16_t size;
  uint64_t gspFmcSysmemOffset;
  uint64_t frtsSysmemOffset;
  uint32_t frtsSysmemSize;
  /* Offset from the top/end of physical VRAM where FSP places FRTS. */
  uint64_t frtsVidmemOffset;
  uint32_t frtsVidmemSize;
  uint32_t hash384[NV_FSP_COT_HASH_DWORDS];
  uint32_t publicKey[NV_FSP_COT_PKEY_DWORDS];
  uint32_t signature[NV_FSP_COT_SIG_DWORDS];
  uint64_t gspBootArgsSysmemOffset;
} __attribute__((packed));
_Static_assert(sizeof(struct nv_fsp_cot_payload) == NV_FSP_COT_PAYLOAD_BYTES,
               "NVDM_PAYLOAD_COT must be 860 bytes");

struct nv_fsp_cot_msg {
  uint32_t mctp_header;
  uint32_t nvdm_header;
  struct nv_fsp_cot_payload cot;
} __attribute__((packed));
_Static_assert(sizeof(struct nv_fsp_cot_msg) == NV_FSP_COT_MSG_BYTES,
               "FSP COT message must be 868 bytes");

struct nv_fsp_cmd_response {
  uint32_t task_id;
  uint32_t cmd_nvdm_type;
  uint32_t error_code;
} __attribute__((packed));

struct nv_fsp_reply_msg {
  uint32_t mctp_header;
  uint32_t nvdm_header;
  struct nv_fsp_cmd_response resp;
} __attribute__((packed));
_Static_assert(sizeof(struct nv_fsp_reply_msg) == NV_FSP_REPLY_MSG_BYTES,
               "FSP reply message must be 20 bytes");

/*
 * Write a 4-byte-aligned buffer to FSP EMEM port 0 starting at `emem_off`
 * using hardware auto-increment (EMEMC.AINCW).
 */
static int fsp_emem_write(uint32_t emem_off, const uint8_t *src, uint32_t len) {
  if (!len || (len & NV_FSP_DWORD_MASK) != 0U)
    return NV_ERR_INVAL;
  nv_wr32(NV_PFSP_EMEMC0, NV_PFSP_EMEMC_AINCW | emem_off);
  for (uint32_t off = 0; off < len; off += NV_FSP_DWORD_BYTES) {
    uint32_t dw = 0;
    memcpy(&dw, src + off, sizeof(dw));
    nv_wr32(NV_PFSP_EMEMD0, dw);
  }
  return 0;
}

/*
 * Read a 4-byte-aligned buffer from FSP EMEM port 0 starting at `emem_off`
 * using hardware auto-increment (EMEMC.AINCR).
 */
static int fsp_emem_read(uint32_t emem_off, uint8_t *dst, uint32_t len) {
  if (!len || (len & NV_FSP_DWORD_MASK) != 0U)
    return NV_ERR_INVAL;
  nv_wr32(NV_PFSP_EMEMC0, NV_PFSP_EMEMC_AINCR | emem_off);
  for (uint32_t off = 0; off < len; off += NV_FSP_DWORD_BYTES) {
    uint32_t dw = nv_rd32(NV_PFSP_EMEMD0);
    memcpy(dst + off, &dw, sizeof(dw));
  }
  return 0;
}

/*
 * Check whether FSP has posted a reply in MSGQ(0). By FSP queue convention,
 * TAIL points at the last DWORD written, so a non-empty packet spans
 * `(tail - head) + 4` bytes.
 */
static uint32_t fsp_msgq_pending_bytes(void) {
  uint32_t head = nv_rd32(NV_PFSP_MSGQ_HEAD0);
  uint32_t tail = nv_rd32(NV_PFSP_MSGQ_TAIL0);
  if (head == NV_FSP_BAD_RD32 || tail == NV_FSP_BAD_RD32)
    return 0U;
  if (head == tail || tail < head)
    return 0U;
  return (tail - head) + NV_FSP_DWORD_BYTES;
}

static int fsp_send_packet(const uint8_t *packet, uint32_t packet_size) {
  if (!packet || !packet_size || (packet_size & NV_FSP_DWORD_MASK) != 0U)
    return NV_ERR_INVAL;

  /* Wait for FSP to finish consuming any prior command in QUEUE(0). */
  int ready = 0;
  for (uint32_t t = 0; t <= NV_FSP_QUEUE_TIMEOUT_MS; t++) {
    uint32_t head = nv_rd32(NV_PFSP_QUEUE_HEAD0);
    uint32_t tail = nv_rd32(NV_PFSP_QUEUE_TAIL0);
    if (head != NV_FSP_BAD_RD32 && head == tail) {
      ready = 1;
      break;
    }
    nv_mdelay(NV_FSP_POLL_STEP_MS);
  }
  if (!ready) {
    uart_puts("[NV] FAIL: FSP command queue busy timeout\n");
    return NV_ERR_TIMEDOUT;
  }

  int rc = fsp_emem_write(0U, packet, packet_size);
  if (rc < 0)
    return rc;

  /* Publish packet: TAIL points to the final DWORD written; HEAD = 0 triggers FSP. */
  nv_wr32(NV_PFSP_QUEUE_TAIL0, packet_size - NV_FSP_DWORD_BYTES);
  nv_wr32(NV_PFSP_QUEUE_HEAD0, 0U);
  return 0;
}

static int fsp_recv_packet(uint8_t *packet, uint32_t max_size) {
  uint32_t packet_size = 0;
  for (uint32_t t = 0; t <= NV_FSP_QUEUE_TIMEOUT_MS; t++) {
    packet_size = fsp_msgq_pending_bytes();
    if (packet_size != 0U)
      break;
    nv_mdelay(NV_FSP_POLL_STEP_MS);
  }
  if (packet_size == 0U) {
    uart_puts("[NV] FAIL: FSP reply wait timeout\n");
    return NV_ERR_TIMEDOUT;
  }
  if ((packet_size & NV_FSP_DWORD_MASK) != 0U || packet_size > max_size) {
    uart_puts("[NV] FAIL: FSP reply unexpected size=");
    print_int((int)packet_size);
    uart_puts("\n");
    return NV_ERR_INVAL;
  }

  int rc = fsp_emem_read(0U, packet, packet_size);
  if (rc < 0)
    return rc;

  /* Acknowledge reply by resetting MSGQ(0) TAIL then HEAD to 0. */
  nv_wr32(NV_PFSP_MSGQ_TAIL0, 0U);
  nv_wr32(NV_PFSP_MSGQ_HEAD0, 0U);
  return (int)packet_size;
}

static int fsp_send_sync(uint8_t nvdm_type, const uint8_t *packet,
                         uint32_t packet_size) {
  int rc = fsp_send_packet(packet, packet_size);
  if (rc < 0)
    return rc;

  struct nv_fsp_reply_msg reply;
  memset(&reply, 0, sizeof(reply));
  rc = fsp_recv_packet((uint8_t *)&reply, (uint32_t)sizeof(reply));
  if (rc < 0)
    return rc;

  if ((reply.mctp_header & NV_MCTP_HDR_SOM_EOM_MASK) != NV_MCTP_HDR_SOM_EOM_MASK) {
    uart_puts("[NV] FAIL: FSP reply bad MCTP header=0x");
    uart_print_hex(reply.mctp_header);
    uart_puts("\n");
    return NV_ERR_IO;
  }

  uint32_t msg_type = reply.nvdm_header & NV_MCTP_MSG_TYPE_MASK;
  uint32_t vend_id =
      (reply.nvdm_header >> NV_MCTP_MSG_VEND_ID_SHIFT) & NV_MCTP_MSG_VEND_ID_MASK;
  uint32_t resp_nvdm =
      (reply.nvdm_header >> NV_MCTP_MSG_NVDM_SHIFT) & NV_MCTP_MSG_NVDM_MASK;
  if (msg_type != NV_MCTP_MSG_TYPE_VEND_PCI ||
      vend_id != (uint32_t)NV_VENDOR_NVIDIA ||
      resp_nvdm != (uint32_t)NV_NVDM_TYPE_FSP_RESPONSE) {
    uart_puts("[NV] FAIL: FSP reply bad NVDM header=0x");
    uart_print_hex(reply.nvdm_header);
    uart_puts("\n");
    return NV_ERR_IO;
  }

  if (reply.resp.cmd_nvdm_type != (uint32_t)nvdm_type) {
    uart_puts("[NV] FAIL: FSP reply cmd mismatch got=0x");
    uart_print_hex(reply.resp.cmd_nvdm_type);
    uart_puts(" want=0x");
    uart_print_hex(nvdm_type);
    uart_puts("\n");
    return NV_ERR_IO;
  }

  if (reply.resp.error_code != 0U) {
    uart_puts("[NV] FAIL: FSP NVDM cmd 0x");
    uart_print_hex(nvdm_type);
    uart_puts(" returned error=0x");
    uart_print_hex(reply.resp.error_code);
    uart_puts("\n");
    return NV_ERR_IO;
  }

  return 0;
}

/*
 * Poll NV_THERM_I2CS_SCRATCH until the FSP ROM reports FSP_BOOT_COMPLETE
 * (0xFF). On GB20x (arch >= 0x1B0) the scratch register moved to 0x00AD00BC;
 * GH100 and GB100 still expose it at 0x000200BC.
 */
int nv_fsp_wait_secure_boot(void) {
  uint32_t scratch_reg = (g_nv_hw.arch >= NV_ARCH_BLACKWELL)
                             ? NV_THERM_I2CS_SCRATCH_GB202
                             : NV_THERM_I2CS_SCRATCH_GH100;
  uint32_t status = 0;
  for (uint32_t t = 0; t <= NV_FSP_BOOT_TIMEOUT_MS; t++) {
    status = nv_rd32(scratch_reg);
    if (status == NV_THERM_I2CS_SCRATCH_FSP_OK) {
      uart_puts("[NV] FSP secure boot complete (reg=0x");
      uart_print_hex(scratch_reg);
      uart_puts(" status=0xFF)\n");
      return 0;
    }
    nv_mdelay(NV_FSP_POLL_STEP_MS);
  }

  uart_puts("[NV] FAIL: FSP secure boot timeout reg=0x");
  uart_print_hex(scratch_reg);
  uart_puts(" status=0x");
  uart_print_hex(status);
  uart_puts("\n");
  return NV_ERR_TIMEDOUT;
}

static void fsp_expected_cot_sizes(uint16_t *ver_out, uint32_t *hash_out,
                                   uint32_t *pkey_out, uint32_t *sig_out) {
  if (nv_arch_is_blackwell(g_nv_hw.arch)) {
    *ver_out = NV_FSP_COT_VER_BLACKWELL;
    *hash_out = NV_FSP_COT_HASH_SIZE_BYTES;
    *pkey_out = NV_FSP_COT_PKEY_SIZE_BLACKWELL;
    *sig_out = NV_FSP_COT_SIG_SIZE_BLACKWELL;
  } else {
    *ver_out = NV_FSP_COT_VER_GH100;
    *hash_out = NV_FSP_COT_HASH_SIZE_BYTES;
    *pkey_out = NV_FSP_COT_PKEY_SIZE_GH100;
    *sig_out = NV_FSP_COT_SIG_SIZE_GH100;
  }
}

int nv_fsp_verify_fmc_sizes(uint32_t hash_len, uint32_t pkey_len, uint32_t sig_len) {
  uint16_t ver = 0;
  uint32_t exp_hash = 0, exp_pkey = 0, exp_sig = 0;
  fsp_expected_cot_sizes(&ver, &exp_hash, &exp_pkey, &exp_sig);
  return (hash_len == exp_hash && pkey_len == exp_pkey && sig_len == exp_sig);
}

int nv_fsp_boot_gsp_fmc(uint64_t boot_args_phys, uint32_t rsvd_size,
                        uint64_t fmc_img_phys, const uint8_t *hash,
                        uint32_t hash_len, const uint8_t *pkey,
                        uint32_t pkey_len, const uint8_t *sig,
                        uint32_t sig_len) {
  if (!hash || !pkey || !sig ||
      !nv_fsp_verify_fmc_sizes(hash_len, pkey_len, sig_len)) {
    uart_puts("[NV] FAIL: FSP COT invalid FMC auth section sizes\n");
    return NV_ERR_INVAL;
  }

  uint16_t cot_ver = 0;
  uint32_t exp_hash = 0, exp_pkey = 0, exp_sig = 0;
  fsp_expected_cot_sizes(&cot_ver, &exp_hash, &exp_pkey, &exp_sig);

  struct nv_fsp_cot_msg msg;
  memset(&msg, 0, sizeof(msg));

  msg.mctp_header = NV_MCTP_HDR_SOM_EOM_MASK;
  msg.nvdm_header = NV_MCTP_MSG_TYPE_VEND_PCI |
                    ((uint32_t)NV_VENDOR_NVIDIA << NV_MCTP_MSG_VEND_ID_SHIFT) |
                    ((uint32_t)NV_NVDM_TYPE_COT << NV_MCTP_MSG_NVDM_SHIFT);

  msg.cot.version = cot_ver;
  msg.cot.size = (uint16_t)sizeof(msg.cot);
  msg.cot.gspFmcSysmemOffset = fmc_img_phys;
  msg.cot.frtsVidmemOffset =
      ((uint64_t)rsvd_size + NV_FSP_FRTS_ALIGN_MASK) & ~NV_FSP_FRTS_ALIGN_MASK;
  msg.cot.frtsVidmemSize = NV_FSP_FRTS_VIDMEM_SIZE;

  memcpy(msg.cot.hash384, hash, exp_hash);
  memcpy(msg.cot.publicKey, pkey, exp_pkey);
  memcpy(msg.cot.signature, sig, exp_sig);
  msg.cot.gspBootArgsSysmemOffset = boot_args_phys;

  uart_puts("[NV] FSP COT v");
  print_int((int)cot_ver);
  uart_puts(" boot GSP-FMC: img=");
  uart_print_hex(fmc_img_phys);
  uart_puts(" args=");
  uart_print_hex(boot_args_phys);
  uart_puts(" frts_off=");
  uart_print_hex(msg.cot.frtsVidmemOffset);
  uart_puts("\n");

  int rc = fsp_send_sync(NV_NVDM_TYPE_COT, (const uint8_t *)&msg,
                         (uint32_t)sizeof(msg));
  if (rc == 0)
    uart_puts("[NV] FSP COT handshake OK\n");
  return rc;
}

#endif /* __x86_64__ */
