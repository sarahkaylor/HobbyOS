/*
 * nv_chan.c - GSP-backed FIFO channels (Ampere/Ada 0xC56F..0xC86F and Blackwell
 *             0xC96F/0xCA6F), GPFIFO + USERD + BAR0 doorbell (0xbb0090), engine
 *             object allocation (CE, 3D, Compute), ZCULL info query, 64-bit
 *             semaphore submit, and M3/M4 self-test.
 */

#ifdef __x86_64__

#include "nv_core.h"
#include "errno.h"
#include "lock.h"
#include "frame.h"
#include "kmem.h"

extern void uart_puts(const char *s);
extern void uart_print_hex(uint64_t v);
extern void print_int(int v);
extern uint64_t timer_get_us(void);
extern uint64_t timer_get_ns(void);

/* ---- OpenRM 535.113.01 / 570.144 Class IDs & Control Opcodes ------------ */

static constexpr uint32_t NV01_ROOT               = 0x00000000U;
[[maybe_unused]]
static constexpr uint32_t NV01_ROOT_CLIENT        = 0x00000041U;
static constexpr uint32_t NV01_DEVICE_0           = 0x00000080U;
static constexpr uint32_t NV20_SUBDEVICE_0        = 0x00002080U;
static constexpr uint32_t FERMI_VASPACE_A         = 0x000090F1U;

static constexpr uint32_t AMPERE_CHANNEL_GPFIFO_A    = 0x0000C56FU;
static constexpr uint32_t HOPPER_CHANNEL_GPFIFO_A    = 0x0000C86FU;
static constexpr uint32_t BLACKWELL_CHANNEL_GPFIFO_A = 0x0000C96FU;
static constexpr uint32_t BLACKWELL_CHANNEL_GPFIFO_B = 0x0000CA6FU;
static constexpr uint32_t AMPERE_DMA_COPY_B          = 0x0000C7B5U;
static constexpr uint32_t HOPPER_DMA_COPY_A          = 0x0000C8B5U;
static constexpr uint32_t BLACKWELL_DMA_COPY_A       = 0x0000C9B5U;
static constexpr uint32_t BLACKWELL_DMA_COPY_B       = 0x0000CAB5U;
static constexpr uint32_t ADA_A                      = 0x0000C997U;
static constexpr uint32_t BLACKWELL_A                = 0x0000CD97U;
static constexpr uint32_t BLACKWELL_B                = 0x0000CE97U;

/* Low byte of NVIDIA engine class IDs identifies engine family across generations. */
static constexpr uint32_t NV_CLASS_TYPE_MASK         = 0xFFU;
static constexpr uint32_t NV_CLASS_TYPE_3D           = 0x97U; /* C997 / CD97 / CE97 */
static constexpr uint32_t NV_CLASS_TYPE_DMA_COPY     = 0xB5U; /* C7B5 / C8B5 / C9B5 / CAB5 */
static constexpr uint32_t NV_CLASS_TYPE_COMPUTE      = 0xC0U; /* C9C0 / CDC0 / CEC0 */

static constexpr uint32_t NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY                      = 0x00801813U;
static constexpr uint32_t NV0080_CTRL_CMD_DMA_UNSET_PAGE_DIRECTORY                    = 0x00801814U;
static constexpr uint32_t NV2080_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE                  = 0x20801112U;
static constexpr uint32_t NV2080_CTRL_CMD_GR_GET_ZCULL_INFO                           = 0x20801206U;
static constexpr uint32_t NV2080_CTRL_CMD_CE_GET_FAULT_METHOD_BUFFER_SIZE             = 0x20802A08U;
static constexpr uint32_t NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO = 0x20800A32U;
static constexpr uint32_t NV2080_CTRL_CMD_GPU_PROMOTE_CTX                             = 0x2080012BU;
static constexpr uint32_t NV906F_CTRL_CMD_GET_MMU_FAULT_INFO                          = 0x906F0106U;
static constexpr uint32_t NVA06F_CTRL_CMD_GPFIFO_SCHEDULE                             = 0xA06F0103U;
static constexpr uint32_t NVA06F_CTRL_CMD_BIND                                        = 0xA06F0104U;
static constexpr uint32_t NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN                = 0xC36F0108U;

/*
 * NV2080_ENGINE_TYPE values (passed to channel alloc, BIND, and NVC0B5) vs
 * RM_ENGINE_TYPE values (returned in FIFO_GET_DEVICE_INFO_TABLE engineData[2]):
 * GR0 and COPY0..COPY9 share identical IDs (0x01 and 0x09..0x12), whereas
 * COPY10..COPY19 are 0x13..0x1C in RM_ENGINE_TYPE and 0x34..0x3D in NV2080.
 */
static constexpr uint32_t NV2080_ENGINE_TYPE_GRAPHICS = 0x00000001U;
static constexpr uint32_t NV2080_ENGINE_TYPE_COPY0    = 0x00000009U;
static constexpr uint32_t NV2080_ENGINE_TYPE_COPY9    = 0x00000012U;
static constexpr uint32_t NV2080_ENGINE_TYPE_COPY10   = 0x00000034U;
static constexpr uint32_t NV2080_ENGINE_TYPE_COPY19   = 0x0000003DU;
static constexpr uint32_t RM_ENGINE_TYPE_COPY10       = 0x00000013U;
static constexpr uint32_t RM_ENGINE_TYPE_COPY19       = 0x0000001CU;
static constexpr uint32_t RM_ENGINE_TYPE_NVENC0       = 0x00000025U;
static constexpr uint32_t RM_ENGINE_TYPE_NVENC3       = 0x00000028U;

/*
 * NV0080 engine context IDs and PROMOTE_CTX buffer IDs (OpenRM 535/570).
 * OpenRM 570.144 expanded NV0080_CTX_ID_COUNT from 0x19 (25) to 0x1A (26)
 * entries per GR engine across NV2080_CTRL_INTERNAL_GR_MAX_ENGINES (8) engines
 * (8 * 26 * 8 B = 1664 B vs 1600 B in 535.113.01).
 */
static constexpr uint8_t  NV0080_CTX_ID_GRAPHICS                  = 0x00U;
static constexpr uint8_t  NV0080_CTX_ID_GRAPHICS_ZCULL            = 0x08U;
static constexpr uint8_t  NV0080_CTX_ID_GRAPHICS_PATCH            = 0x10U;
static constexpr uint8_t  NV0080_CTX_ID_GRAPHICS_BUNDLE_CB        = 0x11U;
static constexpr uint8_t  NV0080_CTX_ID_GRAPHICS_PAGEPOOL_GLOBAL  = 0x12U;
static constexpr uint8_t  NV0080_CTX_ID_GRAPHICS_ATTRIBUTE_CB     = 0x13U;
static constexpr uint8_t  NV0080_CTX_ID_GRAPHICS_RTV_CB_GLOBAL    = 0x14U;
static constexpr uint8_t  NV0080_CTX_ID_GRAPHICS_FECS_EVENT       = 0x17U;
static constexpr uint8_t  NV0080_CTX_ID_GRAPHICS_PRIV_ACCESS_MAP  = 0x18U;
static constexpr uint32_t NV0080_CTX_ID_COUNT                     = 0x1AU;
static constexpr uint32_t NV2080_CTRL_INTERNAL_GR_MAX_ENGINES     = 8U;

static constexpr uint8_t  NV2080_PROMOTE_BUF_MAIN                         = 0U;
static constexpr uint8_t  NV2080_PROMOTE_BUF_PATCH                        = 2U;
static constexpr uint8_t  NV2080_PROMOTE_BUF_BUNDLE_CB                    = 3U;
static constexpr uint8_t  NV2080_PROMOTE_BUF_PAGEPOOL                     = 4U;
static constexpr uint8_t  NV2080_PROMOTE_BUF_ATTRIBUTE_CB                 = 5U;
static constexpr uint8_t  NV2080_PROMOTE_BUF_RTV_CB_GLOBAL                = 6U;
static constexpr uint8_t  NV2080_PROMOTE_BUF_FECS_EVENT                   = 9U;
static constexpr uint8_t  NV2080_PROMOTE_BUF_PRIV_ACCESS_MAP              = 10U;
static constexpr uint8_t  NV2080_PROMOTE_BUF_UNRESTRICTED_PRIV_ACCESS_MAP = 11U;
static constexpr uint32_t NV_GR_MAX_CTXBUFS                               = 12U;
static constexpr uint32_t NV2080_PROMOTE_CTX_MAX_ENTRIES                  = 16U;
static constexpr uint32_t NV_GR_SUBCTX_HEADER_COUNT                       = 64U;
static constexpr uint32_t NV_GR_GOLDEN_GPFIFO_ENTRIES                     = 512U;
static constexpr uint32_t RM_PROMOTE_PHYS_ATTR_VIDMEM                     = 4U;

/* ---- Common Scalar Bit/Word Constants ----------------------------------- */

static constexpr uint32_t NV_DWORD_BYTES     = 4U;
static constexpr uint32_t NV_DWORD_SHIFT     = 2U;
static constexpr uint64_t NV_U32_MASK        = 0xFFFFFFFFULL;
static constexpr uint32_t NV_HI32_SHIFT      = 32U;
static constexpr uint32_t NV_U32_BITS        = 32U;
static constexpr uint32_t NV_PAGE_4K_MASK32  = 0xFFFU;
static constexpr uint8_t  NV_PAGE_SHIFT_4K   = 12U;
static constexpr uint8_t  NV_PAGE_SHIFT_64K  = 16U;
static constexpr uint8_t  NV_PAGE_SHIFT_2M   = 21U;
static constexpr uint64_t NV_NS_PER_US       = 1000ULL;

/* ---- BAR0 Doorbell, USERD, GPFIFO & Pushbuffer Method Constants --------- */

/* Usermode doorbell register (VFN 0xB80000 + usermode window 0x30000 + 0x90). */
static constexpr uint32_t NV_USERMODE_NOTIFY_CHANNEL_PENDING = 0x00BB0090U;
/*
 * Doorbell token formats:
 *   Ampere/Ada (ga100_chan_doorbell_handle): [31:16]=runlist, [15:0]=token.
 *   Blackwell GB20x (gb202/dev_vm.h): bit 30=RUNLIST_DOORBELL_ENABLE,
 *     [22:16]=runlist_id, [11:0]=vector (chid).
 */
static constexpr uint32_t NV_DOORBELL_RUNLIST_SHIFT          = 16U;
static constexpr uint32_t NV_DOORBELL_TOKEN_MASK             = 0xFFFFU;
static constexpr uint32_t NV_DOORBELL_GB202_RUNLIST_MASK     = 0x7FU;
static constexpr uint32_t NV_DOORBELL_RUNLIST_ENABLE         = (1U << 30);

/* USERD ring pointer offsets (GV100/TU102/GA102/AD102). */
static constexpr uint32_t NV_USERD_GP_GET                    = 0x0088U;
static constexpr uint32_t NV_USERD_GP_PUT                    = 0x008CU;

/* Pushbuffer method header fields (SEC_OP_INC_METHOD = 1). */
static constexpr uint32_t NV_PUSH_SEC_OP_INC_METHOD          = 1U;
static constexpr uint32_t NV_PUSH_SEC_OP_SHIFT               = 29U;
static constexpr uint32_t NV_PUSH_COUNT_MASK                 = 0x1FFFU;
static constexpr uint32_t NV_PUSH_COUNT_SHIFT                = 16U;
static constexpr uint32_t NV_PUSH_SUBCH_MASK                 = 0x7U;
static constexpr uint32_t NV_PUSH_SUBCH_SHIFT                = 13U;
static constexpr uint32_t NV_PUSH_METHOD_MASK                = 0xFFFU;

/* 64-bit GPFIFO entry encoding: w0=VA[31:0], w1=VA[39:32] | LEVEL[9] | (dwords << 10) | SYNC[31]. */
static constexpr uint32_t NV_GP_ENTRY_WORDS                  = 2U;
static constexpr uint32_t NV_GP_ENTRY_VA_BITS                = 40U;
static constexpr uint32_t NV_GP_ENTRY1_HI_VA_MASK            = 0xFFU;
static constexpr uint32_t NV_GP_ENTRY1_LEVEL_SUBROUTINE      = (1U << 9);
static constexpr uint32_t NV_GP_ENTRY1_LEN_SHIFT             = 10U;
static constexpr uint32_t NV_GP_ENTRY1_LEN_MASK              = 0x1FFFFFU;
static constexpr uint32_t NV_GP_ENTRY1_SYNC_WAIT             = (1U << 31);
static constexpr uint64_t NV_GPFIFO_SPACE_TIMEOUT_US         = 2000000ULL; /* 2 s unlocked wait cap */
static constexpr int      NV_GPFIFO_POLL_PAUSE_ITERS         = 32;
static constexpr uint32_t NV_GP_HI_VA_WARN_LIMIT             = 16U;

/*
 * NVC36F / NVC56F Host methods (subchannel 0).
 * Note: NVC56F_SET_OBJECT (0x0000) on Volta/Turing/Ampere/Ada takes the
 * 16-bit engine class ID directly (not an RM object handle) because hardware
 * binds engine classes per subchannel without legacy hash-table handle lookup.
 */
static constexpr uint32_t NVC56F_SET_OBJECT                  = 0x0000U;
static constexpr uint32_t NVC36F_NON_STALL_INTERRUPT         = 0x0020U;
static constexpr uint32_t NVC36F_MEM_OP_A                    = 0x0028U;
static constexpr uint32_t NVC36F_MEM_OP_B                    = 0x002CU;
static constexpr uint32_t NVC36F_MEM_OP_C                    = 0x0030U;
static constexpr uint32_t NVC36F_MEM_OP_D                    = 0x0034U;
static constexpr uint32_t NVC36F_MEM_OP_INC_COUNT            =
    ((NVC36F_MEM_OP_D - NVC36F_MEM_OP_A) / NV_DWORD_BYTES) + 1U;
static constexpr uint32_t NVC36F_MEM_OP_PKT_WORDS            = 1U + NVC36F_MEM_OP_INC_COUNT;
static constexpr uint32_t NVC36F_MEM_OP_C_SYS_MEMBAR         = 0x00000000U;
static constexpr uint32_t NVC36F_MEM_OP_D_OP_SHIFT           = 27U;
static constexpr uint32_t NVC36F_MEM_OP_D_OP_MEMBAR          =
    0x00000005U << NVC36F_MEM_OP_D_OP_SHIFT;
static constexpr uint32_t NVC36F_MEM_OP_D_OP_L2_SYSMEM_INVALIDATE =
    0x0000000EU << NVC36F_MEM_OP_D_OP_SHIFT;
static constexpr uint32_t NVC36F_MEM_OP_D_OP_L2_FLUSH_DIRTY =
    0x00000010U << NVC36F_MEM_OP_D_OP_SHIFT;
static constexpr uint32_t NVC36F_WFI                       = 0x0078U;
static constexpr uint32_t NVC36F_WFI_SCOPE_ALL             = 0x00000001U;
static constexpr uint32_t NVC36F_WFI_PKT_WORDS             = 2U;
static constexpr uint32_t NVC36F_SEM_ADDR_LO                 = 0x005CU;
static constexpr uint32_t NVC36F_SEM_ADDR_HI                 = 0x0060U;
static constexpr uint32_t NVC36F_SEM_PAYLOAD_LO              = 0x0064U;
static constexpr uint32_t NVC36F_SEM_PAYLOAD_HI              = 0x0068U;
static constexpr uint32_t NVC36F_SEM_EXECUTE                 = 0x006CU;
static constexpr uint32_t NVC36F_SEM_INC_COUNT               =
    ((NVC36F_SEM_EXECUTE - NVC36F_SEM_ADDR_LO) / NV_DWORD_BYTES) + 1U;
static constexpr uint32_t NVC36F_SEM_PKT_WORDS               = 1U + NVC36F_SEM_INC_COUNT;
static constexpr uint32_t NVC36F_MSI_INC_COUNT               = 1U;
static constexpr uint32_t NVC36F_MSI_PKT_WORDS               = 1U + NVC36F_MSI_INC_COUNT;
static constexpr uint32_t NVC36F_SIG_MSI_MAX_WORDS           =
    (3U * NVC36F_SEM_PKT_WORDS) + NVC36F_WFI_PKT_WORDS +
    (3U * NVC36F_MEM_OP_PKT_WORDS) + NVC36F_MSI_PKT_WORDS;

_Static_assert(NVC36F_MEM_OP_B        == NVC36F_MEM_OP_A + 4U &&
               NVC36F_MEM_OP_C        == NVC36F_MEM_OP_A + 8U &&
               NVC36F_MEM_OP_D        == NVC36F_MEM_OP_A + 12U &&
               NVC36F_MEM_OP_INC_COUNT == 4U,
               "NVC36F MEM_OP_A..D methods must remain contiguous for INC_METHOD");
_Static_assert(NVC36F_SEM_ADDR_HI    == NVC36F_SEM_ADDR_LO + 4U &&
               NVC36F_SEM_PAYLOAD_LO == NVC36F_SEM_ADDR_LO + 8U &&
               NVC36F_SEM_PAYLOAD_HI == NVC36F_SEM_ADDR_LO + 12U &&
               NVC36F_SEM_EXECUTE    == NVC36F_SEM_ADDR_LO + 16U &&
               NVC36F_SEM_INC_COUNT  == 5U,
               "NVC36F semaphore methods must remain contiguous for INC_METHOD");

static constexpr uint32_t NVC36F_SEM_OP_RELEASE              = 0x00000001U;
static constexpr uint32_t NVC36F_SEM_OP_ACQ_STRICT_GEQ       = 0x00000002U;
static constexpr uint32_t NVC36F_SEM_ACQ_SWITCH_TSG_EN       = (1U << 12);
static constexpr uint32_t NVC36F_SEM_RELEASE_WFI_EN          = (1U << 20);
static constexpr uint32_t NVC36F_SEM_PAYLOAD_64BIT           = (1U << 24);

/* NVA0B5 / C7B5 / C8B5 Copy Engine methods (subchannel 4). */
static constexpr uint32_t NVA0B5_LAUNCH_DMA                  = 0x0300U;
static constexpr uint32_t NVA0B5_LAUNCH_DMA_NON_PIPELINED    = 2U;
static constexpr uint32_t NVA0B5_LAUNCH_DMA_FLUSH_EN         = (1U << 2);
static constexpr uint32_t NVA0B5_LAUNCH_DMA_SRC_PITCH        = (1U << 7);
static constexpr uint32_t NVA0B5_LAUNCH_DMA_DST_PITCH        = (1U << 8);

static constexpr uint32_t NVA0B5_OFFSET_IN_UPPER             = 0x0400U;
static constexpr uint32_t NVA0B5_OFFSET_IN_LOWER             = 0x0404U;
static constexpr uint32_t NVA0B5_OFFSET_OUT_UPPER            = 0x0408U;
static constexpr uint32_t NVA0B5_OFFSET_OUT_LOWER            = 0x040CU;
static constexpr uint32_t NVA0B5_PITCH_IN                    = 0x0410U;
static constexpr uint32_t NVA0B5_PITCH_OUT                   = 0x0414U;
static constexpr uint32_t NVA0B5_LINE_LENGTH_IN              = 0x0418U;
static constexpr uint32_t NVA0B5_LINE_COUNT                  = 0x041CU;
static constexpr uint32_t NVA0B5_DMA_SETUP_INC_COUNT         =
    ((NVA0B5_LINE_COUNT - NVA0B5_OFFSET_IN_UPPER) / NV_DWORD_BYTES) + 1U;

_Static_assert(NVA0B5_OFFSET_IN_LOWER  == NVA0B5_OFFSET_IN_UPPER + 4U &&
               NVA0B5_OFFSET_OUT_UPPER == NVA0B5_OFFSET_IN_UPPER + 8U &&
               NVA0B5_OFFSET_OUT_LOWER == NVA0B5_OFFSET_IN_UPPER + 12U &&
               NVA0B5_PITCH_IN         == NVA0B5_OFFSET_IN_UPPER + 16U &&
               NVA0B5_PITCH_OUT        == NVA0B5_OFFSET_IN_UPPER + 20U &&
               NVA0B5_LINE_LENGTH_IN   == NVA0B5_OFFSET_IN_UPPER + 24U &&
               NVA0B5_LINE_COUNT       == NVA0B5_OFFSET_IN_UPPER + 28U &&
               NVA0B5_DMA_SETUP_INC_COUNT == 8U,
               "NVA0B5 DMA setup methods must remain contiguous for INC_METHOD");

/* ---- OpenRM Parameter ABI Sizes, Flags & Struct Definitions ------------- */

static constexpr uint32_t NV_PROC_NAME_MAX_LENGTH         = 100U;
static constexpr uint32_t NV_MAX_SUBDEVICES               = 8U;
static constexpr uint32_t RM_CHAN_CRYPTO_IV_WORDS         = 3U;
static constexpr uint32_t RM_CHAN_HMAC_NONCE_WORDS        = 8U;

static constexpr uint32_t RM_NV0000_ALLOC_PARAMS_SIZE_535 = 108U;
static constexpr uint32_t RM_NV0000_ALLOC_PARAMS_SIZE_570 = 120U;
static constexpr uint32_t RM_FIFO_DEV_INFO_TABLE_SIZE     = 3212U;
static constexpr uint32_t RM_KGR_CTXBUF_INFO_SIZE_535     = 1600U;
static constexpr uint32_t RM_KGR_CTXBUF_INFO_SIZE_570     = 1664U;
static constexpr uint32_t RM_GR_ZCULL_INFO_PARAMS_SIZE    = 40U;
static constexpr uint32_t RM_PROMOTE_CTX_ENTRY_SIZE       = 32U;
static constexpr uint32_t RM_PROMOTE_CTX_PARAMS_SIZE      = 560U;
/* 570.144 appends uint32_t tpcConfigID (+ 4 B struct tail alignment = 8 B). */
static constexpr uint32_t RM_CHAN_ALLOC_PARAMS_535_TRIM   = 8U;
static constexpr uint32_t NV_GSP_R570_MAJOR_MIN           = 570U;

static constexpr uint32_t RM_CLIENT_KERNEL_PID            = 0xFFFFFFFFU;
static constexpr uint32_t NV_VASPACE_ALLOC_INDEX_GPU_NEW  = 0U;
static constexpr uint32_t NV_VASPACE_ALLOC_FLAG_EXT_OWNED = (1U << 3);
static constexpr uint32_t NV_PD3_NUM_ENTRIES              = 4U; /* MMU VER2: 2-bit PD3 [48:47] */
static constexpr uint32_t NV_PD4_NUM_ENTRIES              = 2U; /* MMU VER3: 1-bit PD4 [56:56] */
static constexpr uint32_t RM_SET_PD_FLAG_VIDMEM           = 0U;
static constexpr uint32_t RM_SET_PD_FLAG_SYSMEM_COH       = 1U;

static constexpr uint32_t RM_CHAN_FLAG_PRIVILEGED         = (1U << 5);
static constexpr uint32_t RM_CHAN_IFLAG_PRIV_USER         = 0U;
static constexpr uint32_t RM_CHAN_IFLAG_PRIV_ADMIN        = 1U;
static constexpr uint32_t RM_CHAN_IFLAG_ERROR_NONE        = (1U << 2);
static constexpr uint32_t RM_CHAN_IFLAG_ECC_ERROR_NONE    = (1U << 4);
static constexpr uint32_t RM_MEM_ADDR_SPACE_SYSMEM        = 1U;
static constexpr uint32_t RM_MEM_ADDR_SPACE_VIDMEM        = 2U;
static constexpr uint32_t RM_MEM_CACHE_CACHED             = 0U;
static constexpr uint32_t RM_MEM_CACHE_UNCACHED           = 1U;
static constexpr uint64_t RM_CHAN_USERD_HW_SIZE           = 0x200ULL;
static constexpr uint64_t RM_CHAN_RAMFC_HW_SIZE           = 0x200ULL;
static constexpr uint32_t NVC0B5_ALLOC_PARAM_VERSION      = 1U;

static constexpr uint32_t NV2080_FIFO_DEV_INFO_MAX_ENTRIES  = 32U;
static constexpr uint32_t NV_FIFO_DEV_CACHE_MAX             = 64U;
static constexpr uint32_t NV_FIFO_DEV_MAX_PAGES             = 4U;
static constexpr uint32_t NV2080_FIFO_ENGINE_DATA_WORDS     = 16U;
static constexpr uint32_t NV2080_FIFO_MAX_PBDMAS            = 2U;
static constexpr uint32_t NV2080_FIFO_ENGINE_NAME_LEN       = 16U;
static constexpr uint32_t NV2080_ENGINE_INFO_RM_ENGINE_TYPE = 2U;
static constexpr uint32_t NV2080_ENGINE_INFO_RUNLIST        = 3U;
static constexpr uint32_t NV_RUNLIST_INVALID                = 0xFFFFFFFFU;

/* OpenRM NV_PROC_NAME_MAX_LENGTH = 100. 535.113.01 = 108B; 570.144 adds
 * NV_DECLARE_ALIGNED(NvP64 pOsPidInfo, 8) = 120B (4B pad before u64). */
typedef struct {
  uint32_t hClient;
  uint32_t processID;
  char     processName[NV_PROC_NAME_MAX_LENGTH];
  uint32_t _pad0;
  uint64_t pOsPidInfo;
} rm_nv0000_alloc_params_t;

_Static_assert(sizeof(rm_nv0000_alloc_params_t) == RM_NV0000_ALLOC_PARAMS_SIZE_570,
               "NV0000_ALLOC_PARAMETERS 570.144 size mismatch");

typedef struct {
  uint32_t deviceId;
  uint32_t hClientShare;
  uint32_t hTargetClient;
  uint32_t hTargetDevice;
  uint32_t flags;
  uint64_t vaSpaceSize;
  uint64_t vaStartInternal;
  uint64_t vaLimitInternal;
  uint32_t vaMode;
} rm_nv0080_alloc_params_t;

typedef struct {
  uint32_t subDeviceId;
} rm_nv2080_alloc_params_t;

typedef struct {
  uint32_t index;
  uint32_t flags;
  uint64_t vaSize;
  uint64_t vaStartInternal;
  uint64_t vaLimitInternal;
  uint32_t bigPageSize;
  uint64_t vaBase;
} rm_vaspace_alloc_params_t;

typedef struct {
  uint64_t physAddress;
  uint32_t numEntries;
  uint32_t flags;
  uint32_t hVASpace;
  uint32_t chId;
  uint32_t subDeviceId;
  uint32_t pasid;
} rm_set_page_dir_params_t;

typedef struct {
  uint32_t hVASpace;
  uint32_t subDeviceId;
} rm_unset_page_dir_params_t;

typedef struct {
  uint32_t engineData[NV2080_FIFO_ENGINE_DATA_WORDS];
  uint32_t pbdmaIds[NV2080_FIFO_MAX_PBDMAS];
  uint32_t pbdmaFaultIds[NV2080_FIFO_MAX_PBDMAS];
  uint32_t numPbdmas;
  char     engineName[NV2080_FIFO_ENGINE_NAME_LEN];
} rm_fifo_dev_entry_t;

typedef struct {
  uint32_t            baseIndex;
  uint32_t            numEntries;
  uint8_t             bMore;
  uint8_t             _pad[3];
  rm_fifo_dev_entry_t entries[NV2080_FIFO_DEV_INFO_MAX_ENTRIES];
} rm_fifo_dev_info_table_params_t;

_Static_assert(sizeof(rm_fifo_dev_info_table_params_t) == RM_FIFO_DEV_INFO_TABLE_SIZE,
               "NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS size mismatch");

typedef struct {
  uint64_t base;
  uint64_t size;
  uint32_t addressSpace;
  uint32_t cacheAttrib;
} rm_mem_desc_params_t;

typedef struct {
  uint32_t hObjectError;
  uint32_t hObjectBuffer;
  uint64_t gpFifoOffset;
  uint32_t gpFifoEntries;
  uint32_t flags;
  uint32_t hContextShare;
  uint32_t hVASpace;
  uint32_t hUserdMemory[NV_MAX_SUBDEVICES];
  uint64_t userdOffset[NV_MAX_SUBDEVICES];
  uint32_t engineType;
  uint32_t cid;
  uint32_t subDeviceId;
  uint32_t hObjectEccError;
  rm_mem_desc_params_t instanceMem;
  rm_mem_desc_params_t userdMem;
  rm_mem_desc_params_t ramfcMem;
  rm_mem_desc_params_t mthdbufMem;
  uint32_t hPhysChannelGroup;
  uint32_t internalFlags;
  rm_mem_desc_params_t errorNotifierMem;
  rm_mem_desc_params_t eccErrorNotifierMem;
  uint32_t ProcessID;
  uint32_t SubProcessID;
  uint32_t encryptIv[RM_CHAN_CRYPTO_IV_WORDS];
  uint32_t decryptIv[RM_CHAN_CRYPTO_IV_WORDS];
  uint32_t hmacNonce[RM_CHAN_HMAC_NONCE_WORDS];
  uint32_t tpcConfigID; /* 570.144+ trailing field (+4 bytes, +8 with align) */
} rm_chan_alloc_params_t;

typedef struct {
  uint32_t engineType;
} rm_bind_params_t;

typedef struct {
  uint8_t bEnable;
  uint8_t bSkipSubmit;
} rm_schedule_params_t;

static constexpr uint32_t RM_MMU_FAULT_STRING_LEN         = 32U;
static constexpr uint32_t RM_MMU_FAULT_SHADER_VAS         = 7U;
static constexpr uint32_t RM_MMU_FAULT_INFO_PARAMS_SIZE   = 104U;

typedef struct {
  uint32_t addrHi;
  uint32_t addrLo;
  uint32_t faultType;
  char     faultString[RM_MMU_FAULT_STRING_LEN];
  uint32_t _pad0;
  uint64_t shaderProgramVA[RM_MMU_FAULT_SHADER_VAS];
} rm_get_mmu_fault_info_params_t;

_Static_assert(sizeof(rm_get_mmu_fault_info_params_t) == RM_MMU_FAULT_INFO_PARAMS_SIZE,
               "NV906F_CTRL_CMD_GET_MMU_FAULT_INFO_PARAMS size mismatch");

typedef struct {
  uint32_t workSubmitToken;
} rm_work_submit_token_params_t;

typedef struct {
  uint32_t size;
} rm_ce_mthdbuf_size_params_t;

typedef struct {
  uint32_t size;
  uint32_t alignment;
} rm_gr_ctxbuf_info_t;

typedef struct {
  rm_gr_ctxbuf_info_t engine[NV0080_CTX_ID_COUNT];
} rm_gr_engine_ctxbufs_t;

typedef struct {
  rm_gr_engine_ctxbufs_t engineContextBuffersInfo[NV2080_CTRL_INTERNAL_GR_MAX_ENGINES];
} rm_kgr_ctxbuf_info_params_t;

_Static_assert(sizeof(rm_kgr_ctxbuf_info_params_t) == RM_KGR_CTXBUF_INFO_SIZE_570,
               "KGR_GET_CONTEXT_BUFFERS_INFO 570.144 size mismatch");

typedef struct {
  uint32_t widthAlignPixels;
  uint32_t heightAlignPixels;
  uint32_t pixelSquaresByAliquots;
  uint32_t aliquotTotal;
  uint32_t zcullRegionByteMultiplier;
  uint32_t zcullRegionHeaderSize;
  uint32_t zcullSubregionHeaderSize;
  uint32_t subregionCount;
  uint32_t subregionWidthAlignPixels;
  uint32_t subregionHeightAlignPixels;
} rm_gr_zcull_info_params_t;

_Static_assert(sizeof(rm_gr_zcull_info_params_t) == RM_GR_ZCULL_INFO_PARAMS_SIZE,
               "NV2080_CTRL_GR_GET_ZCULL_INFO_PARAMS size mismatch");

typedef struct {
  uint64_t gpuPhysAddr;
  uint64_t gpuVirtAddr;
  uint64_t size;
  uint32_t physAttr;
  uint16_t bufferId;
  uint8_t  bInitialize;
  uint8_t  bNonmapped;
} rm_promote_ctx_buf_entry_t;

_Static_assert(sizeof(rm_promote_ctx_buf_entry_t) == RM_PROMOTE_CTX_ENTRY_SIZE,
               "PROMOTE_CTX_BUFFER_ENTRY size mismatch");

typedef struct {
  uint32_t engineType;
  uint32_t hClient;
  uint32_t ChID;
  uint32_t hChanClient;
  uint32_t hObject;
  uint32_t hVirtMemory;
  uint64_t virtAddress;
  uint64_t size;
  uint32_t entryCount;
  uint32_t _pad0;
  rm_promote_ctx_buf_entry_t promoteEntry[NV2080_PROMOTE_CTX_MAX_ENTRIES];
} rm_promote_ctx_params_t;

_Static_assert(sizeof(rm_promote_ctx_params_t) == RM_PROMOTE_CTX_PARAMS_SIZE,
               "PROMOTE_CTX_PARAMS size mismatch");

/* ---- Static Channel Pool, VA Reservations & Diagnostics ----------------- */

static constexpr uint64_t NV_CHAN_INST_SIZE          = 0x1000ULL;
static constexpr uint64_t NV_CHAN_USERD_SIZE         = 0x1000ULL;
static constexpr uint64_t NV_CHAN_GPFIFO_ENTRY_BYTES = 8ULL;
static constexpr uint64_t NV_CHAN_GPFIFO_BYTES       =
    (uint64_t)NV_CHAN_GPFIFO_NUM * NV_CHAN_GPFIFO_ENTRY_BYTES; /* 8 KiB */
/*
 * Coherent sysmem channel ring layout (exact 64 KiB = NV_CHAN_VA_STRIDE):
 *   [0x0000..0x2000) : 1024-entry GPFIFO ring (8 KiB)
 *   [0x2000..0xF000) : kernel helper pushbuffer ring (52 KiB = 13,312 dwords,
 *                      sizing >530 full submits so kpush never out-wraps GPFIFO)
 *   [0xF000..0x10000): coherent sysmem GPGet host-semaphore page (4 KiB),
 *                      replacing deprecated USERD.GPGet (removed in Blackwell
 *                      clca6f.h) and eliminating BAR2 MMIO reads on Ada too.
 */
static constexpr uint64_t NV_CHAN_KPUSH_BYTES        = 0xD000ULL; /* 52 KiB */
static constexpr uint32_t NV_CHAN_KPUSH_WORDS        =
    (uint32_t)(NV_CHAN_KPUSH_BYTES / (uint64_t)NV_DWORD_BYTES);   /* 13,312 dwords */
static constexpr uint32_t NV_CHAN_KPUSH_HALF_WORDS   = NV_CHAN_KPUSH_WORDS / 2U; /* 6,656 dwords */
static constexpr uint32_t NV_CHAN_KPUSH_HALVES       = 2U;
static constexpr uint64_t NV_CHAN_GPGET_SEM_BYTES    = 0x1000ULL; /* 4 KiB */
static constexpr uint64_t NV_CHAN_RING_BYTES         =
    NV_CHAN_GPFIFO_BYTES + NV_CHAN_KPUSH_BYTES + NV_CHAN_GPGET_SEM_BYTES;
_Static_assert(NV_CHAN_RING_BYTES <= NV_CHAN_VA_STRIDE,
               "Channel ring BO must fit within NV_CHAN_VA_STRIDE");
static constexpr uint32_t NV_CHAN_EXTRA_OBJS         = 8U;
static constexpr uint32_t NV_CHAN_HW_CHID_BASE       = 16U; /* clear of GSP reserved ChIDs */
static constexpr uint64_t NV_CHAN_MIN_VRAM_BYTES     = 0x100000ULL;
static constexpr uint32_t NV_RM_HANDLE_BASE          = 0xC1D00100U;
static constexpr uint32_t NV_CE_MTHDBUF_DEFAULT_SIZE = 0x10000U; /* 64 KiB fallback */

static constexpr uint64_t NV_GR_CTX_VA_WINDOW_MIN    = 0x10000000ULL; /* 256 MiB */
static constexpr uint64_t NV_GR_CTX_VA_DEFAULT_BASE  = 0x0000000040000000ULL; /* 1 GiB */
static constexpr uint64_t NV_GPU_VA_40BIT_LIMIT      = (1ULL << NV_GP_ENTRY_VA_BITS);

static constexpr int      GR_INIT_UNINIT             = 0;
static constexpr int      GR_INIT_BUSY               = 1;
static constexpr int      GR_INIT_READY              = 2;
static constexpr int      GR_INIT_FAILED             = -1;

static constexpr uint32_t NV_CHAN_ERR_LOG_LIMIT      = 8U;
static constexpr uint32_t NV_CHAN_GSP_DUMP_LIMIT     = 2U;

/* Diagnostic & fault BAR0 registers for timeout / hang dumps. */
static constexpr uint32_t NV_PFIFO_INTR_0            = 0x002100U;
static constexpr uint32_t NV_PGRAPH_INTR             = 0x400100U;
static constexpr uint32_t NV_PGRAPH_STATUS           = 0x400700U;
static constexpr uint32_t NV_VFN_MMU_FAULT_ADDR_LO   = 0xB83080U;
static constexpr uint32_t NV_VFN_MMU_FAULT_ADDR_HI   = 0xB83084U;
static constexpr uint32_t NV_VFN_MMU_FAULT_INST_LO   = 0xB83088U;
static constexpr uint32_t NV_VFN_MMU_FAULT_INST_HI   = 0xB8308CU;
static constexpr uint32_t NV_VFN_MMU_FAULT_INFO      = 0xB83090U;
static constexpr uint32_t NV_VFN_MMU_FAULT_STATUS    = 0xB83094U;

/* Blackwell GB202 GRCE mask (dev_ce.h): bits [9:0], reset 0x00F (LCE 0..3). */
static constexpr uint32_t NV_CE_GRCE_MASK            = 0x001040D8U;
static constexpr uint32_t NV_CE_GRCE_MASK_VALUE      = 0x000003FFU;
static constexpr uint32_t NV_PRI_POISON_MASK         = 0xFFF00000U;
static constexpr uint32_t NV_PRI_POISON_PREFIX       = 0xBAD00000U;
static constexpr uint32_t NV_COPY_ENGINE_HI_BASE     = 10U;

/*
 * Channel instance block (RAMIN) PDB & subcontext offsets (Volta..Blackwell):
 *   0x200..0x207: NV_RAMIN_PAGE_DIR_BASE_LO/HI
 *   0x208..0x20F: NV_RAMIN_ADR_LIMIT_LO/HI
 *   0x21C..0x21F: NV_RAMIN_ENABLE_ATS / PASID
 *   0x298..0x29F: NV_RAMIN_SC_PDB_VALID (64-bit subcontext valid bitmask)
 *   0x2A0..0x69F: 64 x 16-byte subcontext PDB descriptors (lo, hi, ats, rsvd)
 */
static constexpr uint64_t NV_RAMIN_PDB_OFF            = 0x0200ULL;
static constexpr uint64_t NV_RAMIN_ADR_LIMIT_OFF      = 0x0208ULL;
static constexpr uint64_t NV_RAMIN_ATS_OFF            = 0x021CULL;
static constexpr uint64_t NV_RAMIN_SC_PDB_VALID_OFF   = 0x0298ULL;
static constexpr uint64_t NV_RAMIN_SC_PDB_BASE_OFF    = 0x02A0ULL;
static constexpr uint32_t NV_RAMIN_SUBCTX_COUNT       = 64U;
static constexpr uint32_t NV_RAMIN_SUBCTX_DWORDS      = 4U;
static constexpr uint64_t NV_RAMIN_PDB_TARGET_VIDMEM  = 0ULL;
static constexpr uint32_t NV_RAMIN_PDB_TARGET_INVALID = 1U;
static constexpr uint64_t NV_RAMIN_PDB_TARGET_SYS_COH = 2ULL;
static constexpr uint64_t NV_RAMIN_PDB_VOL            = (1ULL << 2);
static constexpr uint64_t NV_RAMIN_PDB_USE_VER2_PT    = (1ULL << 10);
static constexpr uint64_t NV_RAMIN_PDB_BIG_PAGE_64K   = (1ULL << 11);
static constexpr uint64_t NV_RAMIN_PDB_ADDR_MASK      = ~0xFFFULL;
static constexpr uint64_t NV_VMM_VER2_VA_LIMIT        = (1ULL << 49) - 1ULL;
static constexpr uint64_t NV_VMM_VER3_VA_LIMIT        = (1ULL << 57) - 1ULL;

static constexpr uint32_t NV_DIAG_SENTINEL_NO_USERD  = 0xDEAD0000U;
static constexpr uint32_t NV_DIAG_SENTINEL_NO_PRAMIN = 0xDEAD0001U;
static constexpr uint32_t NV_DIAG_SEM_DUMP_COUNT     = 12U;
static constexpr uint32_t NV_DIAG_GP_TAIL_COUNT      = 8U;
static constexpr uint32_t NV_DIAG_GP_ACTIVE_COUNT    = 16U;
static constexpr uint32_t NV_DIAG_GP_LOOKBACK_MAX    = 6U;
static constexpr uint32_t NV_DIAG_GP_LOOKBACK_MIN    = 2U;
static constexpr uint32_t NV_DIAG_GP_PEEK_ENTRIES    = 8U;
static constexpr uint32_t NV_DIAG_GP_PEEK_DWORDS     = 12U;
static constexpr uint32_t NV_DIAG_PB_DUMP_DWORDS     = 24U;
static constexpr uint32_t NV_DIAG_KPUSH_TAIL_DWORDS  = 16U;

struct chan_slot {
  struct nv_channel ch;
  struct nv_gart_bo ring_bo;      /* GPFIFO (8K) + kpush (52K) + gpget_sem (4K) */
  struct nv_gart_bo mthd_bo;      /* CE fault method buffer (sysmem) */
  struct nv_gart_bo userd_sys_bo; /* fallback if VRAM disabled */
  struct nv_gart_bo inst_sys_bo;  /* fallback if VRAM disabled */
  volatile void *userd_va;
  uint64_t       userd_bar2_off;
  uint64_t       gpget_sem_phys;
  uint64_t       gpget_sem_gpu_va;
  volatile uint32_t *gpget_sem_cpu; /* coherent sysmem PBDMA GPGet tracker */
  uint32_t       gpfifo_get_cached; /* conservative cached GPGet */
  uint64_t       gp_put_total;      /* monotonic GPFIFO entries appended */
  uint64_t       gp_get_total;      /* monotonic GPFIFO entries consumed by PBDMA */
  uint32_t       done_sem_slot;     /* private 64-bit WFI completion semaphore slot */
  uint64_t       done_sem_gpu_va;   /* GPU VA in shared NV_SYNC_SEM_GPU_VA pool */
  uint64_t       done_sem_next;     /* next monotonic release value to emit */
  uint64_t       done_sem_seq;      /* latest submitted release value (0 if idle) */
  uint64_t       kpush_half_gp[NV_CHAN_KPUSH_HALVES];
  uint8_t        kpush_half_busy[NV_CHAN_KPUSH_HALVES];
  uint32_t       rm_extra_objs[NV_CHAN_EXTRA_OBJS];
  uint32_t       rm_extra_cnt;
  int            gr_promoted;
  uint64_t       gr_vas[NV_GR_MAX_CTXBUFS];
  uint64_t       gr_map_sizes[NV_GR_MAX_CTXBUFS];
  uint64_t       gr_local_pas[NV_GR_MAX_CTXBUFS];
  uint64_t       gr_local_sizes[NV_GR_MAX_CTXBUFS];
};

struct gr_ctxbuf_desc {
  uint32_t size;
  uint64_t alloc_size;
  uint32_t buffer_id;
  uint8_t  page_shift;
  uint8_t  align_shift;
  uint8_t  global;
  uint8_t  init;
  uint8_t  ro;
};

struct fifo_dev_cache_entry {
  uint32_t nv2080_engine_type;
  uint32_t runlist;
};

static struct chan_slot g_chans[NV_CHAN_MAX];
static spinlock_t g_chan_lock;
static uint32_t g_next_rm_handle = NV_RM_HANDLE_BASE;
static uint32_t g_ce_mthdbuf_size = NV_CE_MTHDBUF_DEFAULT_SIZE;
static uint32_t g_default_ce_engine = NV2080_ENGINE_TYPE_COPY0;
static uint32_t g_gr_ce_engine = NV2080_ENGINE_TYPE_COPY0;
static uint32_t g_nvenc_engine_count = 0U;

uint32_t nv_chan_nvenc_count(void) {
  return __atomic_load_n(&g_nvenc_engine_count, __ATOMIC_ACQUIRE);
}
static int g_chan_subsys_init = 0;
static rm_fifo_dev_info_table_params_t g_fifo_dev_info;
static struct fifo_dev_cache_entry g_fifo_devs[NV_FIFO_DEV_CACHE_MAX];
static uint32_t g_fifo_dev_nr = 0;
static int g_nv_gart_l2_cached = 0;

int nv_gart_l2_cached_enabled(void) {
  return __atomic_load_n(&g_nv_gart_l2_cached, __ATOMIC_ACQUIRE);
}

void nv_gart_l2_cached_set(int enable) {
  __atomic_store_n(&g_nv_gart_l2_cached, enable ? 1 : 0, __ATOMIC_RELEASE);
}

static struct gr_ctxbuf_desc g_gr_ctxbufs[NV_GR_MAX_CTXBUFS];
static uint32_t g_gr_ctxbuf_nr = 0;
static uint64_t g_gr_global_pas[NV_GR_MAX_CTXBUFS];
static volatile int g_gr_init_state = GR_INIT_UNINIT;
static volatile int g_promote_busy = 0;
static rm_kgr_ctxbuf_info_params_t g_kgr_info_buf;
static volatile int g_kgr_info_valid = 0;
static rm_promote_ctx_params_t g_promote_par_buf;

static struct nv_zcull_info g_zcull_cache;
static volatile int g_zcull_state = GR_INIT_UNINIT;

static volatile uint64_t g_chan_submit_cnt = 0;
static volatile uint64_t g_chan_gpfifo_waits = 0;
static volatile uint64_t g_chan_gpfifo_wait_ns = 0;
static volatile uint64_t g_chan_kick_ns = 0;

void nv_chan_get_stats(struct nv_chan_stats *out) {
  if (!out) return;
  out->submit_cnt = __atomic_load_n(&g_chan_submit_cnt, __ATOMIC_RELAXED);
  out->gpfifo_waits = __atomic_load_n(&g_chan_gpfifo_waits, __ATOMIC_RELAXED);
  out->gpfifo_wait_ns = __atomic_load_n(&g_chan_gpfifo_wait_ns, __ATOMIC_RELAXED);
  out->kick_ns = __atomic_load_n(&g_chan_kick_ns, __ATOMIC_RELAXED);
}

/*
 * Snapshot a channel's private 64-bit WFI completion semaphore (slot, latest
 * submitted sequence) under g_chan_lock for synchronous VM_BIND(OP_UNMAP)
 * draining. Returns 0 when valid (seq_out == 0 means no user pushbuffers have
 * been submitted on this channel yet) or -EINVAL if inactive.
 */
int nv_chan_get_done_sem(struct nv_channel *ch, uint32_t *slot_out,
                         uint64_t *seq_out) {
  if (slot_out) *slot_out = 0U;
  if (seq_out) *seq_out = 0ULL;
  if (!ch)
    return -EINVAL;
  struct chan_slot *cs = (struct chan_slot *)ch;
  uint64_t fl = spinlock_acquire_irqsave(&g_chan_lock);
  if (!ch->used) {
    spinlock_release_irqrestore(&g_chan_lock, fl);
    return -EINVAL;
  }
  uint32_t slot = cs->done_sem_slot;
  uint64_t seq = cs->done_sem_seq;
  spinlock_release_irqrestore(&g_chan_lock, fl);
  if (slot_out) *slot_out = slot;
  if (seq_out) *seq_out = seq;
  return 0;
}

static void chan_zero(void *dst, uint64_t len) {
  uint8_t *b = (uint8_t *)dst;
  for (uint64_t i = 0; i < len; i++) b[i] = 0;
}

static uint32_t alloc_rm_handle(void) {
  return __atomic_add_fetch(&g_next_rm_handle, 1, __ATOMIC_RELAXED);
}

static inline int chan_is_blackwell(const struct nv_hw_info *hw) {
  return hw && nv_arch_is_blackwell(hw->arch);
}

static inline int chan_is_gb20x(const struct nv_hw_info *hw) {
  return hw && hw->arch >= NV_ARCH_BLACKWELL;
}

/* Parse decimal major version from hw->fw_ver (e.g. "570.144" -> 570). */
static inline int gsp_is_r570(const struct nv_hw_info *hw) {
  if (!hw) return 0;
  uint32_t major = 0;
  for (uint32_t i = 0; i < NV_FW_VER_LEN; i++) {
    char ch = hw->fw_ver[i];
    if (ch < '0' || ch > '9') break;
    major = major * 10U + (uint32_t)(ch - '0');
  }
  return major >= NV_GSP_R570_MAJOR_MIN;
}

/* Translate RM_ENGINE_TYPE (from FIFO_GET_DEVICE_INFO_TABLE) to NV2080_ENGINE_TYPE. */
static inline uint32_t xlat_rm_engine_type(uint32_t rmid) {
  if (rmid >= RM_ENGINE_TYPE_COPY10 && rmid <= RM_ENGINE_TYPE_COPY19)
    return NV2080_ENGINE_TYPE_COPY10 + (rmid - RM_ENGINE_TYPE_COPY10);
  return rmid;
}

static inline int nv2080_copy_engine_inst(uint32_t eng) {
  if (eng >= NV2080_ENGINE_TYPE_COPY0 && eng <= NV2080_ENGINE_TYPE_COPY9)
    return (int)(eng - NV2080_ENGINE_TYPE_COPY0);
  if (eng >= NV2080_ENGINE_TYPE_COPY10 && eng <= NV2080_ENGINE_TYPE_COPY19)
    return (int)(NV_COPY_ENGINE_HI_BASE + (eng - NV2080_ENGINE_TYPE_COPY10));
  return -1;
}

static inline int is_nv2080_copy_engine(uint32_t eng) {
  return nv2080_copy_engine_inst(eng) >= 0;
}

/*
 * Pre-populate a channel's RAMIN instance block PDB & subcontext array
 * (matching Linux gv100_vmm_join + OpenRM kgmmuInstBlkPageDirBaseGet_GV100)
 * before sending NV_CHANNEL_ALLOC to GSP-RM.
 */
static void chan_join_inst_block(const struct nv_vmm *vmm, uint64_t inst_phys,
                                 int inst_sysmem) {
  if (!vmm || !vmm->pdb_phys || !inst_phys)
    return;

  uint64_t target = vmm->pdb_sysmem
                        ? (NV_RAMIN_PDB_TARGET_SYS_COH | NV_RAMIN_PDB_VOL)
                        : NV_RAMIN_PDB_TARGET_VIDMEM;
  /* Legacy/base PDB at 0x200 sets USE_VER2_PT on VER2 only; subctx 0 at 0x2A0
   * always sets USE_VER2_PT | BIG_PAGE_64K per kgmmuInstBlkPageDirBaseGet_GV100. */
  uint64_t base_pdb = (vmm->pdb_phys & NV_RAMIN_PDB_ADDR_MASK) |
                      target | NV_RAMIN_PDB_BIG_PAGE_64K;
  if (vmm->mmu_ver == NV_MMU_VER2)
    base_pdb |= NV_RAMIN_PDB_USE_VER2_PT;
  uint64_t sc0_pdb = base_pdb | NV_RAMIN_PDB_USE_VER2_PT;
  uint64_t va_limit = (vmm->mmu_ver == NV_MMU_VER3)
                          ? NV_VMM_VER3_VA_LIMIT
                          : NV_VMM_VER2_VA_LIMIT;

  uint64_t hdr[2] = { base_pdb, va_limit };
  uint32_t ats_val = 0U;
  uint64_t sc_valid = 1ULL;
  uint32_t sc_tbl[NV_RAMIN_SUBCTX_COUNT * NV_RAMIN_SUBCTX_DWORDS];

  sc_tbl[0] = (uint32_t)(sc0_pdb & NV_U32_MASK);
  sc_tbl[1] = (uint32_t)(sc0_pdb >> NV_HI32_SHIFT);
  sc_tbl[2] = 0U;
  sc_tbl[3] = 0U;
  for (uint32_t i = 1U; i < NV_RAMIN_SUBCTX_COUNT; i++) {
    uint32_t base = i * NV_RAMIN_SUBCTX_DWORDS;
    sc_tbl[base + 0U] = NV_RAMIN_PDB_TARGET_INVALID;
    sc_tbl[base + 1U] = NV_RAMIN_PDB_TARGET_INVALID;
    sc_tbl[base + 2U] = 0U;
    sc_tbl[base + 3U] = 0U;
  }

  if (inst_sysmem) {
    uint8_t *p = (uint8_t *)phys_to_virt(inst_phys);
    *(volatile uint64_t *)(p + NV_RAMIN_PDB_OFF) = hdr[0];
    *(volatile uint64_t *)(p + NV_RAMIN_ADR_LIMIT_OFF) = hdr[1];
    *(volatile uint32_t *)(p + NV_RAMIN_ATS_OFF) = ats_val;
    *(volatile uint64_t *)(p + NV_RAMIN_SC_PDB_VALID_OFF) = sc_valid;
    volatile uint32_t *dst = (volatile uint32_t *)(p + NV_RAMIN_SC_PDB_BASE_OFF);
    for (uint32_t i = 0; i < NV_RAMIN_SUBCTX_COUNT * NV_RAMIN_SUBCTX_DWORDS; i++)
      dst[i] = sc_tbl[i];
    __asm__ volatile("sfence" ::: "memory");
  } else {
    uint64_t rb = 0;
    nv_pramin_write(inst_phys + NV_RAMIN_PDB_OFF, hdr, (uint32_t)sizeof(hdr));
    nv_pramin_write(inst_phys + NV_RAMIN_ATS_OFF, &ats_val, (uint32_t)sizeof(ats_val));
    nv_pramin_write(inst_phys + NV_RAMIN_SC_PDB_VALID_OFF, &sc_valid,
                    (uint32_t)sizeof(sc_valid));
    nv_pramin_write(inst_phys + NV_RAMIN_SC_PDB_BASE_OFF, sc_tbl,
                    (uint32_t)sizeof(sc_tbl));
    nv_pramin_read(inst_phys + NV_RAMIN_PDB_OFF, &rb, (uint32_t)sizeof(rb));
  }
}

static inline uint32_t default_gpfifo_class(const struct nv_hw_info *hw) {
  if (hw && hw->gpfifo_class) return hw->gpfifo_class;
  if (chan_is_gb20x(hw)) return BLACKWELL_CHANNEL_GPFIFO_B;
  if (chan_is_blackwell(hw)) return BLACKWELL_CHANNEL_GPFIFO_A;
  return AMPERE_CHANNEL_GPFIFO_A;
}

static inline uint32_t default_gr_class(const struct nv_hw_info *hw) {
  if (hw && hw->gr_class) return hw->gr_class;
  if (chan_is_gb20x(hw)) return BLACKWELL_B;
  if (chan_is_blackwell(hw)) return BLACKWELL_A;
  return ADA_A;
}

static inline uint32_t default_ce_class(const struct nv_hw_info *hw) {
  if (hw && hw->ce_class) return hw->ce_class;
  if (chan_is_gb20x(hw)) return BLACKWELL_DMA_COPY_B;
  if (chan_is_blackwell(hw)) return BLACKWELL_DMA_COPY_A;
  return AMPERE_DMA_COPY_B;
}

/* Emit a GP-FIFO method packet header (SEC_OP_INC_METHOD = 1). */
static inline uint32_t push_hdr_inc(uint32_t subc, uint32_t mthd, uint32_t count) {
  return (NV_PUSH_SEC_OP_INC_METHOD << NV_PUSH_SEC_OP_SHIFT) |
         ((count & NV_PUSH_COUNT_MASK) << NV_PUSH_COUNT_SHIFT) |
         ((subc & NV_PUSH_SUBCH_MASK) << NV_PUSH_SUBCH_SHIFT) |
         ((mthd >> NV_DWORD_SHIFT) & NV_PUSH_METHOD_MASK);
}

/* ---- Subsystem Initialization ------------------------------------------- */
static ylock_t g_vaspace_lock;
static volatile int g_vaspace_lock_inited = 0;

int nv_chan_init_subsystem(void) {
  if (!__atomic_exchange_n(&g_vaspace_lock_inited, 1, __ATOMIC_ACQ_REL))
    ylock_init(&g_vaspace_lock);
  if (__atomic_load_n(&g_chan_subsys_init, __ATOMIC_ACQUIRE))
    return 0;

  const struct nv_hw_info *hw = nv_get_hw_info();
  if (hw && hw->gsp_ready && hw->internal_client && hw->internal_subdevice) {
    rm_ce_mthdbuf_size_params_t p;
    chan_zero(&p, sizeof(p));
    if (nv_gsp_rm_ctrl(hw->internal_client, hw->internal_subdevice,
                       NV2080_CTRL_CMD_CE_GET_FAULT_METHOD_BUFFER_SIZE,
                       &p, sizeof(p)) == 0 && p.size >= (uint32_t)NV_PAGE_4K) {
      g_ce_mthdbuf_size = (p.size + NV_PAGE_4K_MASK32) & ~NV_PAGE_4K_MASK32;
    }

    /*
     * Paginate NV2080_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE (32 entries/page)
     * using baseIndex / bMore so GPUs with >32 engine entries (e.g. Blackwell
     * GB202 with COPY10+ / NVENC / NVJPEG / OFA) do not lose high engines.
     */
    g_fifo_dev_nr = 0;
    uint32_t base_idx = 0;
    for (uint32_t page = 0;
         page < NV_FIFO_DEV_MAX_PAGES && g_fifo_dev_nr < NV_FIFO_DEV_CACHE_MAX;
         page++) {
      chan_zero(&g_fifo_dev_info, sizeof(g_fifo_dev_info));
      g_fifo_dev_info.baseIndex = base_idx;
      if (nv_gsp_rm_ctrl(hw->internal_client, hw->internal_subdevice,
                         NV2080_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE,
                         &g_fifo_dev_info, sizeof(g_fifo_dev_info)) != 0 ||
          g_fifo_dev_info.numEntries == 0)
        break;
      uint32_t n = g_fifo_dev_info.numEntries;
      if (n > NV2080_FIFO_DEV_INFO_MAX_ENTRIES)
        n = NV2080_FIFO_DEV_INFO_MAX_ENTRIES;
      for (uint32_t i = 0; i < n && g_fifo_dev_nr < NV_FIFO_DEV_CACHE_MAX; i++) {
        uint32_t rmid = g_fifo_dev_info.entries[i].engineData[NV2080_ENGINE_INFO_RM_ENGINE_TYPE];
        uint32_t rl = g_fifo_dev_info.entries[i].engineData[NV2080_ENGINE_INFO_RUNLIST];
        if (rmid >= RM_ENGINE_TYPE_NVENC0 && rmid <= RM_ENGINE_TYPE_NVENC3)
          g_nvenc_engine_count++;
        g_fifo_devs[g_fifo_dev_nr].nv2080_engine_type = xlat_rm_engine_type(rmid);
        g_fifo_devs[g_fifo_dev_nr].runlist = rl;
        g_fifo_dev_nr++;
      }
      if (!g_fifo_dev_info.bMore)
        break;
      base_idx += n;
    }

    if (g_fifo_dev_nr > 0) {
      uint32_t gr_runlist = NV_RUNLIST_INVALID;
      for (uint32_t i = 0; i < g_fifo_dev_nr; i++) {
        if (g_fifo_devs[i].nv2080_engine_type == NV2080_ENGINE_TYPE_GRAPHICS) {
          gr_runlist = g_fifo_devs[i].runlist;
          break;
        }
      }

      /*
       * On Blackwell GB20x (gb202_ce_grce_mask / r535_fifo_runl_ctor), LCE 0..3
       * are GRCEs (NV_CE_GRCE_MASK = 0x00F). Only the GRCE paired with GR0 on
       * gr_runlist has a shared PCE; lone GRCEs on separate runlists (COPY1..3)
       * have no async PCEs and must be skipped so async CE picks LCE 4+ (COPY4).
       */
      uint32_t grce_mask = 0U;
      if (chan_is_gb20x(hw)) {
        uint32_t raw_grce = nv_rd32(NV_CE_GRCE_MASK);
        if ((raw_grce & NV_PRI_POISON_MASK) != NV_PRI_POISON_PREFIX)
          grce_mask = raw_grce & NV_CE_GRCE_MASK_VALUE;
      }

      uint32_t first_ce = 0;
      uint32_t async_ce = 0;
      uint32_t gr_ce = 0;
      for (uint32_t i = 0; i < g_fifo_dev_nr; i++) {
        uint32_t eng = g_fifo_devs[i].nv2080_engine_type;
        uint32_t rl = g_fifo_devs[i].runlist;
        int ce_inst = nv2080_copy_engine_inst(eng);
        if (ce_inst >= 0) {
          int is_lone_grce = (ce_inst < (int)NV_U32_BITS) &&
                             ((grce_mask & (1U << (uint32_t)ce_inst)) != 0U) &&
                             (rl != gr_runlist);
          if (is_lone_grce)
            continue;
          if (!first_ce) first_ce = eng;
          if (!async_ce && rl != gr_runlist) async_ce = eng;
          if (!gr_ce && rl == gr_runlist) gr_ce = eng;
        }
      }
      if (async_ce) g_default_ce_engine = async_ce;
      else if (first_ce) g_default_ce_engine = first_ce;
      if (gr_ce) g_gr_ce_engine = gr_ce;
      else if (first_ce) g_gr_ce_engine = first_ce;

      uart_puts("[NV CHAN] init devs="); print_int((int)g_fifo_dev_nr);
      uart_puts(" gr_rl="); print_int((int)gr_runlist);
      uart_puts(" grce_mask=0x"); uart_print_hex(grce_mask);
      uart_puts(" def_ce="); print_int((int)g_default_ce_engine);
      uart_puts(" gr_ce="); print_int((int)g_gr_ce_engine);
      uart_puts(" nvenc="); print_int((int)g_nvenc_engine_count);
      uart_puts(" mthdbuf=0x"); uart_print_hex(g_ce_mthdbuf_size);
      uart_puts("\n");
    }
  }
  __atomic_store_n(&g_chan_subsys_init, 1, __ATOMIC_RELEASE);
  nv_drm_register_hbrdp();
  return 0;
}

static volatile int g_kgr_busy = 0;

static int fetch_kgr_ctxbuf_info_locked(const struct nv_hw_info *hw) {
  if (__atomic_load_n(&g_kgr_info_valid, __ATOMIC_ACQUIRE))
    return 0;
  while (__atomic_exchange_n(&g_kgr_busy, 1, __ATOMIC_ACQUIRE))
    __asm__ volatile("pause");
  if (__atomic_load_n(&g_kgr_info_valid, __ATOMIC_ACQUIRE)) {
    __atomic_store_n(&g_kgr_busy, 0, __ATOMIC_RELEASE);
    return 0;
  }
  chan_zero(&g_kgr_info_buf, sizeof(g_kgr_info_buf));
  uint32_t kgr_sz = gsp_is_r570(hw)
                        ? (uint32_t)sizeof(g_kgr_info_buf)
                        : RM_KGR_CTXBUF_INFO_SIZE_535;
  int rc = nv_gsp_rm_ctrl(hw->internal_client, hw->internal_subdevice,
                          NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO,
                          &g_kgr_info_buf, kgr_sz);
  if (rc != 0) {
    uint32_t alt_sz = (kgr_sz == RM_KGR_CTXBUF_INFO_SIZE_570)
                          ? RM_KGR_CTXBUF_INFO_SIZE_535
                          : RM_KGR_CTXBUF_INFO_SIZE_570;
    chan_zero(&g_kgr_info_buf, sizeof(g_kgr_info_buf));
    rc = nv_gsp_rm_ctrl(hw->internal_client, hw->internal_subdevice,
                        NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO,
                        &g_kgr_info_buf, alt_sz);
  }
  if (rc == 0)
    __atomic_store_n(&g_kgr_info_valid, 1, __ATOMIC_RELEASE);
  __atomic_store_n(&g_kgr_busy, 0, __ATOMIC_RELEASE);
  return rc;
}

/*
 * Query and cache live ZCULL geometry from GSP-RM (matches Linux r570_gr.c):
 * NV2080_CTRL_CMD_GR_GET_ZCULL_INFO populates tile/aliquot/subregion metrics
 * and KGR_GET_CONTEXT_BUFFERS_INFO slot 0x08 provides ctxsw_size / ctxsw_align.
 */
int nv_chan_get_zcull_info(struct nv_zcull_info *out) {
  if (!out) return -EINVAL;
  int st = __atomic_load_n(&g_zcull_state, __ATOMIC_ACQUIRE);
  if (st == GR_INIT_READY) {
    *out = g_zcull_cache;
    return 0;
  }
  if (st == GR_INIT_FAILED)
    return -ENODEV;

  if (__atomic_compare_exchange_n(&g_zcull_state, &st, GR_INIT_BUSY, 0,
                                  __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    const struct nv_hw_info *hw = nv_get_hw_info();
    if (!hw || !hw->gsp_ready || !hw->internal_client || !hw->internal_subdevice) {
      __atomic_store_n(&g_zcull_state, GR_INIT_FAILED, __ATOMIC_RELEASE);
      return -ENODEV;
    }

    rm_gr_zcull_info_params_t zp;
    chan_zero(&zp, sizeof(zp));
    int rc = nv_gsp_rm_ctrl(hw->internal_client, hw->internal_subdevice,
                            NV2080_CTRL_CMD_GR_GET_ZCULL_INFO,
                            &zp, sizeof(zp));
    if (rc != 0 || zp.widthAlignPixels == 0 || zp.heightAlignPixels == 0) {
      __atomic_store_n(&g_zcull_state, GR_INIT_FAILED, __ATOMIC_RELEASE);
      return rc ? rc : -ENODEV;
    }

    struct nv_zcull_info info;
    chan_zero(&info, sizeof(info));
    info.width_align_pixels = zp.widthAlignPixels;
    info.height_align_pixels = zp.heightAlignPixels;
    info.pixel_squares_by_aliquots = zp.pixelSquaresByAliquots;
    info.aliquot_total = zp.aliquotTotal;
    info.zcull_region_byte_multiplier = zp.zcullRegionByteMultiplier;
    info.zcull_region_header_size = zp.zcullRegionHeaderSize;
    info.zcull_subregion_header_size = zp.zcullSubregionHeaderSize;
    info.subregion_count = zp.subregionCount;
    info.subregion_width_align_pixels = zp.subregionWidthAlignPixels;
    info.subregion_height_align_pixels = zp.subregionHeightAlignPixels;

    if (fetch_kgr_ctxbuf_info_locked(hw) == 0) {
      rm_gr_ctxbuf_info_t zc =
          g_kgr_info_buf.engineContextBuffersInfo[0].engine[NV0080_CTX_ID_GRAPHICS_ZCULL];
      info.ctxsw_size = zc.size;
      info.ctxsw_align = zc.alignment;
    }

    g_zcull_cache = info;
    __atomic_store_n(&g_zcull_state, GR_INIT_READY, __ATOMIC_RELEASE);
    *out = g_zcull_cache;
    return 0;
  }

  while ((st = __atomic_load_n(&g_zcull_state, __ATOMIC_ACQUIRE)) == GR_INIT_BUSY)
    __asm__ volatile("pause");
  if (st == GR_INIT_READY) {
    *out = g_zcull_cache;
    return 0;
  }
  return -ENODEV;
}

/* Bind an nv_vmm to an external GSP-RM VASpace (client/device/subdev/0x90F1). */
static int ensure_vmm_rm_vaspace(struct nv_vmm *vmm) {
  if (!vmm) return -EINVAL;
  if (__atomic_load_n(&vmm->rm_vaspace_handle, __ATOMIC_ACQUIRE) != 0)
    return 0;

  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->gsp_ready) return -ENODEV;

  ylock_acquire(&g_vaspace_lock);
  if (__atomic_load_n(&vmm->rm_vaspace_handle, __ATOMIC_RELAXED) != 0) {
    ylock_release(&g_vaspace_lock);
    return 0;
  }

  uint32_t hClient = alloc_rm_handle();
  rm_nv0000_alloc_params_t cpar;
  chan_zero(&cpar, sizeof(cpar));
  cpar.hClient = hClient;
  cpar.processID = RM_CLIENT_KERNEL_PID; /* ~0U per OpenRM r535/r570 client_ctor */
  uint32_t cpar_sz = gsp_is_r570(hw)
                         ? (uint32_t)sizeof(cpar)
                         : RM_NV0000_ALLOC_PARAMS_SIZE_535;
  const char *fail_step = 0;
  int rc = nv_gsp_rm_alloc(hClient, hClient, hClient, NV01_ROOT, &cpar, cpar_sz);
  if (rc != 0) { fail_step = "NV01_ROOT"; goto log_fail; }

  uint32_t hDevice = alloc_rm_handle();
  rm_nv0080_alloc_params_t dpar;
  chan_zero(&dpar, sizeof(dpar));
  dpar.hClientShare = hClient;
  rc = nv_gsp_rm_alloc(hClient, hClient, hDevice, NV01_DEVICE_0, &dpar, sizeof(dpar));
  if (rc != 0) {
    nv_gsp_rm_free(hClient, 0, hClient);
    fail_step = "NV01_DEVICE_0";
    goto log_fail;
  }

  uint32_t hSubdev = alloc_rm_handle();
  rm_nv2080_alloc_params_t spar;
  chan_zero(&spar, sizeof(spar));
  rc = nv_gsp_rm_alloc(hClient, hDevice, hSubdev, NV20_SUBDEVICE_0, &spar, sizeof(spar));
  if (rc != 0) {
    nv_gsp_rm_free(hClient, hClient, hDevice);
    nv_gsp_rm_free(hClient, 0, hClient);
    fail_step = "NV20_SUBDEVICE_0";
    goto log_fail;
  }

  uint32_t hVas = alloc_rm_handle();
  rm_vaspace_alloc_params_t vpar;
  chan_zero(&vpar, sizeof(vpar));
  vpar.index = NV_VASPACE_ALLOC_INDEX_GPU_NEW;
  vpar.flags = NV_VASPACE_ALLOC_FLAG_EXT_OWNED;
  rc = nv_gsp_rm_alloc(hClient, hDevice, hVas, FERMI_VASPACE_A, &vpar, sizeof(vpar));
  if (rc != 0) {
    nv_gsp_rm_free(hClient, hDevice, hSubdev);
    nv_gsp_rm_free(hClient, hClient, hDevice);
    nv_gsp_rm_free(hClient, 0, hClient);
    fail_step = "FERMI_VASPACE_A";
    goto log_fail;
  }

  rm_set_page_dir_params_t spd;
  chan_zero(&spd, sizeof(spd));
  spd.physAddress = vmm->pdb_phys;
  /* MMU VER3 root is 1-bit PD4 (2 entries); MMU VER2 root is 2-bit PD3 (4 entries). */
  spd.numEntries = (vmm->mmu_ver == NV_MMU_VER3) ? NV_PD4_NUM_ENTRIES : NV_PD3_NUM_ENTRIES;
  spd.flags = vmm->pdb_sysmem ? RM_SET_PD_FLAG_SYSMEM_COH : RM_SET_PD_FLAG_VIDMEM;
  spd.hVASpace = hVas;
  rc = nv_gsp_rm_ctrl(hClient, hDevice, NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY,
                      &spd, sizeof(spd));
  if (rc != 0) {
    nv_gsp_rm_free(hClient, hDevice, hVas);
    nv_gsp_rm_free(hClient, hDevice, hSubdev);
    nv_gsp_rm_free(hClient, hClient, hDevice);
    nv_gsp_rm_free(hClient, 0, hClient);
    fail_step = "SET_PAGE_DIRECTORY";
    goto log_fail;
  }

  vmm->rm_client = hClient;
  vmm->rm_device = hDevice;
  vmm->rm_subdevice = hSubdev;
  __atomic_store_n(&vmm->rm_vaspace_handle, hVas, __ATOMIC_RELEASE);
  ylock_release(&g_vaspace_lock);
  return 0;

log_fail:
  {
    static uint32_t vas_fail_cnt = 0;
    if (vas_fail_cnt++ < NV_CHAN_ERR_LOG_LIMIT) {
      uart_puts("[NV CHAN] ensure_vmm_rm_vaspace FAIL step=");
      uart_puts(fail_step ? fail_step : "?");
      uart_puts(" rc="); print_int(rc);
      uart_puts(" pdb=0x"); uart_print_hex(vmm->pdb_phys);
      uart_puts("\n");
      if (vas_fail_cnt <= NV_CHAN_GSP_DUMP_LIMIT) nv_gsp_dump_logs();
    }
  }
  ylock_release(&g_vaspace_lock);
  return rc;
}

/* ---- GR Golden Context & Channel Promotion (r535_gr.c / 570.144) -------- */

static uint8_t pow2_ceil_shift(uint32_t v) {
  if (v <= 1U) return 0;
  return (uint8_t)(NV_U32_BITS - (uint32_t)__builtin_clz(v - 1U));
}

/*
 * Bump-allocate GPU VA space for GR context buffers inside the kernel-managed
 * window (defaulting to 1 GiB, above channel/semaphore reservations and capped
 * below the 40-bit / 1 TiB hardware VA limit).
 */
static uint64_t vmm_alloc_ctx_va(struct nv_vmm *vmm, uint64_t align_bytes,
                                 uint64_t map_size) {
  uint64_t fl = spinlock_acquire_irqsave(&g_chan_lock);
  if (vmm->gr_va_next == 0) {
    if (vmm->kernel_managed_size >= NV_GR_CTX_VA_WINDOW_MIN &&
        vmm->kernel_managed_addr >= NV_GR_CTX_VA_DEFAULT_BASE &&
        vmm->kernel_managed_addr + NV_GR_CTX_VA_WINDOW_MIN <= NV_GPU_VA_40BIT_LIMIT) {
      vmm->gr_va_next = vmm->kernel_managed_addr;
    } else {
      vmm->gr_va_next = NV_GR_CTX_VA_DEFAULT_BASE;
    }
  }
  uint64_t va = (vmm->gr_va_next + align_bytes - 1ULL) & ~(align_bytes - 1ULL);
  uint64_t end = va + map_size;
  if (end <= NV_GPU_VA_40BIT_LIMIT)
    vmm->gr_va_next = end;
  else
    va = 0;
  spinlock_release_irqrestore(&g_chan_lock, fl);
  return va;
}

static int alloc_rm_gpfifo_channel(const struct nv_hw_info *hw,
                                   uint32_t rm_client, uint32_t rm_device,
                                   uint32_t rm_vaspace, uint32_t hChan,
                                   uint32_t eng_type, int priv, uint64_t gp_va,
                                   uint32_t gp_entries, uint64_t inst_phys,
                                   uint64_t inst_size, int inst_sys,
                                   uint64_t userd_phys, int userd_sys,
                                   uint64_t mthdbuf_phys,
                                   uint32_t *gp_cls_out) {
  uint32_t gp_cls = default_gpfifo_class(hw);
  rm_chan_alloc_params_t chpar;
  chan_zero(&chpar, sizeof(chpar));
  chpar.gpFifoOffset = gp_va;
  chpar.gpFifoEntries = gp_entries;
  /* Let GSP-RM allocate any free ChID >= KFIFO_NUM_GSP_RESERVED_CHANNELS
   * (setting PAGE_FIXED=1 with page=0 forces ChID=0 and fails with 0x51).
   * Golden GR channel sets PRIVILEGED_CHANNEL_TRUE (bit 5) so RM permits
   * initializing shared global GR context buffers during PROMOTE_CTX. */
  chpar.flags = priv ? RM_CHAN_FLAG_PRIVILEGED : 0U;
  chpar.hVASpace = rm_vaspace;
  chpar.engineType = eng_type;

  chpar.instanceMem.base = inst_phys;
  chpar.instanceMem.size = inst_size;
  chpar.instanceMem.addressSpace = inst_sys ? RM_MEM_ADDR_SPACE_SYSMEM : RM_MEM_ADDR_SPACE_VIDMEM;
  chpar.instanceMem.cacheAttrib = inst_sys ? RM_MEM_CACHE_CACHED : RM_MEM_CACHE_UNCACHED;

  chpar.userdMem.base = userd_phys;
  chpar.userdMem.size = RM_CHAN_USERD_HW_SIZE;
  chpar.userdMem.addressSpace = userd_sys ? RM_MEM_ADDR_SPACE_SYSMEM : RM_MEM_ADDR_SPACE_VIDMEM;
  chpar.userdMem.cacheAttrib = userd_sys ? RM_MEM_CACHE_CACHED : RM_MEM_CACHE_UNCACHED;

  chpar.ramfcMem.base = inst_phys;
  chpar.ramfcMem.size = RM_CHAN_RAMFC_HW_SIZE;
  chpar.ramfcMem.addressSpace = chpar.instanceMem.addressSpace;
  chpar.ramfcMem.cacheAttrib = chpar.instanceMem.cacheAttrib;

  chpar.mthdbufMem.base = mthdbuf_phys;
  chpar.mthdbufMem.size = g_ce_mthdbuf_size;
  chpar.mthdbufMem.addressSpace = RM_MEM_ADDR_SPACE_SYSMEM;
  chpar.mthdbufMem.cacheAttrib = RM_MEM_CACHE_CACHED;

  chpar.internalFlags = (priv ? RM_CHAN_IFLAG_PRIV_ADMIN : RM_CHAN_IFLAG_PRIV_USER) |
                        RM_CHAN_IFLAG_ERROR_NONE | RM_CHAN_IFLAG_ECC_ERROR_NONE;

  uint32_t chpar_sz = gsp_is_r570(hw)
                          ? (uint32_t)sizeof(chpar)
                          : (uint32_t)(sizeof(chpar) - RM_CHAN_ALLOC_PARAMS_535_TRIM);
  if (gp_cls_out) *gp_cls_out = gp_cls;
  int rc = nv_gsp_rm_alloc(rm_client, rm_device, hChan, gp_cls, &chpar, chpar_sz);
  if (rc != 0) {
    const uint32_t fallbacks[] = {
      BLACKWELL_CHANNEL_GPFIFO_B,
      BLACKWELL_CHANNEL_GPFIFO_A,
      HOPPER_CHANNEL_GPFIFO_A,
      AMPERE_CHANNEL_GPFIFO_A,
    };
    for (uint32_t i = 0; i < sizeof(fallbacks) / sizeof(fallbacks[0]); i++) {
      if (fallbacks[i] == gp_cls) continue;
      rc = nv_gsp_rm_alloc(rm_client, rm_device, hChan, fallbacks[i], &chpar, chpar_sz);
      if (rc == 0) {
        if (gp_cls_out) *gp_cls_out = fallbacks[i];
        break;
      }
    }
  }
  return rc;
}

static void gr_record_ctxbuf_info(uint32_t eng_id, uint32_t raw_size) {
  static const struct {
    uint8_t id0;
    uint8_t id1;
    uint8_t global;
    uint8_t init;
    uint8_t ro;
  } map[] = {
    { NV0080_CTX_ID_GRAPHICS,                 NV2080_PROMOTE_BUF_MAIN,            0, 1, 0 },
    { NV0080_CTX_ID_GRAPHICS_PATCH,           NV2080_PROMOTE_BUF_PATCH,           0, 1, 0 },
    { NV0080_CTX_ID_GRAPHICS_BUNDLE_CB,       NV2080_PROMOTE_BUF_BUNDLE_CB,       1, 0, 0 },
    { NV0080_CTX_ID_GRAPHICS_PAGEPOOL_GLOBAL, NV2080_PROMOTE_BUF_PAGEPOOL,        1, 0, 0 },
    { NV0080_CTX_ID_GRAPHICS_ATTRIBUTE_CB,    NV2080_PROMOTE_BUF_ATTRIBUTE_CB,    1, 0, 0 },
    { NV0080_CTX_ID_GRAPHICS_RTV_CB_GLOBAL,   NV2080_PROMOTE_BUF_RTV_CB_GLOBAL,   1, 0, 0 },
    { NV0080_CTX_ID_GRAPHICS_FECS_EVENT,      NV2080_PROMOTE_BUF_FECS_EVENT,      1, 1, 0 },
    { NV0080_CTX_ID_GRAPHICS_PRIV_ACCESS_MAP, NV2080_PROMOTE_BUF_PRIV_ACCESS_MAP, 1, 1, 1 },
  };
  int found = -1;
  for (uint32_t k = 0; k < sizeof(map) / sizeof(map[0]); k++) {
    if (map[k].id0 == eng_id) { found = (int)k; break; }
  }
  if (found < 0 || g_gr_ctxbuf_nr >= NV_GR_MAX_CTXBUFS)
    return;

  uint32_t sz = raw_size;
  if (map[found].id1 == NV2080_PROMOTE_BUF_MAIN) {
    /* MAIN ctxbuf needs 64 x 4 KiB trailing pages for per-subcontext headers. */
    sz = ((sz + NV_PAGE_4K_MASK32) & ~NV_PAGE_4K_MASK32) +
         NV_GR_SUBCTX_HEADER_COUNT * (uint32_t)NV_PAGE_4K;
  }
  if (sz == 0)
    return;

  uint8_t pg = NV_PAGE_SHIFT_4K;
  if (sz >= (uint32_t)NV_PAGE_2M) pg = NV_PAGE_SHIFT_2M;
  else if (sz >= (uint32_t)NV_PAGE_64K) pg = NV_PAGE_SHIFT_64K;

  uint8_t al = (map[found].id1 == NV2080_PROMOTE_BUF_ATTRIBUTE_CB)
                   ? pow2_ceil_shift(sz) : pg;
  if (al < pg) al = pg;

  uint64_t pg_bytes = 1ULL << pg;
  uint64_t alloc_sz = ((uint64_t)sz + pg_bytes - 1ULL) & ~(pg_bytes - 1ULL);

  struct gr_ctxbuf_desc *d = &g_gr_ctxbufs[g_gr_ctxbuf_nr++];
  d->size = sz;
  d->alloc_size = alloc_sz;
  d->buffer_id = map[found].id1;
  d->page_shift = pg;
  d->align_shift = al;
  d->global = map[found].global;
  d->init = map[found].init;
  d->ro = map[found].ro;

  if (map[found].id1 == NV2080_PROMOTE_BUF_PRIV_ACCESS_MAP &&
      g_gr_ctxbuf_nr < NV_GR_MAX_CTXBUFS) {
    /* Golden ctx also promotes an identical UNRESTRICTED_PRIV_ACCESS_MAP entry. */
    struct gr_ctxbuf_desc *u = &g_gr_ctxbufs[g_gr_ctxbuf_nr++];
    *u = *d;
    u->buffer_id = NV2080_PROMOTE_BUF_UNRESTRICTED_PRIV_ACCESS_MAP;
  }
}

static void gr_cleanup_channel_ctx(struct nv_vmm *vmm, uint64_t *vas,
                                   uint64_t *map_szs, uint64_t *local_pas,
                                   uint64_t *local_szs) {
  for (int i = (int)g_gr_ctxbuf_nr - 1; i >= 0; i--) {
    if (vas && vas[i] && map_szs && map_szs[i] && vmm) {
      nv_mmu_unmap_range(vmm, vas[i], map_szs[i]);
      vas[i] = 0;
      map_szs[i] = 0;
    }
    if (local_pas && local_pas[i] && local_szs && local_szs[i]) {
      nv_vram_free(local_pas[i], local_szs[i]);
      local_pas[i] = 0;
      local_szs[i] = 0;
    }
  }
}

static int gr_promote_ctx_common(int golden, struct nv_vmm *vmm,
                                 uint32_t rm_client, uint32_t rm_subdev,
                                 uint32_t hChan, struct chan_slot *cs_opt,
                                 uint64_t *golden_vas, uint64_t *golden_map_szs) {
  rm_promote_ctx_buf_entry_t entries[NV_GR_MAX_CTXBUFS];
  chan_zero(entries, sizeof(entries));
  uint32_t ecnt = 0;
  uint64_t *vas = cs_opt ? cs_opt->gr_vas : golden_vas;
  uint64_t *map_szs = cs_opt ? cs_opt->gr_map_sizes : golden_map_szs;
  uint64_t *local_pas = cs_opt ? cs_opt->gr_local_pas : 0;
  uint64_t *local_szs = cs_opt ? cs_opt->gr_local_sizes : 0;
  int rc = 0;

  for (uint32_t i = 0; i < g_gr_ctxbuf_nr; i++) {
    const struct gr_ctxbuf_desc *d = &g_gr_ctxbufs[i];
    int alloc = golden || !d->global;
    if (!alloc && d->buffer_id == NV2080_PROMOTE_BUF_UNRESTRICTED_PRIV_ACCESS_MAP)
      continue;

    uint64_t pa = 0;
    if (alloc) {
      rc = nv_vram_alloc(d->alloc_size, 1ULL << d->page_shift, &pa);
      if (rc != 0 || pa == 0) {
        rc = rc ? rc : -ENOMEM;
        goto fail_map;
      }
      if (d->init)
        nv_pramin_zero(pa, d->alloc_size);
      if (golden) {
        g_gr_global_pas[i] = pa;
      } else if (local_pas && local_szs) {
        local_pas[i] = pa;
        local_szs[i] = d->alloc_size;
      }
    } else {
      pa = g_gr_global_pas[i];
      if (!pa) {
        rc = -ENODEV;
        goto fail_map;
      }
    }

    /* During golden allocation, PRIV_ACCESS_MAP is initialized physically only (bNonmapped=1). */
    uint8_t b_nonmapped = (alloc && d->buffer_id == NV2080_PROMOTE_BUF_PRIV_ACCESS_MAP)
                              ? 1U : 0U;
    uint8_t b_init = (d->init && alloc) ? 1U : 0U;
    uint64_t va = 0;

    if (!b_nonmapped) {
      va = vmm_alloc_ctx_va(vmm, 1ULL << d->align_shift, d->alloc_size);
      if (!va) {
        rc = -ENOMEM;
        goto fail_map;
      }
      rc = nv_mmu_map_range(vmm, va, d->alloc_size, (uint32_t)(1ULL << d->page_shift),
                            NV_MEM_TARGET_VRAM, pa, 0, 0, 0, d->ro, 1 /* priv=1 */);
      if (rc != 0)
        goto fail_map;
      if (vas && map_szs) {
        vas[i] = va;
        map_szs[i] = d->alloc_size;
      }
    }

    rm_promote_ctx_buf_entry_t *e = &entries[ecnt++];
    e->bufferId = (uint16_t)d->buffer_id;
    e->bInitialize = b_init;
    e->bNonmapped = b_nonmapped;
    e->gpuVirtAddr = va;
    if (b_init) {
      e->gpuPhysAddr = pa;
      e->size = d->size;
      e->physAttr = RM_PROMOTE_PHYS_ATTR_VIDMEM;
    }
  }

  nv_mmu_flush_tlb(vmm);

  while (__atomic_exchange_n(&g_promote_busy, 1, __ATOMIC_ACQUIRE))
    __asm__ volatile("pause");
  chan_zero(&g_promote_par_buf, sizeof(g_promote_par_buf));
  g_promote_par_buf.engineType = NV2080_ENGINE_TYPE_GRAPHICS;
  g_promote_par_buf.hChanClient = rm_client;
  g_promote_par_buf.hObject = hChan;
  g_promote_par_buf.entryCount = ecnt;
  for (uint32_t i = 0; i < ecnt; i++)
    g_promote_par_buf.promoteEntry[i] = entries[i];
  rc = nv_gsp_rm_ctrl(rm_client, rm_subdev, NV2080_CTRL_CMD_GPU_PROMOTE_CTX,
                      &g_promote_par_buf, sizeof(g_promote_par_buf));
  __atomic_store_n(&g_promote_busy, 0, __ATOMIC_RELEASE);

  if (rc != 0) {
    uart_puts("[NV M4] PROMOTE_CTX FAIL rc="); print_int(rc);
    uart_puts(" golden="); print_int(golden);
    uart_puts(" entries="); print_int((int)ecnt);
    uart_puts(" cli=0x"); uart_print_hex(rm_client);
    uart_puts(" sub=0x"); uart_print_hex(rm_subdev);
    uart_puts(" chan=0x"); uart_print_hex(hChan);
    uart_puts("\n");
    for (uint32_t i = 0; i < ecnt; i++) {
      uart_puts("  e["); print_int((int)i);
      uart_puts("] id="); print_int((int)entries[i].bufferId);
      uart_puts(" va=0x"); uart_print_hex(entries[i].gpuVirtAddr);
      uart_puts(" pa=0x"); uart_print_hex(entries[i].gpuPhysAddr);
      uart_puts(" sz=0x"); uart_print_hex(entries[i].size);
      uart_puts(" attr="); print_int((int)entries[i].physAttr);
      uart_puts(" init="); print_int((int)entries[i].bInitialize);
      uart_puts(" nm="); print_int((int)entries[i].bNonmapped);
      uart_puts("\n");
    }
    for (uint32_t i = 0; i < NV0080_CTX_ID_COUNT; i++) {
      uint32_t ks = g_kgr_info_buf.engineContextBuffersInfo[0].engine[i].size;
      uint32_t ka = g_kgr_info_buf.engineContextBuffersInfo[0].engine[i].alignment;
      if (ks || ka) {
        uart_puts("  kgr["); print_int((int)i);
        uart_puts("] sz=0x"); uart_print_hex(ks);
        uart_puts(" al=0x"); uart_print_hex(ka);
        uart_puts("\n");
      }
    }
    nv_gsp_dump_logs();
    goto fail_map;
  }
  return 0;

fail_map:
  if (cs_opt)
    gr_cleanup_channel_ctx(vmm, vas, map_szs, local_pas, local_szs);
  return rc;
}

/*
 * One-time GSP-RM Graphics golden context initialization (matches Nouveau
 * r535_gr.c):
 *   1. Query KGR_GET_CONTEXT_BUFFERS_INFO (1664 B on 570.144 with 0x1A entries
 *      per engine, 1600 B on 535.113.01; retries alternate size on mismatch).
 *   2. Allocate a temporary privileged channel (RM_CHAN_FLAG_PRIVILEGED +
 *      RM_CHAN_IFLAG_PRIV_ADMIN) so GSP-RM permits creating global GR buffers.
 *   3. Call NVA06F_CTRL_CMD_BIND BEFORE GPU_PROMOTE_CTX so RM initializes the
 *      channel's GR engine context block that PROMOTE_CTX populates.
 *   4. Allocate and free one 3D class object (ADA_A / 0xC997) on the golden
 *      channel to capture the hardware golden context image; keep the shared
 *      global buffer PAs in g_gr_global_pas[] for all subsequent GR channels.
 */
static int gr_ensure_golden_ctx(void) {
  int st = __atomic_load_n(&g_gr_init_state, __ATOMIC_ACQUIRE);
  if (st == GR_INIT_READY) return 0;
  if (st == GR_INIT_FAILED) return -EIO;

  if (__atomic_compare_exchange_n(&g_gr_init_state, &st, GR_INIT_BUSY, 0,
                                  __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    const struct nv_hw_info *hw = nv_get_hw_info();
    if (!hw || !hw->gsp_ready || !hw->internal_client || !hw->internal_subdevice) {
      __atomic_store_n(&g_gr_init_state, GR_INIT_FAILED, __ATOMIC_RELEASE);
      return -ENODEV;
    }

    int rc = fetch_kgr_ctxbuf_info_locked(hw);
    if (rc != 0) {
      uart_puts("[NV M4] KGR_GET_CONTEXT_BUFFERS_INFO FAIL rc="); print_int(rc);
      uart_puts(" fw="); uart_puts(hw->fw_ver);
      uart_puts("\n");
      __atomic_store_n(&g_gr_init_state, GR_INIT_FAILED, __ATOMIC_RELEASE);
      return rc;
    }

    g_gr_ctxbuf_nr = 0;
    chan_zero(g_gr_ctxbufs, sizeof(g_gr_ctxbufs));
    chan_zero(g_gr_global_pas, sizeof(g_gr_global_pas));
    for (uint32_t i = 0; i < NV0080_CTX_ID_COUNT; i++) {
      gr_record_ctxbuf_info(i, g_kgr_info_buf.engineContextBuffersInfo[0].engine[i].size);
    }
    if (g_gr_ctxbuf_nr == 0) {
      __atomic_store_n(&g_gr_init_state, GR_INIT_FAILED, __ATOMIC_RELEASE);
      return -ENOENT;
    }

    struct nv_vmm golden_vmm;
    chan_zero(&golden_vmm, sizeof(golden_vmm));
    struct nv_gart_bo g_mthd = {0};
    uint64_t g_inst = 0, g_userd = 0;
    uint32_t hGoldenChan = 0, hThreed = 0;
    uint64_t g_vas[NV_GR_MAX_CTXBUFS];
    uint64_t g_map_szs[NV_GR_MAX_CTXBUFS];
    chan_zero(g_vas, sizeof(g_vas));
    chan_zero(g_map_szs, sizeof(g_map_szs));

    rc = nv_mmu_create_vmm(&golden_vmm, 0, 1, 0, 0);
    if (rc != 0) goto golden_fail;
    rc = ensure_vmm_rm_vaspace(&golden_vmm);
    if (rc != 0) goto golden_destroy_vmm;

    rc = nv_gart_alloc(g_ce_mthdbuf_size, 1, &g_mthd);
    if (rc != 0) goto golden_destroy_vmm;
    rc = nv_vram_alloc(NV_CHAN_INST_SIZE, NV_PAGE_4K, &g_inst);
    if (rc != 0) goto golden_destroy_vmm;
    nv_pramin_zero(g_inst, NV_CHAN_INST_SIZE);
    if (golden_vmm.mmu_ver == NV_MMU_VER3)
      chan_join_inst_block(&golden_vmm, g_inst, 0);
    rc = nv_vram_alloc(NV_CHAN_USERD_SIZE, NV_PAGE_4K, &g_userd);
    if (rc != 0) goto golden_destroy_vmm;
    nv_pramin_zero(g_userd, NV_CHAN_USERD_SIZE);

    hGoldenChan = alloc_rm_handle();
    rc = alloc_rm_gpfifo_channel(hw, golden_vmm.rm_client, golden_vmm.rm_device,
                                 golden_vmm.rm_vaspace_handle, hGoldenChan,
                                 NV2080_ENGINE_TYPE_GRAPHICS, 1 /* priv */,
                                 0ULL, NV_GR_GOLDEN_GPFIFO_ENTRIES,
                                 g_inst, NV_CHAN_INST_SIZE, 0,
                                 g_userd, 0, g_mthd.contig_phys, 0);
    if (rc != 0) {
      hGoldenChan = 0;
      uart_puts("[NV M4] golden chan alloc FAIL rc="); print_int(rc);
      uart_puts("\n");
      goto golden_destroy_vmm;
    }

    rm_bind_params_t gbpar;
    gbpar.engineType = NV2080_ENGINE_TYPE_GRAPHICS;
    rc = nv_gsp_rm_ctrl(golden_vmm.rm_client, hGoldenChan, NVA06F_CTRL_CMD_BIND,
                        &gbpar, sizeof(gbpar));
    if (rc != 0) {
      uart_puts("[NV M4] golden BIND FAIL rc="); print_int(rc); uart_puts("\n");
      goto golden_destroy_vmm;
    }

    rc = gr_promote_ctx_common(1, &golden_vmm, golden_vmm.rm_client,
                               golden_vmm.rm_subdevice, hGoldenChan, 0,
                               g_vas, g_map_szs);
    if (rc != 0) goto golden_destroy_vmm;

    hThreed = alloc_rm_handle();
    uint32_t gr_cls = default_gr_class(hw);
    rc = nv_gsp_rm_alloc(golden_vmm.rm_client, hGoldenChan, hThreed, gr_cls, 0, 0);
    if (rc != 0) {
      hThreed = 0;
      uart_puts("[NV M4] golden 0x"); uart_print_hex(gr_cls);
      uart_puts(" alloc FAIL rc="); print_int(rc);
      uart_puts("\n");
      goto golden_destroy_vmm;
    }
    (void)nv_gsp_rm_free(golden_vmm.rm_client, hGoldenChan, hThreed);
    hThreed = 0;

    uart_puts("[NV M4] GR golden ctx ready (bufs="); print_int((int)g_gr_ctxbuf_nr);
    uart_puts(")\n");

golden_destroy_vmm:
    if (hThreed) (void)nv_gsp_rm_free(golden_vmm.rm_client, hGoldenChan, hThreed);
    if (hGoldenChan) (void)nv_gsp_rm_free(golden_vmm.rm_client, golden_vmm.rm_device, hGoldenChan);
    gr_cleanup_channel_ctx(&golden_vmm, g_vas, g_map_szs, 0, 0);
    if (golden_vmm.used) {
      nv_chan_unbind_vmm(&golden_vmm);
      nv_mmu_destroy_vmm(&golden_vmm);
    }
    if (g_userd) nv_vram_free(g_userd, NV_CHAN_USERD_SIZE);
    if (g_inst) nv_vram_free(g_inst, NV_CHAN_INST_SIZE);
    if (g_mthd.contig_phys) nv_gart_free(&g_mthd);
    if (rc == 0) {
      __atomic_store_n(&g_gr_init_state, GR_INIT_READY, __ATOMIC_RELEASE);
      return 0;
    }

golden_fail:
    for (uint32_t i = 0; i < g_gr_ctxbuf_nr; i++) {
      if (g_gr_global_pas[i]) {
        nv_vram_free(g_gr_global_pas[i], g_gr_ctxbufs[i].alloc_size);
        g_gr_global_pas[i] = 0;
      }
    }
    __atomic_store_n(&g_gr_init_state, GR_INIT_FAILED, __ATOMIC_RELEASE);
    return rc ? rc : -EIO;
  }

  while ((st = __atomic_load_n(&g_gr_init_state, __ATOMIC_ACQUIRE)) == GR_INIT_BUSY)
    __asm__ volatile("pause");
  return st == GR_INIT_READY ? 0 : -EIO;
}

/* ---- Channel Creation & Destruction ------------------------------------- */

int nv_chan_create(struct nv_vmm *vmm, uint32_t engine_hint,
                   struct nv_channel **out) {
  if (!vmm || !out) return -EINVAL;
  nv_chan_init_subsystem();

  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->ready || !hw->gsp_ready)
    return -ENODEV;

  int rc = ensure_vmm_rm_vaspace(vmm);
  if (rc != 0) return rc;

  /* Map shared 64-bit hardware semaphore pool into this VMM if not yet. */
  (void)nv_sync_init();
  (void)nv_sync_map_into_vmm(vmm);

  uint64_t fl = spinlock_acquire_irqsave(&g_chan_lock);
  int slot_idx = -1;
  for (uint32_t i = 0; i < NV_CHAN_MAX; i++) {
    if (!g_chans[i].ch.used) {
      chan_zero(&g_chans[i], sizeof(g_chans[i]));
      g_chans[i].ch.used = 1;
      g_chans[i].ch.chid = i + 1U;
      g_chans[i].ch.hw_chid = NV_CHAN_HW_CHID_BASE + i; /* stay clear of RM rsvd chids */
      slot_idx = (int)i;
      break;
    }
  }
  spinlock_release_irqrestore(&g_chan_lock, fl);
  if (slot_idx < 0) {
    static uint32_t chan_full_cnt = 0;
    if (chan_full_cnt++ < NV_CHAN_ERR_LOG_LIMIT)
      uart_puts("[NV CHAN] g_chans pool full (-ENOSPC)\n");
    return -ENOSPC;
  }

  struct chan_slot *cs = &g_chans[slot_idx];
  struct nv_channel *ch = &cs->ch;
  ch->vmm = vmm;
  ch->rm_client = vmm->rm_client;
  ch->rm_device = vmm->rm_device;
  ch->rm_subdevice = vmm->rm_subdevice;
  ch->rm_vaspace = vmm->rm_vaspace_handle;

  /* Pick NV2080 engine type (Copy Engine vs Graphics). */
  uint32_t eng_type = engine_hint ? engine_hint : NV2080_ENGINE_TYPE_GRAPHICS;
  if (eng_type == NV2080_ENGINE_TYPE_COPY0)
    eng_type = g_default_ce_engine;
  ch->engine_type = eng_type;

  if (eng_type == NV2080_ENGINE_TYPE_GRAPHICS) {
    rc = gr_ensure_golden_ctx();
    if (rc != 0) goto fail;
  }

  /* Allocate coherent sysmem ring BO: GPFIFO (8K) + kpush (52K) + gpget_sem (4K) = 64K. */
  rc = nv_gart_alloc(NV_CHAN_RING_BYTES, 1, &cs->ring_bo);
  if (rc != 0) goto fail;
  ch->gpfifo_phys = cs->ring_bo.contig_phys;
  ch->kpush_phys = cs->ring_bo.contig_phys + NV_CHAN_GPFIFO_BYTES;
  cs->gpget_sem_phys = ch->kpush_phys + NV_CHAN_KPUSH_BYTES;
  ch->gpfifo_gpu_va = NV_CHAN_RESERVE_VA + (uint64_t)slot_idx * NV_CHAN_VA_STRIDE;
  ch->kpush_gpu_va = ch->gpfifo_gpu_va + NV_CHAN_GPFIFO_BYTES;
  cs->gpget_sem_gpu_va = ch->kpush_gpu_va + NV_CHAN_KPUSH_BYTES;
  cs->gpget_sem_cpu = (volatile uint32_t *)phys_to_virt(cs->gpget_sem_phys);

  rc = nv_mmu_map_range(vmm, ch->gpfifo_gpu_va,
                        NV_CHAN_RING_BYTES,
                        NV_PAGE_4K, NV_MEM_TARGET_SYSMEM, cs->ring_bo.contig_phys,
                        &cs->ring_bo, 0, 0, 0, 0);
  if (rc != 0) goto fail;

  /* Allocate a private monotonic 64-bit WFI completion semaphore for channel drain. */
  rc = nv_sync_alloc_sem_seq(&cs->done_sem_gpu_va, &cs->done_sem_slot,
                             &cs->done_sem_next);
  if (rc != 0) goto fail;
  cs->done_sem_seq = 0ULL;

  /* Allocate CE fault method buffer in coherent sysmem. */
  rc = nv_gart_alloc(g_ce_mthdbuf_size, 1, &cs->mthd_bo);
  if (rc != 0) goto fail;
  ch->mthdbuf_phys = cs->mthd_bo.contig_phys;

  /* Allocate instance memory (4K) & USERD (4K) in VRAM if possible. */
  if (nv_vram_total_bytes() >= NV_CHAN_MIN_VRAM_BYTES &&
      nv_vram_alloc(NV_CHAN_INST_SIZE, NV_PAGE_4K, &ch->inst_phys) == 0) {
    ch->inst_size = NV_CHAN_INST_SIZE;
    ch->inst_sysmem = 0;
    nv_pramin_zero(ch->inst_phys, NV_CHAN_INST_SIZE);
  } else {
    rc = nv_gart_alloc(NV_CHAN_INST_SIZE, 1, &cs->inst_sys_bo);
    if (rc != 0) goto fail;
    ch->inst_phys = cs->inst_sys_bo.contig_phys;
    ch->inst_size = NV_CHAN_INST_SIZE;
    ch->inst_sysmem = 1;
  }
  if (vmm->mmu_ver == NV_MMU_VER3)
    chan_join_inst_block(vmm, ch->inst_phys, ch->inst_sysmem);

  if (!ch->inst_sysmem && nv_vram_alloc(NV_CHAN_USERD_SIZE, NV_PAGE_4K, &ch->userd_phys) == 0) {
    nv_pramin_zero(ch->userd_phys, NV_CHAN_USERD_SIZE);
    cs->userd_va = nv_bar2_map(ch->userd_phys, NV_CHAN_USERD_SIZE, &cs->userd_bar2_off);
    if (!cs->userd_va) {
      nv_vram_free(ch->userd_phys, NV_CHAN_USERD_SIZE);
      ch->userd_phys = 0;
    }
  }
  if (!ch->userd_phys) {
    rc = nv_gart_alloc(NV_CHAN_USERD_SIZE, 1, &cs->userd_sys_bo);
    if (rc != 0) goto fail;
    ch->userd_phys = cs->userd_sys_bo.contig_phys;
    cs->userd_va = (volatile void *)phys_to_virt(ch->userd_phys);
  }

  /* In OpenRM r535/r570, the GPFIFO channel allocates directly under hDevice
   * (no KEPLER_CHANNEL_GROUP_A / TSG wrapper). */
  ch->rm_tsg = 0;
  ch->rm_chan = alloc_rm_handle();
  uint32_t gp_cls = 0;
  rc = alloc_rm_gpfifo_channel(hw, ch->rm_client, ch->rm_device, ch->rm_vaspace,
                               ch->rm_chan, eng_type, 0 /* priv */,
                               ch->gpfifo_gpu_va, NV_CHAN_GPFIFO_NUM,
                               ch->inst_phys, ch->inst_size,
                               ch->inst_sysmem, ch->userd_phys,
                               cs->userd_sys_bo.contig_phys != 0,
                               ch->mthdbuf_phys, &gp_cls);
  if (rc != 0) {
    ch->rm_chan = 0;
    uart_puts("[NV M3] chan_alloc FAIL rc="); print_int(rc);
    uart_puts(" ce_eng=0x"); uart_print_hex(eng_type);
    uart_puts(" def_ce=0x"); uart_print_hex(g_default_ce_engine);
    uart_puts(" mthdbuf_sz=0x"); uart_print_hex(g_ce_mthdbuf_size);
    uart_puts(" pdb=0x"); uart_print_hex(vmm->pdb_phys);
    uart_puts(" pdb_sys="); print_int(vmm->pdb_sysmem);
    uart_puts(" inst=0x"); uart_print_hex(ch->inst_phys);
    uart_puts(" inst_sys="); print_int(ch->inst_sysmem);
    uart_puts(" userd=0x"); uart_print_hex(ch->userd_phys);
    uart_puts(" userd_sys="); print_int(cs->userd_sys_bo.contig_phys != 0);
    uart_puts(" mthdbuf=0x"); uart_print_hex(ch->mthdbuf_phys);
    uart_puts(" gpfifo=0x"); uart_print_hex(ch->gpfifo_phys);
    uart_puts(" gp_va=0x"); uart_print_hex(ch->gpfifo_gpu_va);
    uart_puts(" cls=0x"); uart_print_hex(gp_cls);
    uart_puts("\n");
    goto fail;
  }

  /* Bind channel to engine and enable scheduling. */
  rm_bind_params_t bpar;
  bpar.engineType = eng_type;
  rc = nv_gsp_rm_ctrl(ch->rm_client, ch->rm_chan, NVA06F_CTRL_CMD_BIND,
                      &bpar, sizeof(bpar));
  if (rc != 0) {
    uart_puts("[NV M3] NVA06F_CTRL_CMD_BIND FAIL rc="); print_int(rc);
    uart_puts(" eng=0x"); uart_print_hex(eng_type); uart_puts("\n");
    goto fail;
  }

  rm_schedule_params_t spar;
  spar.bEnable = 1;
  spar.bSkipSubmit = 0;
  rc = nv_gsp_rm_ctrl(ch->rm_client, ch->rm_chan, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE,
                      &spar, sizeof(spar));
  if (rc != 0) {
    uart_puts("[NV M3] NVA06F_CTRL_CMD_GPFIFO_SCHEDULE FAIL rc="); print_int(rc);
    uart_puts("\n");
    goto fail;
  }

  /*
   * Query the work-submit token (doorbell handle):
   *   - Ampere/Ada (ga100_chan_doorbell_handle): (runlist_id << 16) | token.
   *   - Blackwell GB20x (kfifoGenerateWorkSubmitTokenHal_GB202): adds BIT(30)
   *     (RUNLIST_DOORBELL_ENABLE) with runlist_id in [22:16] and vector in [11:0].
   * Preserve RM's returned token when complete; fill runlist_id from the
   * paginated FIFO device table and enforce BIT(30) on GB20x when absent.
   */
  rm_work_submit_token_params_t tok;
  tok.workSubmitToken = ch->hw_chid;
  if (nv_gsp_rm_ctrl(ch->rm_client, ch->rm_chan,
                     NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN,
                     &tok, sizeof(tok)) == 0 && tok.workSubmitToken != 0) {
    ch->doorbell_token = tok.workSubmitToken;
  } else {
    ch->doorbell_token = ch->hw_chid;
  }

  uint32_t rl_id = 0;
  for (uint32_t e = 0; e < g_fifo_dev_nr; e++) {
    if (g_fifo_devs[e].nv2080_engine_type == ch->engine_type) {
      rl_id = g_fifo_devs[e].runlist;
      break;
    }
  }
  if (chan_is_gb20x(hw)) {
    if (rl_id != 0 &&
        (((ch->doorbell_token >> NV_DOORBELL_RUNLIST_SHIFT) &
          NV_DOORBELL_GB202_RUNLIST_MASK) == 0U)) {
      ch->doorbell_token = ((rl_id & NV_DOORBELL_GB202_RUNLIST_MASK)
                            << NV_DOORBELL_RUNLIST_SHIFT) |
                           (ch->doorbell_token & NV_DOORBELL_TOKEN_MASK);
    }
    ch->doorbell_token |= NV_DOORBELL_RUNLIST_ENABLE;
  } else if (rl_id != 0 && (ch->doorbell_token >> NV_DOORBELL_RUNLIST_SHIFT) == 0U) {
    ch->doorbell_token = (rl_id << NV_DOORBELL_RUNLIST_SHIFT) |
                         (ch->doorbell_token & NV_DOORBELL_TOKEN_MASK);
  }

  /* Promote GR context buffers (MAIN + 64*4K subctx, PATCH, global ctxbufs)
   * with priv=1 after BIND and before any 3D/Compute object alloc or submit. */
  if (eng_type == NV2080_ENGINE_TYPE_GRAPHICS) {
    rc = gr_promote_ctx_common(0, vmm, ch->rm_client, ch->rm_subdevice,
                               ch->rm_chan, cs, 0, 0);
    if (rc != 0) goto fail;
    cs->gr_promoted = 1;
  }

  *out = ch;
  return 0;

fail:
  {
    static uint32_t chan_fail_cnt = 0;
    if (chan_fail_cnt++ < NV_CHAN_ERR_LOG_LIMIT) {
      uart_puts("[NV CHAN] create FAIL chid="); print_int((int)ch->chid);
      uart_puts(" eng=0x"); uart_print_hex(eng_type);
      uart_puts(" rc="); print_int(rc);
      uart_puts(" gr_st="); print_int(__atomic_load_n(&g_gr_init_state, __ATOMIC_ACQUIRE));
      uart_puts("\n");
      if (chan_fail_cnt <= NV_CHAN_GSP_DUMP_LIMIT) nv_gsp_dump_logs();
    }
  }
  nv_chan_destroy(ch);
  return rc ? rc : -EIO;
}

void nv_chan_destroy(struct nv_channel *ch) {
  if (!ch || !ch->used) return;
  struct chan_slot *cs = (struct chan_slot *)ch;

  for (uint32_t i = 0; i < cs->rm_extra_cnt && i < NV_CHAN_EXTRA_OBJS; i++) {
    if (cs->rm_extra_objs[i])
      nv_gsp_rm_free(ch->rm_client, ch->rm_chan, cs->rm_extra_objs[i]);
  }
  if (ch->rm_obj_ce) nv_gsp_rm_free(ch->rm_client, ch->rm_chan, ch->rm_obj_ce);
  if (ch->rm_obj_gr) nv_gsp_rm_free(ch->rm_client, ch->rm_chan, ch->rm_obj_gr);
  if (ch->rm_obj_comp) nv_gsp_rm_free(ch->rm_client, ch->rm_chan, ch->rm_obj_comp);
  if (ch->rm_chan) nv_gsp_rm_free(ch->rm_client, ch->rm_device, ch->rm_chan);

  /* Detach private WFI completion semaphore under g_chan_lock before freeing
   * so concurrent nv_chan_get_done_sem() never observes a recycled slot, and
   * advance coherent memory after GSP channel teardown to wake parked drainers. */
  uint32_t done_slot = 0U;
  uint64_t done_seq = 0ULL;
  {
    uint64_t dfl = spinlock_acquire_irqsave(&g_chan_lock);
    done_slot = cs->done_sem_slot;
    done_seq = cs->done_sem_seq;
    cs->done_sem_slot = 0U;
    cs->done_sem_gpu_va = 0ULL;
    cs->done_sem_next = 0ULL;
    cs->done_sem_seq = 0ULL;
    spinlock_release_irqrestore(&g_chan_lock, dfl);
  }
  if (done_slot) {
    if (done_seq > 0ULL && nv_sync_read_sem(done_slot) < done_seq)
      nv_sync_write_sem(done_slot, done_seq);
    nv_sync_free_sem_slot_seq(done_slot, done_seq);
  }

  /* Unmap GR ctxbufs AFTER ch->rm_chan is freed per r535_gr_chan_dtor. */
  gr_cleanup_channel_ctx(ch->vmm, cs->gr_vas, cs->gr_map_sizes,
                         cs->gr_local_pas, cs->gr_local_sizes);

  if (ch->vmm && ch->gpfifo_gpu_va)
    nv_mmu_unmap_range(ch->vmm, ch->gpfifo_gpu_va, NV_CHAN_RING_BYTES);

  if (cs->userd_bar2_off || (cs->userd_va && !cs->userd_sys_bo.contig_phys)) {
    nv_bar2_unmap(cs->userd_bar2_off, NV_CHAN_USERD_SIZE);
    if (ch->userd_phys) nv_vram_free(ch->userd_phys, NV_CHAN_USERD_SIZE);
  } else if (cs->userd_sys_bo.contig_phys) {
    nv_gart_free(&cs->userd_sys_bo);
  }

  if (!ch->inst_sysmem && ch->inst_phys)
    nv_vram_free(ch->inst_phys, ch->inst_size);
  else if (cs->inst_sys_bo.contig_phys)
    nv_gart_free(&cs->inst_sys_bo);

  if (cs->mthd_bo.contig_phys) nv_gart_free(&cs->mthd_bo);
  if (cs->ring_bo.contig_phys) nv_gart_free(&cs->ring_bo);

  uint64_t fl = spinlock_acquire_irqsave(&g_chan_lock);
  chan_zero(cs, sizeof(*cs));
  spinlock_release_irqrestore(&g_chan_lock, fl);
}

int nv_chan_alloc_engine_obj(struct nv_channel *ch, uint32_t handle,
                             uint32_t oclass) {
  if (!ch || !ch->used || !ch->rm_chan || !handle)
    return -EINVAL;
  struct chan_slot *cs = (struct chan_slot *)ch;
  uint32_t h = handle;
  int rc;
  if ((oclass & NV_CLASS_TYPE_MASK) == NV_CLASS_TYPE_DMA_COPY) {
    /* NVC0B5_ALLOCATION_PARAMETERS (8 bytes) */
    struct {
      uint32_t version;
      uint32_t engineType;
    } cepar = {
      NVC0B5_ALLOC_PARAM_VERSION,
      is_nv2080_copy_engine(ch->engine_type)
          ? ch->engine_type
          : g_gr_ce_engine
    };
    rc = nv_gsp_rm_alloc(ch->rm_client, ch->rm_chan, h, oclass,
                         &cepar, (uint32_t)sizeof(cepar));
  } else {
    rc = nv_gsp_rm_alloc(ch->rm_client, ch->rm_chan, h, oclass, 0, 0);
  }
  if (rc == 0) {
    uint32_t ctype = oclass & NV_CLASS_TYPE_MASK;
    if (ctype == NV_CLASS_TYPE_3D && !ch->rm_obj_gr) ch->rm_obj_gr = h;
    else if (ctype == NV_CLASS_TYPE_COMPUTE && !ch->rm_obj_comp) ch->rm_obj_comp = h;
    else if (ctype == NV_CLASS_TYPE_DMA_COPY && !ch->rm_obj_ce) ch->rm_obj_ce = h;
    else if (cs->rm_extra_cnt < NV_CHAN_EXTRA_OBJS)
      cs->rm_extra_objs[cs->rm_extra_cnt++] = h;
  }
  return rc;
}

int nv_chan_free_engine_obj(struct nv_channel *ch, uint32_t handle) {
  if (!ch || !ch->used || !ch->rm_chan || !handle)
    return -EINVAL;
  struct chan_slot *cs = (struct chan_slot *)ch;
  int rc = nv_gsp_rm_free(ch->rm_client, ch->rm_chan, handle);
  if (ch->rm_obj_gr == handle) ch->rm_obj_gr = 0;
  if (ch->rm_obj_comp == handle) ch->rm_obj_comp = 0;
  if (ch->rm_obj_ce == handle) ch->rm_obj_ce = 0;
  for (uint32_t i = 0; i < cs->rm_extra_cnt && i < NV_CHAN_EXTRA_OBJS; i++) {
    if (cs->rm_extra_objs[i] == handle) cs->rm_extra_objs[i] = 0;
  }
  return rc;
}

/* ---- GPFIFO Entry Emit & Doorbell Kick ---------------------------------- */

static inline uint32_t chan_read_gp_get(const struct chan_slot *cs) {
  if (!cs->gpget_sem_cpu)
    return 0U;
  return __atomic_load_n(cs->gpget_sem_cpu, __ATOMIC_ACQUIRE) &
         (NV_CHAN_GPFIFO_NUM - 1U);
}

static inline void chan_refresh_gp_get_locked(struct chan_slot *cs) {
  uint32_t raw = chan_read_gp_get(cs);
  uint32_t prev = (uint32_t)(cs->gp_get_total & (NV_CHAN_GPFIFO_NUM - 1U));
  uint32_t delta = (raw - prev) & (NV_CHAN_GPFIFO_NUM - 1U);
  cs->gp_get_total += (uint64_t)delta;
  cs->gpfifo_get_cached = raw;
  for (uint32_t h = 0; h < NV_CHAN_KPUSH_HALVES; h++) {
    if (cs->kpush_half_busy[h] && cs->gp_get_total >= cs->kpush_half_gp[h])
      cs->kpush_half_busy[h] = 0U;
  }
}

static inline uint32_t chan_gpfifo_free(const struct nv_channel *ch,
                                        uint32_t gp_get) {
  return (gp_get - ch->gpfifo_put - 1U) & (NV_CHAN_GPFIFO_NUM - 1U);
}

static void gpfifo_append(struct chan_slot *cs, uint64_t pb_va, uint32_t bytes,
                          int sync_wait, int is_subroutine) {
  struct nv_channel *ch = &cs->ch;
  if ((pb_va >> NV_GP_ENTRY_VA_BITS) != 0) {
    static uint32_t hi_va_warns = 0;
    if (hi_va_warns++ < NV_GP_HI_VA_WARN_LIMIT) {
      uart_puts("[NV WARN] GP_ENTRY pb_va>=1TiB truncated! va=0x");
      uart_print_hex(pb_va);
      uart_puts(" chid="); print_int((int)ch->chid);
      uart_puts("\n");
    }
  }
  uint32_t idx = ch->gpfifo_put & (NV_CHAN_GPFIFO_NUM - 1U);
  volatile uint32_t *gp = (volatile uint32_t *)phys_to_virt(ch->gpfifo_phys);
  /* GP_ENTRY0: VA[31:0]. GP_ENTRY1: VA[39:32] in [7:0], LEVEL in [9], dword len in [30:10], SYNC_WAIT in [31]. */
  uint32_t w0 = (uint32_t)(pb_va & NV_U32_MASK);
  uint32_t w1 = ((uint32_t)(pb_va >> NV_HI32_SHIFT) & NV_GP_ENTRY1_HI_VA_MASK) |
                (is_subroutine ? NV_GP_ENTRY1_LEVEL_SUBROUTINE : 0U) |
                ((bytes >> NV_DWORD_SHIFT) << NV_GP_ENTRY1_LEN_SHIFT) |
                (sync_wait ? NV_GP_ENTRY1_SYNC_WAIT : 0U);
  gp[idx * NV_GP_ENTRY_WORDS + 0U] = w0;
  gp[idx * NV_GP_ENTRY_WORDS + 1U] = w1;
  ch->gpfifo_put = (ch->gpfifo_put + 1U) & (NV_CHAN_GPFIFO_NUM - 1U);
  cs->gp_put_total++;
}

void nv_chan_unbind_vmm(struct nv_vmm *vmm) {
  if (!vmm || !vmm->rm_vaspace_handle)
    return;
  rm_unset_page_dir_params_t up;
  chan_zero(&up, sizeof(up));
  up.hVASpace = vmm->rm_vaspace_handle;
  (void)nv_gsp_rm_ctrl(vmm->rm_client, vmm->rm_device,
                       NV0080_CTRL_CMD_DMA_UNSET_PAGE_DIRECTORY,
                       &up, sizeof(up));
  (void)nv_gsp_rm_free(vmm->rm_client, vmm->rm_device, vmm->rm_vaspace_handle);
  if (vmm->rm_subdevice)
    (void)nv_gsp_rm_free(vmm->rm_client, vmm->rm_device, vmm->rm_subdevice);
  (void)nv_gsp_rm_free(vmm->rm_client, vmm->rm_client, vmm->rm_device);
  (void)nv_gsp_rm_free(vmm->rm_client, 0, vmm->rm_client);
  vmm->rm_vaspace_handle = 0;
  vmm->rm_subdevice = 0;
  vmm->rm_device = 0;
  vmm->rm_client = 0;
}

/*
 * Commit updated GP_PUT to USERD and ring the BAR0 usermode doorbell.
 * When USERD lives in VRAM (BAR2 WC mapping), issue a dummy read-back from
 * userd[0] after sfence to flush the PCIe posted write out of the WC buffer
 * before the BAR0 doorbell write arrives at the GPU host frontend.
 */
static void chan_doorbell_kick(struct chan_slot *cs) {
  struct nv_channel *ch = &cs->ch;
  volatile uint32_t *userd = (volatile uint32_t *)cs->userd_va;
  uint64_t kt0 = timer_get_ns();

  __asm__ volatile("sfence" ::: "memory");
  userd[NV_USERD_GP_PUT >> NV_DWORD_SHIFT] = ch->gpfifo_put;
  __asm__ volatile("sfence" ::: "memory");
  if (!cs->userd_sys_bo.contig_phys)
    (void)userd[0];
  nv_wr32(NV_USERMODE_NOTIFY_CHANNEL_PENDING, ch->doorbell_token);

  uint64_t kt1 = timer_get_ns();
  __atomic_add_fetch(&g_chan_submit_cnt, 1ULL, __ATOMIC_RELAXED);
  if (kt1 > kt0)
    __atomic_add_fetch(&g_chan_kick_ns, kt1 - kt0, __ATOMIC_RELAXED);
}

static uint64_t kpush_emit_words(struct chan_slot *cs, const uint32_t *words,
                                 uint32_t nwords) {
  struct nv_channel *ch = &cs->ch;
  if (ch->kpush_cur + nwords > NV_CHAN_KPUSH_WORDS)
    ch->kpush_cur = 0U;
  uint32_t start = ch->kpush_cur;
  volatile uint32_t *dst = (volatile uint32_t *)phys_to_virt(ch->kpush_phys);
  for (uint32_t i = 0; i < nwords; i++)
    dst[start + i] = words[i];
  ch->kpush_cur += nwords;
  return ch->kpush_gpu_va + (uint64_t)start * (uint64_t)NV_DWORD_BYTES;
}

static inline int chan_space_ready_locked(const struct chan_slot *cs,
                                          uint32_t need_gp,
                                          uint32_t need_kwords) {
  if (chan_gpfifo_free(&cs->ch, cs->gpfifo_get_cached) < need_gp)
    return 0;
  uint32_t cur_half = (cs->ch.kpush_cur >= NV_CHAN_KPUSH_HALF_WORDS) ? 1U : 0U;
  uint32_t half_end = cur_half ? NV_CHAN_KPUSH_WORDS : NV_CHAN_KPUSH_HALF_WORDS;
  if (cs->ch.kpush_cur + need_kwords > half_end) {
    uint32_t next_half = cur_half ^ 1U;
    if (cs->kpush_half_busy[next_half] &&
        cs->gp_get_total < cs->kpush_half_gp[next_half])
      return 0;
  }
  return 1;
}

/*
 * Submit user pushbuffers bracketed by kernel-emitted host semaphore packets:
 *   0. Reserve GPFIFO ring space up front using the coherent sysmem GPGet
 *      tracker (updated by PBDMA via non-WFI host SEM_EXECUTE(RELEASE),
 *      matching upstream Linux 7.0 nvif_chanc36f_sem_release because Blackwell
 *      0xC96F/0xCA6F removed USERD.GPGet at 0x0088). If the ring is genuinely
 *      full, drop g_chan_lock (restoring IF=1) while waiting so IRQs, console,
 *      and TLB shootdowns never stall.
 *   1. Pre-submit: pack up to NV_CHAN_MAX_HW_WAITS (16) 64-bit ACQ_STRICT_GEQ
 *      waits into one kpush GP_ENTRY (INC_METHOD from NVC36F_SEM_ADDR_LO for
 *      5 contiguous dwords: ADDR_LO, ADDR_HI, PAYLOAD_LO, PAYLOAD_HI, EXECUTE).
 *   2. User pushbuffers appended verbatim as GP_ENTRYs.
 *   3. Post-submit: always emit 32-bit non-WFI GPGet semaphore release (so
 *      PBDMA reclaims GPFIFO entries as soon as it parses this submit), then
 *      optional 64-bit RELEASE | WFI_EN, SYS_MEMBAR, and NON_STALL_INTERRUPT,
 *      then ring the BAR0 doorbell.
 */
int nv_chan_submit_multi(struct nv_channel *ch, const uint64_t *push_vas,
                         const uint32_t *push_lens, uint32_t push_count,
                         const uint64_t *wait_sem_vas,
                         const uint64_t *wait_sem_vals, uint32_t wait_count,
                         uint64_t sig_sem_va, uint64_t sig_sem_val,
                         int trigger_msi, uint64_t *seqno_out) {
  if (!ch || !ch->used || wait_count > NV_CHAN_MAX_HW_WAITS) return -EINVAL;
  struct chan_slot *cs = (struct chan_slot *)ch;

  /* Count exact GP entries required so space is reserved atomically up front. */
  int l2g = (push_count > 0U && nv_gart_l2_cached_enabled() &&
             (!ch->vmm ||
              __atomic_load_n(&ch->vmm->has_l2_sysmem, __ATOMIC_ACQUIRE) != 0U));
  int has_hw_waits = 0;
  uint32_t need = 1U; /* Step 3 post-submit kpush (gpget_sem + optional sig/MSI) */
  if (wait_count > 0 && wait_sem_vas && wait_sem_vals) {
    for (uint32_t i = 0; i < wait_count; i++) {
      if (wait_sem_vas[i] != 0ULL) {
        has_hw_waits = 1;
        break;
      }
    }
  }
  if (has_hw_waits || l2g)
    need++;
  if (push_lens) {
    for (uint32_t i = 0; i < push_count; i++) {
      if ((push_lens[i] & ~NV_CHAN_PUSH_NO_PREFETCH) > 0U)
        need++;
    }
  }
  if (need >= NV_CHAN_GPFIFO_NUM)
    return -EINVAL;

  uint32_t need_kwords = NVC36F_SIG_MSI_MAX_WORDS;
  if (has_hw_waits)
    need_kwords += wait_count * NVC36F_SEM_PKT_WORDS;
  if (l2g)
    need_kwords += 3U * NVC36F_MEM_OP_PKT_WORDS;

  uint64_t fl = spinlock_acquire_irqsave(&g_chan_lock);
  if (!ch->used) {
    spinlock_release_irqrestore(&g_chan_lock, fl);
    return -EINVAL;
  }

  /* Ensure `need` free GPFIFO slots AND kpush half availability; refresh from
   * coherent RAM (~2 ns) first, and drop g_chan_lock (IF=1) if PBDMA needs
   * time to drain. Never break out and clobber live GPFIFO/kpush entries. */
  if (!chan_space_ready_locked(cs, need, need_kwords)) {
    chan_refresh_gp_get_locked(cs);
    if (!chan_space_ready_locked(cs, need, need_kwords)) {
      extern void vm_arch_tlb_poll(void);
      uint64_t wt0 = timer_get_ns();
      uint64_t deadline_us = timer_get_us() + NV_GPFIFO_SPACE_TIMEOUT_US;
      int timed_out = 0;
      for (;;) {
        spinlock_release_irqrestore(&g_chan_lock, fl);
        vm_arch_tlb_poll();
        for (int k = 0; k < NV_GPFIFO_POLL_PAUSE_ITERS; k++)
          __asm__ volatile("pause");
        fl = spinlock_acquire_irqsave(&g_chan_lock);
        if (!ch->used) {
          spinlock_release_irqrestore(&g_chan_lock, fl);
          return -EINVAL;
        }
        chan_refresh_gp_get_locked(cs);
        if (chan_space_ready_locked(cs, need, need_kwords))
          break;
        if (timer_get_us() >= deadline_us) {
          timed_out = 1;
          break;
        }
      }
      uint64_t wt1 = timer_get_ns();
      __atomic_add_fetch(&g_chan_gpfifo_waits, 1ULL, __ATOMIC_RELAXED);
      if (wt1 > wt0)
        __atomic_add_fetch(&g_chan_gpfifo_wait_ns, wt1 - wt0, __ATOMIC_RELAXED);
      if (timed_out) {
        uint32_t chid = ch->chid;
        uint32_t gp_get = cs->gpfifo_get_cached;
        uint32_t gp_put = ch->gpfifo_put;
        uint32_t kcur = ch->kpush_cur;
        spinlock_release_irqrestore(&g_chan_lock, fl);
        static uint32_t gpf_to_warns = 0;
        if (gpf_to_warns++ < NV_CHAN_ERR_LOG_LIMIT) {
          uart_puts("[NV CHAN] GPFIFO/kpush full timeout ch="); print_int((int)chid);
          uart_puts(" gp="); print_int((int)gp_get);
          uart_puts("/"); print_int((int)gp_put);
          uart_puts(" need="); print_int((int)need);
          uart_puts(" kcur="); print_int((int)kcur);
          uart_puts("\n");
        }
        return -EBUSY;
      }
    }
  }

  /* Switch kpush half cleanly before emitting Step 1 & Step 3 so neither packet
   * ever wraps into a half still referenced by unconsumed GPFIFO entries. */
  {
    uint32_t cur_half = (ch->kpush_cur >= NV_CHAN_KPUSH_HALF_WORDS) ? 1U : 0U;
    uint32_t half_end = cur_half ? NV_CHAN_KPUSH_WORDS : NV_CHAN_KPUSH_HALF_WORDS;
    if (ch->kpush_cur + need_kwords > half_end) {
      uint32_t next_half = cur_half ^ 1U;
      cs->kpush_half_gp[cur_half] = cs->gp_put_total + 1ULL;
      cs->kpush_half_busy[cur_half] = 1U;
      cs->kpush_half_busy[next_half] = 0U;
      ch->kpush_cur = next_half ? NV_CHAN_KPUSH_HALF_WORDS : 0U;
    }
  }

  /* 1. Optional batched 64-bit hardware semaphore acquires + L2 sysmem invalidate. */
  if (has_hw_waits || l2g) {
    uint32_t w[(NV_CHAN_MAX_HW_WAITS * NVC36F_SEM_PKT_WORDS) +
               (3U * NVC36F_MEM_OP_PKT_WORDS)];
    uint32_t nw = 0;
    if (has_hw_waits) {
      for (uint32_t i = 0; i < wait_count; i++) {
        uint64_t va = wait_sem_vas[i];
        if (!va) continue;
        uint64_t val = wait_sem_vals[i];
        w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_SEM_ADDR_LO, NVC36F_SEM_INC_COUNT);
        w[nw++] = (uint32_t)(va & NV_U32_MASK);
        w[nw++] = (uint32_t)(va >> NV_HI32_SHIFT);
        w[nw++] = (uint32_t)(val & NV_U32_MASK);
        w[nw++] = (uint32_t)(val >> NV_HI32_SHIFT);
        w[nw++] = NVC36F_SEM_OP_ACQ_STRICT_GEQ | NVC36F_SEM_ACQ_SWITCH_TSG_EN |
                  NVC36F_SEM_PAYLOAD_64BIT;
      }
    }
    if (l2g) {
      /* Bracket L2_SYSMEM_INVALIDATE with SYS_MEMBAR (OpenRM uvm_ampere_host.c). */
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_MEM_OP_A, NVC36F_MEM_OP_INC_COUNT);
      w[nw++] = 0U;
      w[nw++] = 0U;
      w[nw++] = NVC36F_MEM_OP_C_SYS_MEMBAR;
      w[nw++] = NVC36F_MEM_OP_D_OP_MEMBAR;
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_MEM_OP_A, NVC36F_MEM_OP_INC_COUNT);
      w[nw++] = 0U;
      w[nw++] = 0U;
      w[nw++] = 0U;
      w[nw++] = NVC36F_MEM_OP_D_OP_L2_SYSMEM_INVALIDATE;
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_MEM_OP_A, NVC36F_MEM_OP_INC_COUNT);
      w[nw++] = 0U;
      w[nw++] = 0U;
      w[nw++] = NVC36F_MEM_OP_C_SYS_MEMBAR;
      w[nw++] = NVC36F_MEM_OP_D_OP_MEMBAR;
    }
    if (nw > 0) {
      uint64_t pb = kpush_emit_words(cs, w, nw);
      gpfifo_append(cs, pb, nw * NV_DWORD_BYTES, 0, 0);
    }
  }

  /* 2. User command pushbuffers (LEVEL_SUBROUTINE matches Linux nvif_chan506f). */
  int first_pb_synced = 0;
  for (uint32_t i = 0; i < push_count; i++) {
    if (!push_lens) break;
    uint32_t raw_len = push_lens[i];
    uint32_t bytes = raw_len & ~NV_CHAN_PUSH_NO_PREFETCH;
    if (bytes > 0U) {
      int sync_wait = ((raw_len & NV_CHAN_PUSH_NO_PREFETCH) != 0U) ||
                      ((l2g || has_hw_waits) && !first_pb_synced);
      first_pb_synced = 1;
      ch->last_pb_va = push_vas[i];
      ch->last_pb_bytes = bytes;
      gpfifo_append(cs, push_vas[i], bytes, sync_wait, 1);
    }
  }

  /* 3. Post-submit GPGet release (WFI=DIS) + L2 flush + WFI sem + SYS_MEMBAR + MSI. */
  {
    uint32_t w[NVC36F_SIG_MSI_MAX_WORDS];
    uint32_t nw = 0;
    uint32_t post_gp_get = (ch->gpfifo_put + 1U) & (NV_CHAN_GPFIFO_NUM - 1U);
    if (cs->gpget_sem_gpu_va != 0ULL) {
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_SEM_ADDR_LO, NVC36F_SEM_INC_COUNT);
      w[nw++] = (uint32_t)(cs->gpget_sem_gpu_va & NV_U32_MASK);
      w[nw++] = (uint32_t)(cs->gpget_sem_gpu_va >> NV_HI32_SHIFT);
      w[nw++] = post_gp_get;
      w[nw++] = 0U;
      w[nw++] = NVC36F_SEM_OP_RELEASE; /* 32-bit, WFI=DIS (nvif_chanc36f_sem_release) */
    }
    if (l2g) {
      /*
       * Always flush dirty L2 lines when VOL=0 GART caching is enabled, even
       * when sig_sem_va == 0: L2_SYSMEM_INVALIDATE (0x0E) only drops clean
       * lines, so leaving 3D/Compute writes dirty in L2 corrupts subsequent
       * CPU-written descriptors/pushbuffers in the same GART BO.
       */
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_WFI, 1U);
      w[nw++] = NVC36F_WFI_SCOPE_ALL;
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_MEM_OP_A, NVC36F_MEM_OP_INC_COUNT);
      w[nw++] = 0U;
      w[nw++] = 0U;
      w[nw++] = 0U;
      w[nw++] = NVC36F_MEM_OP_D_OP_L2_FLUSH_DIRTY;
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_MEM_OP_A, NVC36F_MEM_OP_INC_COUNT);
      w[nw++] = 0U;
      w[nw++] = 0U;
      w[nw++] = NVC36F_MEM_OP_C_SYS_MEMBAR;
      w[nw++] = NVC36F_MEM_OP_D_OP_MEMBAR;
    }
    if (sig_sem_va != 0) {
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_SEM_ADDR_LO, NVC36F_SEM_INC_COUNT);
      w[nw++] = (uint32_t)(sig_sem_va & NV_U32_MASK);
      w[nw++] = (uint32_t)(sig_sem_va >> NV_HI32_SHIFT);
      w[nw++] = (uint32_t)(sig_sem_val & NV_U32_MASK);
      w[nw++] = (uint32_t)(sig_sem_val >> NV_HI32_SHIFT);
      w[nw++] = NVC36F_SEM_OP_RELEASE | NVC36F_SEM_RELEASE_WFI_EN |
                NVC36F_SEM_PAYLOAD_64BIT;
    }
    int emitted_done_sem = 0;
    if (first_pb_synced && cs->done_sem_gpu_va != 0ULL) {
      uint64_t done_val = cs->done_sem_next++;
      cs->done_sem_seq = done_val;
      uint32_t done_exec = NVC36F_SEM_OP_RELEASE | NVC36F_SEM_PAYLOAD_64BIT;
      if (sig_sem_va == 0ULL && !l2g)
        done_exec |= NVC36F_SEM_RELEASE_WFI_EN;
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_SEM_ADDR_LO, NVC36F_SEM_INC_COUNT);
      w[nw++] = (uint32_t)(cs->done_sem_gpu_va & NV_U32_MASK);
      w[nw++] = (uint32_t)(cs->done_sem_gpu_va >> NV_HI32_SHIFT);
      w[nw++] = (uint32_t)(done_val & NV_U32_MASK);
      w[nw++] = (uint32_t)(done_val >> NV_HI32_SHIFT);
      w[nw++] = done_exec;
      emitted_done_sem = 1;
    }
    if ((trigger_msi && (sig_sem_va != 0 || emitted_done_sem)) ||
        (!trigger_msi && emitted_done_sem)) {
      /*
       * Order coherent sysmem semaphore writes globally before raising the
       * non-stall interrupt (matches upstream Linux gv100_fence_emit32()), or
       * before CPU synchronous-unmap polling observes done_sem on sig_count==0
       * submits.
       */
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_MEM_OP_A, NVC36F_MEM_OP_INC_COUNT);
      w[nw++] = 0U;
      w[nw++] = 0U;
      w[nw++] = NVC36F_MEM_OP_C_SYS_MEMBAR;
      w[nw++] = NVC36F_MEM_OP_D_OP_MEMBAR;
    }
    if (trigger_msi) {
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_NON_STALL_INTERRUPT, NVC36F_MSI_INC_COUNT);
      w[nw++] = 0;
    }
    if (nw > 0) {
      uint64_t pb = kpush_emit_words(cs, w, nw);
      gpfifo_append(cs, pb, nw * NV_DWORD_BYTES, 0, 0);
    }
  }

  uint64_t seq = ++ch->next_seqno;
  chan_doorbell_kick(cs);
  spinlock_release_irqrestore(&g_chan_lock, fl);

  if (seqno_out) *seqno_out = seq;
  return 0;
}

int nv_chan_submit(struct nv_channel *ch, const uint64_t *push_vas,
                   const uint32_t *push_lens, uint32_t push_count,
                   uint64_t wait_sem_va, uint64_t wait_sem_val,
                   uint64_t sig_sem_va, uint64_t sig_sem_val,
                   int trigger_msi, uint64_t *seqno_out) {
  return nv_chan_submit_multi(ch, push_vas, push_lens, push_count,
                              &wait_sem_va, &wait_sem_val,
                              wait_sem_va != 0 ? 1U : 0U,
                              sig_sem_va, sig_sem_val, trigger_msi, seqno_out);
}

/* ---- M3 Kernel Self-Test: Copy Engine Sysmem -> VRAM -> Sysmem + MSI ---- */

static uint32_t ce_emit_copy(uint32_t *dst, uint64_t src_va, uint64_t dst_va,
                             uint32_t bytes) {
  uint32_t n = 0;
  /* Contiguous INC_METHOD block: OFFSET_IN_UPPER/LOWER, OFFSET_OUT_UPPER/LOWER,
   * PITCH_IN/OUT, LINE_LENGTH_IN, LINE_COUNT. */
  dst[n++] = push_hdr_inc(NV_SUBCH_CE, NVA0B5_OFFSET_IN_UPPER, NVA0B5_DMA_SETUP_INC_COUNT);
  dst[n++] = (uint32_t)(src_va >> NV_HI32_SHIFT);
  dst[n++] = (uint32_t)(src_va & NV_U32_MASK);
  dst[n++] = (uint32_t)(dst_va >> NV_HI32_SHIFT);
  dst[n++] = (uint32_t)(dst_va & NV_U32_MASK);
  dst[n++] = bytes;
  dst[n++] = bytes;
  dst[n++] = bytes;
  dst[n++] = 1U; /* LINE_COUNT = 1 (1D linear copy) */
  dst[n++] = push_hdr_inc(NV_SUBCH_CE, NVA0B5_LAUNCH_DMA, 1U);
  dst[n++] = NVA0B5_LAUNCH_DMA_NON_PIPELINED | NVA0B5_LAUNCH_DMA_FLUSH_EN |
             NVA0B5_LAUNCH_DMA_SRC_PITCH | NVA0B5_LAUNCH_DMA_DST_PITCH;
  return n;
}

/*
 * Wait briefly (up to 1 ms) for the non-stall MSI to arrive after the coherent
 * sysmem semaphore becomes visible to the CPU, avoiding a false msi_delta=0 on
 * fast PCIe completions. If no MSI arrives, dump VFN TOP/REARM and any active
 * leaf pending/enable masks to pinpoint where delivery stalled.
 */
static uint64_t chan_wait_msi_or_diag(const struct nv_hw_info *hw,
                                      const char *tag, uint64_t msi_before) {
  static constexpr uint64_t SELFTEST_MSI_SETTLE_US = 1000ULL;
  static constexpr uint32_t VFN_LEAVES_ADA         = 8U;
  static constexpr uint32_t VFN_LEAVES_HOPPER_PLUS = 16U;
  static constexpr int      MSI_POLL_PAUSE_ITERS   = 32;

  uint64_t t0 = timer_get_us();
  uint64_t cur = nv_sync_irq_count();
  while (cur == msi_before && (timer_get_us() - t0) < SELFTEST_MSI_SETTLE_US) {
    for (int i = 0; i < MSI_POLL_PAUSE_ITERS; i++)
      __asm__ volatile("pause");
    cur = nv_sync_irq_count();
  }
  if (cur == msi_before && hw && hw->bar0) {
    uint32_t leaves = nv_arch_is_hopper_plus(hw->arch)
                          ? VFN_LEAVES_HOPPER_PLUS
                          : VFN_LEAVES_ADA;
    uint32_t top = nv_rd32(NV_VFN_CPU_INTR_TOP);
    uint32_t top_en = nv_rd32(NV_VFN_CPU_INTR_REARM);
    uart_puts(tag);
    uart_puts(" VFN MSI=0 top=0x"); uart_print_hex(top);
    uart_puts(" en=0x"); uart_print_hex(top_en);
    for (uint32_t i = 0; i < leaves; i++) {
      uint32_t pend = nv_rd32(NV_VFN_CPU_INTR_LEAF(i));
      uint32_t len = nv_rd32(NV_VFN_CPU_INTR_LEAF_EN_SET(i));
      if (pend || len) {
        uart_puts(" L"); print_int((int)i);
        uart_puts("=0x"); uart_print_hex(pend);
        uart_puts("/0x"); uart_print_hex(len);
      }
    }
    uart_puts("\n");
  }
  return cur;
}

int nv_chan_selftest_ce(void) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->ready || !hw->gsp_ready) {
    uart_puts("[NV M3] selftest skipped (no GSP-ready GPU)\n");
    return -ENODEV;
  }

  uart_puts("[NV M3] Running Copy Engine DMA Sysmem->VRAM->Sysmem self-test...\n");
  if (nv_sync_init() != 0)
    return -EIO;

  struct nv_vmm vmm;
  if (nv_mmu_create_vmm(&vmm, 0, 1, 0, 0) != 0)
    return -ENOMEM;

  struct nv_gart_bo src_bo, dst_bo, pb_bo;
  uint64_t vram_pa = 0;
  int rc = -ENOMEM;
  struct nv_channel *ch = 0;
  uint32_t sem_slot = 0;
  uint64_t sem_va = 0;

  if (nv_gart_alloc(NV_PAGE_4K, 1, &src_bo) != 0) goto out_vmm;
  if (nv_gart_alloc(NV_PAGE_4K, 1, &dst_bo) != 0) goto out_src;
  if (nv_gart_alloc(NV_PAGE_4K, 1, &pb_bo) != 0) goto out_dst;
  if (nv_vram_alloc(NV_PAGE_4K, NV_PAGE_4K, &vram_pa) != 0) goto out_pb;

  constexpr uint64_t SRC_VA              = 0x10000000ULL;
  constexpr uint64_t DST_VA              = 0x10100000ULL;
  constexpr uint64_t VRM_VA              = 0x10200000ULL;
  constexpr uint64_t PB_VA               = 0x10300000ULL;
  constexpr uint64_t GR_PB_VA            = 0x10400000ULL;
  constexpr uint32_t TEST_DWORDS         = (uint32_t)(NV_PAGE_4K / (uint64_t)NV_DWORD_BYTES);
  constexpr uint32_t TEST_PATTERN_BASE   = 0xA55A0000U;
  constexpr uint32_t TEST_PATTERN_STRIDE = 0x01010101U;
  constexpr uint64_t CE_SEM_TARGET       = 0x123456789ABCDEF0ULL;
  constexpr uint64_t GR_SEM_TARGET       = 0xCAFE000000000001ULL;
  constexpr uint64_t SELFTEST_TIMEOUT_US = 2000000ULL;
  constexpr uint32_t GR_PB_WORDS         = 2U;

  if ((rc = nv_mmu_map_range(&vmm, SRC_VA, NV_PAGE_4K, NV_PAGE_4K,
                             NV_MEM_TARGET_SYSMEM, src_bo.contig_phys, &src_bo, 0, 0, 0, 0)) != 0 ||
      (rc = nv_mmu_map_range(&vmm, DST_VA, NV_PAGE_4K, NV_PAGE_4K,
                             NV_MEM_TARGET_SYSMEM, dst_bo.contig_phys, &dst_bo, 0, 0, 0, 0)) != 0 ||
      (rc = nv_mmu_map_range(&vmm, VRM_VA, NV_PAGE_4K, NV_PAGE_4K,
                             NV_MEM_TARGET_VRAM, vram_pa, 0, 0, 0, 0, 0)) != 0 ||
      (rc = nv_mmu_map_range(&vmm, PB_VA, NV_PAGE_4K, NV_PAGE_4K,
                             NV_MEM_TARGET_SYSMEM, pb_bo.contig_phys, &pb_bo, 0, 0, 0, 0)) != 0)
    goto out_vram;

  volatile uint32_t *src = (volatile uint32_t *)phys_to_virt(src_bo.contig_phys);
  volatile uint32_t *dst = (volatile uint32_t *)phys_to_virt(dst_bo.contig_phys);
  for (uint32_t i = 0; i < TEST_DWORDS; i++) {
    src[i] = TEST_PATTERN_BASE ^ (i * TEST_PATTERN_STRIDE);
    dst[i] = 0;
  }

  rc = nv_chan_create(&vmm, NV2080_ENGINE_TYPE_COPY0, &ch);
  if (rc != 0) {
    uart_puts("[NV M3] selftest nv_chan_create failed rc=");
    print_int(rc);
    uart_puts("\n");
    goto out_vram;
  }

  uint32_t ce_cls = default_ce_class(hw);
  uint32_t actual_ce_cls = ce_cls;
  uint32_t hCe = alloc_rm_handle();
  rc = nv_chan_alloc_engine_obj(ch, hCe, ce_cls);
  if (rc != 0) {
    const uint32_t ce_fallbacks[] = {
      BLACKWELL_DMA_COPY_B,
      BLACKWELL_DMA_COPY_A,
      HOPPER_DMA_COPY_A,
      AMPERE_DMA_COPY_B,
    };
    for (uint32_t i = 0; i < sizeof(ce_fallbacks) / sizeof(ce_fallbacks[0]); i++) {
      if (ce_fallbacks[i] == ce_cls) continue;
      actual_ce_cls = ce_fallbacks[i];
      rc = nv_chan_alloc_engine_obj(ch, hCe, actual_ce_cls);
      if (rc == 0) break;
    }
  }
  if (rc != 0) {
    uart_puts("[NV M3] selftest alloc_engine_obj failed rc=");
    print_int(rc);
    uart_puts("\n");
    goto out_ch;
  }

  rc = nv_sync_alloc_sem_slot(&sem_va, &sem_slot);
  if (rc != 0) {
    uart_puts("[NV M3] selftest alloc_sem_slot failed rc=");
    print_int(rc);
    uart_puts("\n");
    goto out_ch;
  }

  uart_puts("[NV M3] chan ready eng=");
  print_int((int)ch->engine_type);
  uart_puts(" tok=0x");
  uart_print_hex(ch->doorbell_token);
  uart_puts(" ce=0x");
  uart_print_hex(actual_ce_cls);
  uart_puts("\n");

  uint32_t *pb = (uint32_t *)phys_to_virt(pb_bo.contig_phys);
  uint32_t nw = 0;
  /* Subchannel 4 SET_OBJECT (0x0000) takes the 16-bit engine class ID (not hCe). */
  pb[nw++] = push_hdr_inc(NV_SUBCH_CE, NVC56F_SET_OBJECT, 1U);
  pb[nw++] = actual_ce_cls;
  nw += ce_emit_copy(&pb[nw], SRC_VA, VRM_VA, (uint32_t)NV_PAGE_4K);
  nw += ce_emit_copy(&pb[nw], VRM_VA, DST_VA, (uint32_t)NV_PAGE_4K);

  nv_mmu_flush_tlb(&vmm);

  uint64_t msi_before = nv_sync_irq_count();
  uint64_t t0_ns = nv_ptimer_read();
  uint32_t pb_bytes = nw * NV_DWORD_BYTES;
  rc = nv_chan_submit(ch, &PB_VA, &pb_bytes, 1, 0, 0, sem_va, CE_SEM_TARGET, 1, 0);
  if (rc != 0) goto out_sem;

  rc = nv_sync_wait_sem_slot(sem_slot, CE_SEM_TARGET, SELFTEST_TIMEOUT_US);
  uint64_t t1_ns = nv_ptimer_read();
  if (rc != 0) {
    struct chan_slot *cs = (struct chan_slot *)ch;
    volatile uint32_t *u = (volatile uint32_t *)cs->userd_va;
    uint32_t bar2_get = u ? u[NV_USERD_GP_GET >> NV_DWORD_SHIFT] : NV_DIAG_SENTINEL_NO_USERD;
    uint32_t bar2_put = u ? u[NV_USERD_GP_PUT >> NV_DWORD_SHIFT] : NV_DIAG_SENTINEL_NO_USERD;
    uint32_t pram_get = NV_DIAG_SENTINEL_NO_PRAMIN;
    uint32_t pram_put = NV_DIAG_SENTINEL_NO_PRAMIN;
    if (!cs->userd_sys_bo.contig_phys) {
      nv_pramin_read(ch->userd_phys + NV_USERD_GP_GET, &pram_get, NV_DWORD_BYTES);
      nv_pramin_read(ch->userd_phys + NV_USERD_GP_PUT, &pram_put, NV_DWORD_BYTES);
    }
    uart_puts("[NV M3] selftest TIMEOUT waiting on CE semaphore!\n");
    uart_puts("[NV M3] DIAG userd_sys="); print_int(cs->userd_sys_bo.contig_phys != 0);
    uart_puts(" gp_put_sw="); print_int((int)ch->gpfifo_put);
    uart_puts(" bar2_get=0x"); uart_print_hex(bar2_get);
    uart_puts(" bar2_put=0x"); uart_print_hex(bar2_put);
    uart_puts(" pram_get=0x"); uart_print_hex(pram_get);
    uart_puts(" pram_put=0x"); uart_print_hex(pram_put);
    uart_puts(" sem=0x"); uart_print_hex(nv_sync_read_sem(sem_slot));
    uart_puts(" irq_cnt="); print_int((int)nv_sync_irq_count());
    uart_puts("\n[NV M3] MMU fault status=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_FAULT_STATUS));
    uart_puts(" lo=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_FAULT_ADDR_LO));
    uart_puts(" hi=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_FAULT_ADDR_HI));
    uart_puts(" info=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_FAULT_INFO));
    uart_puts(" finst_lo=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_FAULT_INST_LO));
    uart_puts(" finst_hi=0x"); uart_print_hex(nv_rd32(NV_VFN_MMU_FAULT_INST_HI));
    uart_puts("\n");
    {
      uint64_t i200 = 0, i208 = 0, i298 = 0, i2a0 = 0, i2a8 = 0;
      if (!ch->inst_sysmem && ch->inst_phys) {
        nv_pramin_read(ch->inst_phys + NV_RAMIN_PDB_OFF, &i200, (uint32_t)sizeof(i200));
        nv_pramin_read(ch->inst_phys + NV_RAMIN_ADR_LIMIT_OFF, &i208, (uint32_t)sizeof(i208));
        nv_pramin_read(ch->inst_phys + NV_RAMIN_SC_PDB_VALID_OFF, &i298, (uint32_t)sizeof(i298));
        nv_pramin_read(ch->inst_phys + NV_RAMIN_SC_PDB_BASE_OFF, &i2a0, (uint32_t)sizeof(i2a0));
        nv_pramin_read(ch->inst_phys + NV_RAMIN_SC_PDB_BASE_OFF + sizeof(uint64_t),
                       &i2a8, (uint32_t)sizeof(i2a8));
      }
      uint64_t gpte = 0, gpa = 0;
      uint32_t gpg = 0;
      int gsys = 0;
      int grc = nv_mmu_lookup_pte(&vmm, ch->gpfifo_gpu_va, &gpte, &gpa, &gpg, &gsys);
      uart_puts("[NV M3] INST pa=0x"); uart_print_hex(ch->inst_phys);
      uart_puts(" pdb=0x"); uart_print_hex(vmm.pdb_phys);
      uart_puts(" pdb_sys="); print_int(vmm.pdb_sysmem);
      uart_puts(" 200=0x"); uart_print_hex(i200);
      uart_puts(" 208=0x"); uart_print_hex(i208);
      uart_puts(" 298=0x"); uart_print_hex(i298);
      uart_puts(" 2a0=0x"); uart_print_hex(i2a0);
      uart_puts(" 2a8=0x"); uart_print_hex(i2a8);
      uart_puts("\n[NV M3] GPFIFO_PTE rc="); print_int(grc);
      uart_puts(" pte=0x"); uart_print_hex(gpte);
      uart_puts(" pa=0x"); uart_print_hex(gpa);
      uart_puts(" sys="); print_int(gsys);
      uart_puts("\n");
    }
    nv_bar2_dump_debug(cs->userd_bar2_off);
    nv_gsp_dump_logs();
    goto out_sem;
  }
  uint64_t msi_after = chan_wait_msi_or_diag(hw, "[NV M3]", msi_before);
  uint64_t lat_us = (t1_ns >= t0_ns) ? ((t1_ns - t0_ns) / NV_NS_PER_US) : 0ULL;

  for (uint32_t i = 0; i < TEST_DWORDS; i++) {
    if (dst[i] != src[i]) {
      uart_puts("[NV M3] selftest DATA MISMATCH at dword ");
      print_int((int)i);
      uart_puts("\n");
      rc = -EIO;
      goto out_sem;
    }
  }

  uart_puts("[NV M3] Copy Engine DMA Sysmem->VRAM->Sysmem + 64-bit sem PASS (msi_delta=");
  print_int((int)(msi_after - msi_before));
  uart_puts(", latency_us=");
  print_int((int)lat_us);
  uart_puts(", gpget=");
  print_int((int)chan_read_gp_get((const struct chan_slot *)ch));
  uart_puts("/");
  print_int((int)ch->gpfifo_put);
  uart_puts(")\n");

  /*
   * Keep GART sysmem mappings VOL=1 coherent (L2-bypass, matching Linux Nouveau
   * gp100_vmm_valid and Blackwell): multi-queue Vulkan HOST_COHERENT slabs
   * share host-visible staging/descriptor memory across concurrent CE/GR queues
   * and CPU writes, where VOL=0 L2 caching causes stale dirty-line hazards.
   */
  nv_gart_l2_cached_set(0);
  uart_puts("[NV M3] GART sysmem: VOL=1 coherent (L2-bypass, Linux Nouveau)\n");

  /* M4: Verify GR golden context + channel PROMOTE_CTX + 3D class + sem + MSI. */
  struct nv_gart_bo gr_pb_bo = {0};
  struct nv_channel *gr_ch = 0;
  uint32_t gr_sem_slot = 0;
  uint64_t gr_sem_va = 0;
  if (nv_gart_alloc(NV_PAGE_4K, 1, &gr_pb_bo) == 0 &&
      nv_mmu_map_range(&vmm, GR_PB_VA, NV_PAGE_4K, NV_PAGE_4K,
                       NV_MEM_TARGET_SYSMEM, gr_pb_bo.contig_phys,
                       &gr_pb_bo, 0, 0, 0, 0) == 0 &&
      nv_chan_create(&vmm, NV2080_ENGINE_TYPE_GRAPHICS, &gr_ch) == 0 &&
      nv_sync_alloc_sem_slot(&gr_sem_va, &gr_sem_slot) == 0) {
    uint32_t gr_cls = default_gr_class(hw);
    uint32_t hGr = alloc_rm_handle();
    rc = nv_chan_alloc_engine_obj(gr_ch, hGr, gr_cls);
    if (rc != 0) {
      uart_puts("[NV M4] GR selftest alloc 0x"); uart_print_hex(gr_cls);
      uart_puts(" FAIL rc="); print_int(rc);
      uart_puts("\n");
    } else {
      uint32_t *gpb = (uint32_t *)phys_to_virt(gr_pb_bo.contig_phys);
      gpb[0] = push_hdr_inc(NV_SUBCH_3D, NVC56F_SET_OBJECT, 1U);
      gpb[1] = gr_cls;
      nv_mmu_flush_tlb(&vmm);

      uint64_t gm0 = nv_sync_irq_count();
      uint64_t gt0 = nv_ptimer_read();
      uint32_t gpb_bytes = GR_PB_WORDS * NV_DWORD_BYTES;
      rc = nv_chan_submit(gr_ch, &GR_PB_VA, &gpb_bytes, 1, 0, 0,
                          gr_sem_va, GR_SEM_TARGET, 1, 0);
      if (rc == 0)
        rc = nv_sync_wait_sem_slot(gr_sem_slot, GR_SEM_TARGET, SELFTEST_TIMEOUT_US);
      uint64_t gt1 = nv_ptimer_read();
      uint64_t gm1 = (rc == 0)
                         ? chan_wait_msi_or_diag(hw, "[NV M4]", gm0)
                         : nv_sync_irq_count();
      if (rc == 0) {
        uint64_t glat = (gt1 >= gt0) ? ((gt1 - gt0) / NV_NS_PER_US) : 0ULL;
        uart_puts("[NV M4] GR chan+0x"); uart_print_hex(gr_cls);
        uart_puts("+sem PASS (msi_delta=");
        print_int((int)(gm1 - gm0));
        uart_puts(", latency_us=");
        print_int((int)glat);
        uart_puts(")\n");
      } else {
        uart_puts("[NV M4] GR selftest TIMEOUT/FAIL rc="); print_int(rc);
        uart_puts("\n");
        nv_chan_dump_active_debug();
      }
    }
  } else {
    rc = rc ? rc : -EIO;
    uart_puts("[NV M4] GR selftest setup FAIL rc="); print_int(rc); uart_puts("\n");
  }
  if (gr_sem_slot) nv_sync_free_sem_slot(gr_sem_slot);
  if (gr_ch) nv_chan_destroy(gr_ch);
  if (gr_pb_bo.contig_phys) {
    nv_mmu_unmap_range(&vmm, GR_PB_VA, NV_PAGE_4K);
    nv_gart_free(&gr_pb_bo);
  }

out_sem:
  nv_sync_free_sem_slot(sem_slot);
out_ch:
  nv_chan_destroy(ch);
out_vram:
  nv_vram_free(vram_pa, NV_PAGE_4K);
out_pb:
  nv_gart_free(&pb_bo);
out_dst:
  nv_gart_free(&dst_bo);
out_src:
  nv_gart_free(&src_bo);
out_vmm:
  nv_chan_unbind_vmm(&vmm);
  nv_mmu_destroy_vmm(&vmm);
  return rc;
}

void nv_chan_diag_lookup_fault(uint64_t inst_pa, uint64_t fault_va) {
  static constexpr uint64_t FAULT_PAGE_MASK   = ~0xFFFULL;
  static constexpr uint32_t FAULT_AT_MASK     = 0x7U;
  static constexpr uint32_t FAULT_AP_MASK     = 0x3U;
  static constexpr uint32_t FAULT_TYPE_MASK   = 0x1FU;
  static constexpr uint32_t FAULT_CLI_SHIFT   = 8U;
  static constexpr uint32_t FAULT_CLI_MASK    = 0x7FU;
  static constexpr uint32_t FAULT_ACC_SHIFT   = 16U;
  static constexpr uint32_t FAULT_ACC_MASK    = 0xFU;
  static constexpr uint32_t FAULT_GPC_SHIFT   = 24U;
  static constexpr uint32_t FAULT_GPC_MASK    = 0x1FU;
  static constexpr uint32_t FAULT_VALID_SHIFT = 31U;
  static constexpr uint32_t MAX_UNIQUE_VMMS   = 8U;

  const struct nv_hw_info *hw = nv_get_hw_info();
  if (hw && hw->ready && hw->bar0) {
    uint32_t fstat = nv_rd32(NV_VFN_MMU_FAULT_STATUS);
    uint32_t flo   = nv_rd32(NV_VFN_MMU_FAULT_ADDR_LO);
    uint32_t fhi   = nv_rd32(NV_VFN_MMU_FAULT_ADDR_HI);
    uint32_t ilo   = nv_rd32(NV_VFN_MMU_FAULT_INST_LO);
    uint32_t ihi   = nv_rd32(NV_VFN_MMU_FAULT_INST_HI);
    uint32_t finfo = nv_rd32(NV_VFN_MMU_FAULT_INFO);

    uint64_t hw_va = ((uint64_t)fhi << NV_HI32_SHIFT) | ((uint64_t)flo & FAULT_PAGE_MASK);
    uint64_t hw_inst = ((uint64_t)ihi << NV_HI32_SHIFT) | ((uint64_t)ilo & FAULT_PAGE_MASK);
    if (!fault_va) fault_va = hw_va;
    if (!inst_pa) inst_pa = hw_inst;

    uart_puts("[NV FAULT] st=0x"); uart_print_hex(fstat);
    uart_puts(" va=0x"); uart_print_hex(hw_va);
    uart_puts("(at="); print_int((int)(flo & FAULT_AT_MASK));
    uart_puts(") inst=0x"); uart_print_hex(hw_inst);
    uart_puts("(ap="); print_int((int)(ilo & FAULT_AP_MASK));
    uart_puts(") info=0x"); uart_print_hex(finfo);
    uart_puts("(t="); print_int((int)(finfo & FAULT_TYPE_MASK));
    uart_puts(" c=0x"); uart_print_hex((finfo >> FAULT_CLI_SHIFT) & FAULT_CLI_MASK);
    uart_puts(" a="); print_int((int)((finfo >> FAULT_ACC_SHIFT) & FAULT_ACC_MASK));
    uart_puts(" g="); print_int((int)((finfo >> FAULT_GPC_SHIFT) & FAULT_GPC_MASK));
    uart_puts(" v="); print_int((int)(finfo >> FAULT_VALID_SHIFT));
    uart_puts(")\n");
  }

  if (!fault_va || !g_chan_subsys_init)
    return;

  struct fault_walk_rec {
    uint32_t chid;
    int      matched_inst;
    int      rc;
    int      sparse;
    int      sys;
    uint32_t pg;
    uint64_t pte;
    uint64_t pa;
  };
  struct fault_walk_rec recs[MAX_UNIQUE_VMMS];
  uint32_t nrecs = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_chan_lock);
  struct nv_vmm *seen[MAX_UNIQUE_VMMS] = {0};
  uint32_t nseen = 0;
  int matched = 0;
  for (uint32_t pass = 0; pass < 2U; pass++) {
    for (uint32_t i = 0; i < NV_CHAN_MAX; i++) {
      if (!g_chans[i].ch.used || !g_chans[i].ch.vmm)
        continue;
      struct nv_channel *ch = &g_chans[i].ch;
      if (pass == 0U) {
        if (!inst_pa || ch->inst_phys != inst_pa)
          continue;
        matched = 1;
      } else {
        if (matched)
          break;
        int dup = 0;
        for (uint32_t s = 0; s < nseen; s++) {
          if (seen[s] == ch->vmm) { dup = 1; break; }
        }
        if (dup || nseen >= MAX_UNIQUE_VMMS)
          continue;
        seen[nseen++] = ch->vmm;
      }
      if (nrecs >= MAX_UNIQUE_VMMS)
        break;
      struct fault_walk_rec *r = &recs[nrecs++];
      r->chid = ch->chid;
      r->matched_inst = (pass == 0U) ? 1 : 0;
      r->pte = 0;
      r->pa = 0;
      r->pg = 0;
      r->sys = 0;
      r->sparse = 0;
      r->rc = nv_mmu_inspect_va(ch->vmm, fault_va, &r->pte, &r->pa,
                                &r->pg, &r->sys, &r->sparse);
    }
  }
  spinlock_release_irqrestore(&g_chan_lock, fl);

  for (uint32_t i = 0; i < nrecs; i++) {
    const struct fault_walk_rec *r = &recs[i];
    uart_puts("[NV FAULT] pte_walk ch="); print_int((int)r->chid);
    uart_puts(r->matched_inst ? "(inst_match)" : "(scan)");
    uart_puts(" va="); uart_print_hex(fault_va);
    uart_puts(" rc="); print_int(r->rc);
    uart_puts(" sparse="); print_int(r->sparse);
    uart_puts(" pte="); uart_print_hex(r->pte);
    uart_puts(" pa="); uart_print_hex(r->pa);
    uart_puts(" pg="); uart_print_hex(r->pg);
    uart_puts(" sys="); print_int(r->sys);
    uart_puts("\n");
  }
}

/*
 * Query GSP-RM's cached per-channel MMU fault descriptor via
 * NV906F_CTRL_CMD_GET_MMU_FAULT_INFO (0x906F0106) and inspect the reported
 * fault VA (and first non-zero shaderProgramVA) in the channel's GPU VMM.
 *
 * LOCK CONTRACT: MUST ONLY be called outside g_rpc_lock and g_chan_lock.
 */
void nv_chan_query_mmu_fault_info(uint32_t target_chid) {
  static constexpr uint32_t MAX_QUERY_CHANS = 8U;
  if (!g_chan_subsys_init)
    return;
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->ready || !hw->gsp_ready)
    return;

  struct chan_query_snap {
    uint32_t slot;
    uint32_t chid;
    uint32_t engine_type;
    uint32_t rm_client;
    uint32_t rm_chan;
  };
  struct chan_query_snap snaps[MAX_QUERY_CHANS];
  uint32_t nsnaps = 0;

  uint64_t fl = spinlock_acquire_irqsave(&g_chan_lock);
  for (uint32_t pass = 0; pass < 2U && nsnaps < MAX_QUERY_CHANS; pass++) {
    for (uint32_t i = 0; i < NV_CHAN_MAX && nsnaps < MAX_QUERY_CHANS; i++) {
      const struct nv_channel *ch = &g_chans[i].ch;
      if (!ch->used || !ch->rm_client || !ch->rm_chan)
        continue;
      int priority = (target_chid != 0U && ch->chid == target_chid) ||
                     (ch->engine_type == NV2080_ENGINE_TYPE_GRAPHICS);
      if ((pass == 0U) != (priority != 0))
        continue;
      snaps[nsnaps].slot = i;
      snaps[nsnaps].chid = ch->chid;
      snaps[nsnaps].engine_type = ch->engine_type;
      snaps[nsnaps].rm_client = ch->rm_client;
      snaps[nsnaps].rm_chan = ch->rm_chan;
      nsnaps++;
    }
  }
  spinlock_release_irqrestore(&g_chan_lock, fl);

  uint32_t found = 0;
  for (uint32_t i = 0; i < nsnaps; i++) {
    rm_get_mmu_fault_info_params_t fi;
    chan_zero(&fi, sizeof(fi));
    int rc = nv_gsp_rm_ctrl(snaps[i].rm_client, snaps[i].rm_chan,
                            NV906F_CTRL_CMD_GET_MMU_FAULT_INFO,
                            &fi, (uint32_t)sizeof(fi));
    if (rc != 0)
      continue;
    uint64_t fva = ((uint64_t)fi.addrHi << NV_HI32_SHIFT) | (uint64_t)fi.addrLo;
    fi.faultString[RM_MMU_FAULT_STRING_LEN - 1U] = '\0';
    uint64_t first_shader = 0;
    for (uint32_t s = 0; s < RM_MMU_FAULT_SHADER_VAS; s++) {
      if (fi.shaderProgramVA[s] != 0ULL) {
        first_shader = fi.shaderProgramVA[s];
        break;
      }
    }
    if (fva == 0ULL && fi.faultType == 0U && fi.faultString[0] == '\0' &&
        first_shader == 0ULL)
      continue;

    found++;
    uart_puts("[NV FAULT] NV906F ch="); print_int((int)snaps[i].chid);
    uart_puts(" eng="); uart_print_hex(snaps[i].engine_type);
    uart_puts(" va="); uart_print_hex(fva);
    uart_puts(" type="); print_int((int)fi.faultType);
    if (fi.faultString[0] != '\0') {
      uart_puts(" str="); uart_puts(fi.faultString);
    }
    for (uint32_t s = 0; s < RM_MMU_FAULT_SHADER_VAS; s++) {
      if (fi.shaderProgramVA[s] != 0ULL) {
        uart_puts(" sh["); print_int((int)s);
        uart_puts("]="); uart_print_hex(fi.shaderProgramVA[s]);
      }
    }
    uart_puts("\n");

    const uint64_t inspect_vas[2] = { fva, first_shader };
    const char *inspect_tags[2] = { "fault_va", "shader_va" };
    for (uint32_t k = 0; k < 2U; k++) {
      if (inspect_vas[k] == 0ULL)
        continue;
      uint64_t pte = 0, pa = 0;
      uint32_t pg = 0;
      int sys = 0, sp = 0;
      int wrc = -ENOENT;
      fl = spinlock_acquire_irqsave(&g_chan_lock);
      struct nv_channel *cur = &g_chans[snaps[i].slot].ch;
      if (cur->used && cur->rm_chan == snaps[i].rm_chan && cur->vmm) {
        wrc = nv_mmu_inspect_va(cur->vmm, inspect_vas[k], &pte, &pa, &pg,
                                &sys, &sp);
      }
      spinlock_release_irqrestore(&g_chan_lock, fl);
      uart_puts("[NV FAULT] NV906F "); uart_puts(inspect_tags[k]);
      uart_puts(" ch="); print_int((int)snaps[i].chid);
      uart_puts(" va="); uart_print_hex(inspect_vas[k]);
      uart_puts(" rc="); print_int(wrc);
      uart_puts(" sp="); print_int(sp);
      uart_puts(" pte="); uart_print_hex(pte);
      uart_puts(" pa="); uart_print_hex(pa);
      uart_puts(" pg="); uart_print_hex(pg);
      uart_puts(" sys="); print_int(sys);
      uart_puts("\n");
    }

    /* Snapshot neighbor PTEs and bracketing sparse VA intervals under g_chan_lock,
     * then emit diagnostics and recent VM_BIND history outside all locks. */
    if (fva != 0ULL) {
      static constexpr uint32_t NB_CNT = 6U;
      static constexpr uint32_t SP_NEAR_MAX = 5U;
      static const int64_t nb_offs[NB_CNT] = {
        -(int64_t)NV_PAGE_2M, -(int64_t)NV_PAGE_64K, -(int64_t)NV_PAGE_4K,
        (int64_t)NV_PAGE_4K,  (int64_t)NV_PAGE_64K,  (int64_t)NV_PAGE_2M,
      };
      static const char *const nb_tags[NB_CNT] = {
        "-2M", "-64K", "-4K", "+4K", "+64K", "+2M"
      };
      struct {
        int      valid;
        int      rc;
        int      sp;
        int      sys;
        uint32_t pg;
        uint64_t pa;
      } nbs[NB_CNT];
      chan_zero(nbs, sizeof(nbs));
      uint64_t sp_starts[SP_NEAR_MAX];
      uint64_t sp_ends[SP_NEAR_MAX];
      uint32_t sp_n = 0U;
      uint32_t sp_total = 0U;
      uint32_t done_slot = 0U;
      uint64_t done_seq = 0ULL;
      const struct nv_vmm *vmm_id = 0;

      fl = spinlock_acquire_irqsave(&g_chan_lock);
      struct chan_slot *cs_cur = &g_chans[snaps[i].slot];
      struct nv_channel *cur = &cs_cur->ch;
      if (cur->used && cur->rm_chan == snaps[i].rm_chan && cur->vmm) {
        vmm_id = cur->vmm;
        done_slot = cs_cur->done_sem_slot;
        done_seq = cs_cur->done_sem_seq;
        for (uint32_t n = 0; n < NB_CNT; n++) {
          int64_t delta = nb_offs[n];
          if (delta < 0 && fva < (uint64_t)(-delta))
            continue;
          uint64_t nb_va = (delta < 0) ? (fva - (uint64_t)(-delta))
                                       : (fva + (uint64_t)delta);
          if (delta > 0 && nb_va < fva)
            continue;
          nbs[n].valid = 1;
          uint64_t pte_tmp = 0;
          nbs[n].rc = nv_mmu_inspect_va(cur->vmm, nb_va, &pte_tmp, &nbs[n].pa,
                                        &nbs[n].pg, &nbs[n].sys, &nbs[n].sp);
        }
        sp_n = nv_mmu_query_sparse_near(cur->vmm, fva, sp_starts, sp_ends,
                                        SP_NEAR_MAX, &sp_total);
      }
      spinlock_release_irqrestore(&g_chan_lock, fl);

      if (vmm_id) {
        uart_puts("[NV FAULT] NV906F ch="); print_int((int)snaps[i].chid);
        uart_puts(" done="); print_int((int)done_slot);
        uart_puts(":0x"); uart_print_hex(done_slot ? nv_sync_read_sem(done_slot) : 0ULL);
        uart_puts("/0x"); uart_print_hex(done_seq);
        uart_puts(" nb:");
        for (uint32_t n = 0; n < NB_CNT; n++) {
          if (!nbs[n].valid)
            continue;
          uart_puts(" "); uart_puts(nb_tags[n]); uart_puts("=");
          if (nbs[n].rc == 0) {
            uart_puts(nbs[n].sys ? "sys:" : "vram:");
            uart_print_hex(nbs[n].pg);
            uart_puts("@"); uart_print_hex(nbs[n].pa);
          } else if (nbs[n].sp) {
            uart_puts("sp:"); uart_print_hex(nbs[n].pg);
          } else {
            uart_puts("unmap");
          }
        }
        uart_puts("\n[NV FAULT] NV906F ch="); print_int((int)snaps[i].chid);
        uart_puts(" sparse_cnt="); print_int((int)sp_total);
        if (sp_n > 0U) {
          uart_puts(" near:");
          for (uint32_t s = 0; s < sp_n; s++) {
            int hit = (fva >= sp_starts[s] && fva < sp_ends[s]);
            uart_puts(hit ? " *[" : " [");
            uart_print_hex(sp_starts[s]);
            uart_puts("..");
            uart_print_hex(sp_ends[s]);
            uart_puts(")");
          }
        }
        uart_puts("\n");
        nv_drm_dump_vmb_history(vmm_id, fva);
      }
    }
  }
  if (found == 0U && nsnaps > 0U) {
    uart_puts("[NV FAULT] NV906F queried "); print_int((int)nsnaps);
    uart_puts(" chs (target="); print_int((int)target_chid);
    uart_puts("): no latched MMU fault info\n");
  }
}

static volatile uint32_t g_chan_diag_busy = 0U;

void nv_chan_dump_active_debug(void) {
  if (__atomic_exchange_n(&g_chan_diag_busy, 1U, __ATOMIC_ACQ_REL) != 0U)
    return;

  uart_puts("[NV DIAG] sems[1..12]:");
  for (uint32_t s = 1; s <= NV_DIAG_SEM_DUMP_COUNT; s++) {
    uart_puts(" "); print_int((int)s);
    uart_puts("=0x"); uart_print_hex(nv_sync_read_sem(s));
  }
  uart_puts("\n");

  for (uint32_t i = 0; i < NV_CHAN_MAX; i++) {
    if (!g_chans[i].ch.used) continue;
    struct chan_slot *cs = &g_chans[i];
    struct nv_channel *ch = &cs->ch;
    volatile uint32_t *u = (volatile uint32_t *)cs->userd_va;
    uint32_t bget = u ? u[NV_USERD_GP_GET >> NV_DWORD_SHIFT] : NV_DIAG_SENTINEL_NO_USERD;
    uint32_t bput = u ? u[NV_USERD_GP_PUT >> NV_DWORD_SHIFT] : NV_DIAG_SENTINEL_NO_USERD;
    uint32_t sget = chan_read_gp_get(cs);
    uint32_t pget = NV_DIAG_SENTINEL_NO_PRAMIN;
    uint32_t pput = NV_DIAG_SENTINEL_NO_PRAMIN;
    if (!cs->userd_sys_bo.contig_phys && ch->userd_phys) {
      nv_pramin_read(ch->userd_phys + NV_USERD_GP_GET, &pget, NV_DWORD_BYTES);
      nv_pramin_read(ch->userd_phys + NV_USERD_GP_PUT, &pput, NV_DWORD_BYTES);
    }
    uart_puts("[NV DIAG] ch="); print_int((int)ch->chid);
    uart_puts(" eng=0x"); uart_print_hex(ch->engine_type);
    uart_puts(" tok=0x"); uart_print_hex(ch->doorbell_token);
    uart_puts(" sw_put="); print_int((int)ch->gpfifo_put);
    uart_puts(" sem_get="); print_int((int)sget);
    uart_puts(" gp_get=0x"); uart_print_hex(bget);
    uart_puts(" gp_put=0x"); uart_print_hex(bput);
    if (!cs->userd_sys_bo.contig_phys) {
      uart_puts(" pram_get=0x"); uart_print_hex(pget);
      uart_puts(" pram_put=0x"); uart_print_hex(pput);
    }
    uart_puts(" last_pb=0x"); uart_print_hex(ch->last_pb_va);
    uart_puts(" len="); print_int((int)ch->last_pb_bytes);
    uart_puts("\n");

    volatile uint32_t *gp = (volatile uint32_t *)phys_to_virt(ch->gpfifo_phys);
    int active = (bget < NV_CHAN_GPFIFO_NUM && bget != bput);
    uint32_t lookback = 0U;
    uint32_t gstart = 0U;
    uint32_t ngp = NV_DIAG_GP_TAIL_COUNT;
    if (active) {
      uint32_t delta = (bget - sget) & (NV_CHAN_GPFIFO_NUM - 1U);
      lookback = (delta >= NV_DIAG_GP_LOOKBACK_MIN) ? delta : NV_DIAG_GP_LOOKBACK_MIN;
      if (lookback > NV_DIAG_GP_LOOKBACK_MAX)
        lookback = NV_DIAG_GP_LOOKBACK_MAX;
      if (cs->gp_put_total < (uint64_t)lookback)
        lookback = (uint32_t)cs->gp_put_total;
      gstart = (bget - lookback) & (NV_CHAN_GPFIFO_NUM - 1U);
      ngp = NV_DIAG_GP_ACTIVE_COUNT;
    } else {
      gstart = (ch->gpfifo_put > NV_DIAG_GP_TAIL_COUNT)
                   ? (ch->gpfifo_put - NV_DIAG_GP_TAIL_COUNT) : 0U;
    }
    for (uint32_t k = 0; k < ngp; k++) {
      uint32_t g = (gstart + k) & (NV_CHAN_GPFIFO_NUM - 1U);
      if (active && k >= lookback && g == (bput & (NV_CHAN_GPFIFO_NUM - 1U)))
        break;
      uint32_t w0 = gp[g * NV_GP_ENTRY_WORDS + 0U];
      uint32_t w1 = gp[g * NV_GP_ENTRY_WORDS + 1U];
      uint64_t gva = ((uint64_t)(w1 & NV_GP_ENTRY1_HI_VA_MASK) << NV_HI32_SHIFT) | (uint64_t)w0;
      uint32_t gbytes = ((w1 >> NV_GP_ENTRY1_LEN_SHIFT) & NV_GP_ENTRY1_LEN_MASK) << NV_DWORD_SHIFT;
      uart_puts((active && g == bget) ? " *gp[" : "  gp[");
      uart_print_hex(g);
      uart_puts("] va="); uart_print_hex(gva);
      uart_puts(" len="); print_int((int)gbytes);
      uart_puts(" sync="); print_int((w1 & NV_GP_ENTRY1_SYNC_WAIT) ? 1 : 0);
      uart_puts(" sub="); print_int((w1 & NV_GP_ENTRY1_LEVEL_SUBROUTINE) ? 1 : 0);
      if (ch->vmm && k < NV_DIAG_GP_PEEK_ENTRIES && gva && gbytes >= NV_DWORD_BYTES) {
        uint64_t epte = 0, epa = 0;
        uint32_t epg = 0;
        int esys = 0, esp = 0;
        int erc = nv_mmu_inspect_va(ch->vmm, gva, &epte, &epa, &epg, &esys, &esp);
        if (erc == 0) {
          uart_puts(" pte="); uart_print_hex(epte);
          uart_puts(" sys="); print_int(esys);
          uint32_t ndw = gbytes >> NV_DWORD_SHIFT;
          if (ndw > NV_DIAG_GP_PEEK_DWORDS) ndw = NV_DIAG_GP_PEEK_DWORDS;
          uint32_t dw[NV_DIAG_GP_PEEK_DWORDS] = {0};
          if (esys) {
            volatile uint32_t *vp = (volatile uint32_t *)phys_to_virt(epa);
            for (uint32_t d = 0; d < ndw; d++) dw[d] = vp[d];
          } else {
            nv_pramin_read(epa, dw, ndw * NV_DWORD_BYTES);
          }
          uart_puts(" dw:");
          for (uint32_t d = 0; d < ndw; d++) {
            uart_puts(" "); uart_print_hex(dw[d]);
          }
        } else {
          uart_puts(" pte_rc="); print_int(erc);
          uart_puts(" sp="); print_int(esp);
        }
      }
      uart_puts("\n");
    }

    if (ch->vmm) {
      uint64_t spte = 0, spa = 0;
      uint32_t spg = 0;
      int ssys = 0;
      int src = nv_mmu_lookup_pte(ch->vmm, NV_SYNC_SEM_GPU_VA, &spte, &spa, &spg, &ssys);
      uart_puts("  sem_pte rc="); print_int(src);
      uart_puts(" pte=0x"); uart_print_hex(spte);
      uart_puts(" pa=0x"); uart_print_hex(spa);
      uart_puts(" sys="); print_int(ssys);
      uart_puts("\n");

      if (ch->last_pb_va) {
        uint64_t ppte = 0, ppa = 0;
        uint32_t ppg = 0;
        int psys = 0;
        int prc = nv_mmu_lookup_pte(ch->vmm, ch->last_pb_va, &ppte, &ppa, &ppg, &psys);
        uart_puts("  pb_pte rc="); print_int(prc);
        uart_puts(" pte=0x"); uart_print_hex(ppte);
        uart_puts(" pa=0x"); uart_print_hex(ppa);
        uart_puts(" pg=0x"); uart_print_hex(ppg);
        uart_puts(" sys="); print_int(psys);
        if (prc == 0) {
          uint32_t dw[NV_DIAG_PB_DUMP_DWORDS] = {0};
          if (psys) {
            volatile uint32_t *vp = (volatile uint32_t *)phys_to_virt(ppa);
            for (uint32_t k = 0; k < NV_DIAG_PB_DUMP_DWORDS; k++) dw[k] = vp[k];
          } else {
            nv_pramin_read(ppa, dw, sizeof(dw));
          }
          uart_puts(" pb_dw:");
          for (uint32_t k = 0; k < NV_DIAG_PB_DUMP_DWORDS; k++) {
            uart_puts(" "); uart_print_hex(dw[k]);
          }
        }
        uart_puts("\n");
      }
    }

    volatile uint32_t *kp = (volatile uint32_t *)phys_to_virt(ch->kpush_phys);
    uint32_t kstart = (ch->kpush_cur > NV_DIAG_KPUSH_TAIL_DWORDS)
                          ? (ch->kpush_cur - NV_DIAG_KPUSH_TAIL_DWORDS) : 0U;
    uart_puts("  kpush["); print_int((int)kstart);
    uart_puts(".."); print_int((int)ch->kpush_cur); uart_puts("]:");
    for (uint32_t k = kstart;
         k < ch->kpush_cur && k < (uint32_t)(NV_CHAN_KPUSH_BYTES / (uint64_t)NV_DWORD_BYTES);
         k++) {
      uart_puts(" "); uart_print_hex(kp[k]);
    }
    uart_puts("\n");
  }
  uart_puts("[NV DIAG] PFIFO_INTR=0x"); uart_print_hex(nv_rd32(NV_PFIFO_INTR_0));
  uart_puts(" PGRAPH_INTR=0x"); uart_print_hex(nv_rd32(NV_PGRAPH_INTR));
  uart_puts(" PGRAPH_STATUS=0x"); uart_print_hex(nv_rd32(NV_PGRAPH_STATUS));
  uart_puts("\n");
  nv_chan_diag_lookup_fault(0ULL, 0ULL);
  nv_chan_query_mmu_fault_info(0U);
  nv_gsp_dump_logs();
  __atomic_store_n(&g_chan_diag_busy, 0U, __ATOMIC_RELEASE);
}

#endif /* __x86_64__ */
