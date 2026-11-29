/*
 * nv_chan.c - GSP-backed FIFO channels (0xC56F/0xC76F/0xC86F), GPFIFO + USERD
 *             + BAR0 doorbell (0xbb0090), engine object allocation (CE, 3D,
 *             Compute), 64-bit semaphore submit, and M3 Copy Engine self-test.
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

/* ---- OpenRM 535.113.01 / 570.144 Parameter Structures & Class IDs ------- */

#define NV01_ROOT                               0x00000000U
#define NV01_ROOT_CLIENT                        0x00000041U
#define NV01_DEVICE_0                           0x00000080U
#define NV20_SUBDEVICE_0                        0x00002080U
#define FERMI_VASPACE_A                         0x000090F1U

#define AMPERE_CHANNEL_GPFIFO_A                 0x0000C56FU
#define HOPPER_CHANNEL_GPFIFO_A                 0x0000C86FU
#define AMPERE_DMA_COPY_B                       0x0000C7B5U
#define HOPPER_DMA_COPY_A                       0x0000C8B5U
#define ADA_A                                   0x0000C997U
#define ADA_COMPUTE_A                           0x0000C9C0U

#define NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY   0x00801813U
#define NV0080_CTRL_CMD_DMA_UNSET_PAGE_DIRECTORY 0x00801814U
#define NV2080_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE 0x20801112U
#define NV2080_CTRL_CMD_CE_GET_FAULT_METHOD_BUFFER_SIZE 0x20802A08U
#define NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO 0x20800A32U
#define NV2080_CTRL_CMD_GPU_PROMOTE_CTX         0x2080012BU
#define NVA06F_CTRL_CMD_GPFIFO_SCHEDULE         0xA06F0103U
#define NVA06F_CTRL_CMD_BIND                    0xA06F0104U
#define NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN 0xC36F0108U

#define NV2080_ENGINE_TYPE_GRAPHICS             0x00000001U
#define NV2080_ENGINE_TYPE_COPY0                0x00000009U
#define NV2080_ENGINE_TYPE_COPY9                0x00000012U

/* NV0080 engine context IDs and PROMOTE_CTX buffer IDs (OpenRM 535/570) */
#define NV0080_CTX_ID_GRAPHICS                  0x00U
#define NV0080_CTX_ID_GRAPHICS_PATCH            0x10U
#define NV0080_CTX_ID_GRAPHICS_BUNDLE_CB        0x11U
#define NV0080_CTX_ID_GRAPHICS_PAGEPOOL_GLOBAL  0x12U
#define NV0080_CTX_ID_GRAPHICS_ATTRIBUTE_CB     0x13U
#define NV0080_CTX_ID_GRAPHICS_RTV_CB_GLOBAL    0x14U
#define NV0080_CTX_ID_GRAPHICS_FECS_EVENT       0x17U
#define NV0080_CTX_ID_GRAPHICS_PRIV_ACCESS_MAP  0x18U
#define NV0080_CTX_ID_COUNT                     0x1AU
#define NV2080_CTRL_INTERNAL_GR_MAX_ENGINES     8U

#define NV2080_PROMOTE_BUF_MAIN                         0U
#define NV2080_PROMOTE_BUF_PATCH                        2U
#define NV2080_PROMOTE_BUF_BUNDLE_CB                    3U
#define NV2080_PROMOTE_BUF_PAGEPOOL                     4U
#define NV2080_PROMOTE_BUF_ATTRIBUTE_CB                 5U
#define NV2080_PROMOTE_BUF_RTV_CB_GLOBAL                6U
#define NV2080_PROMOTE_BUF_FECS_EVENT                   9U
#define NV2080_PROMOTE_BUF_PRIV_ACCESS_MAP              10U
#define NV2080_PROMOTE_BUF_UNRESTRICTED_PRIV_ACCESS_MAP 11U
#define NV_GR_MAX_CTXBUFS                               12U
#define NV2080_PROMOTE_CTX_MAX_ENTRIES                  16U

#define NV_USERMODE_NOTIFY_CHANNEL_PENDING      0x00BB0090U /* 0xB80000 + 0x30000 + 0x90 */

/* USERD offsets (GV100/TU102/GA102/AD102) */
#define NV_USERD_GP_GET                         0x0088U
#define NV_USERD_GP_PUT                         0x008CU

/* NVC36F / Ampere Host methods (subchannel 0) */
#define NVC36F_NON_STALL_INTERRUPT              0x0020U
#define NVC36F_SEM_ADDR_LO                      0x005CU
#define NVC36F_SEM_ADDR_HI                      0x0060U
#define NVC36F_SEM_PAYLOAD_LO                   0x0064U
#define NVC36F_SEM_PAYLOAD_HI                   0x0068U
#define NVC36F_SEM_EXECUTE                      0x006CU
#define NVC36F_SEM_OP_RELEASE                   0x00000001U
#define NVC36F_SEM_OP_ACQ_STRICT_GEQ            0x00000002U
#define NVC36F_SEM_RELEASE_WFI_EN               (1U << 20)
#define NVC36F_SEM_PAYLOAD_64BIT                (1U << 24)

/* NVA0B5 / C7B5 / C8B5 Copy Engine methods (subchannel 4) */
#define NVA0B5_LAUNCH_DMA                       0x0300U
#define NVA0B5_OFFSET_IN_UPPER                  0x0400U
#define NVA0B5_OFFSET_IN_LOWER                  0x0404U
#define NVA0B5_OFFSET_OUT_UPPER                 0x0408U
#define NVA0B5_OFFSET_OUT_LOWER                 0x040CU
#define NVA0B5_PITCH_IN                         0x0410U
#define NVA0B5_PITCH_OUT                        0x0414U
#define NVA0B5_LINE_LENGTH_IN                   0x0418U
#define NVA0B5_LINE_COUNT                       0x041CU

/* OpenRM NV_PROC_NAME_MAX_LENGTH = 100. 535.113.01 = 108B; 570.144 adds
 * NV_DECLARE_ALIGNED(NvP64 pOsPidInfo, 8) = 120B (4B pad before u64). */
typedef struct {
  uint32_t hClient;
  uint32_t processID;
  char     processName[100];
  uint32_t _pad0;
  uint64_t pOsPidInfo;
} rm_nv0000_alloc_params_t;

_Static_assert(sizeof(rm_nv0000_alloc_params_t) == 120,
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

#define NV2080_FIFO_DEV_INFO_MAX_ENTRIES 32
#define NV2080_ENGINE_INFO_RM_ENGINE_TYPE 2
#define NV2080_ENGINE_INFO_RUNLIST        3

typedef struct {
  uint32_t engineData[16];
  uint32_t pbdmaIds[2];
  uint32_t pbdmaFaultIds[2];
  uint32_t numPbdmas;
  char     engineName[16];
} rm_fifo_dev_entry_t;

typedef struct {
  uint32_t            baseIndex;
  uint32_t            numEntries;
  uint8_t             bMore;
  uint8_t             _pad[3];
  rm_fifo_dev_entry_t entries[NV2080_FIFO_DEV_INFO_MAX_ENTRIES];
} rm_fifo_dev_info_table_params_t;

_Static_assert(sizeof(rm_fifo_dev_info_table_params_t) == 3212,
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
  uint32_t hUserdMemory[8];
  uint64_t userdOffset[8];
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
  uint32_t encryptIv[3];
  uint32_t decryptIv[3];
  uint32_t hmacNonce[8];
  uint32_t tpcConfigID; /* 570.144+ trailing field (+4 bytes) */
} rm_chan_alloc_params_t;

typedef struct {
  uint32_t engineType;
} rm_bind_params_t;

typedef struct {
  uint8_t bEnable;
  uint8_t bSkipSubmit;
} rm_schedule_params_t;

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

_Static_assert(sizeof(rm_kgr_ctxbuf_info_params_t) == 1664,
               "KGR_GET_CONTEXT_BUFFERS_INFO 570.144 size mismatch");

typedef struct {
  uint64_t gpuPhysAddr;
  uint64_t gpuVirtAddr;
  uint64_t size;
  uint32_t physAttr;
  uint16_t bufferId;
  uint8_t  bInitialize;
  uint8_t  bNonmapped;
} rm_promote_ctx_buf_entry_t;

_Static_assert(sizeof(rm_promote_ctx_buf_entry_t) == 32,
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

_Static_assert(sizeof(rm_promote_ctx_params_t) == 560,
               "PROMOTE_CTX_PARAMS size mismatch");

/* ---- Static Channel Pool & Lock ----------------------------------------- */

#define NV_CHAN_INST_SIZE   0x1000ULL
#define NV_CHAN_USERD_SIZE  0x1000ULL
#define NV_CHAN_GPFIFO_BYTES (NV_CHAN_GPFIFO_NUM * 8ULL) /* 8 KiB */
#define NV_CHAN_KPUSH_BYTES 0x4000ULL                   /* 16 KiB */
#define NV_CHAN_RESERVE_VA  0x0000000020000000ULL       /* kernel-helper VA base */
#define NV_CHAN_VA_STRIDE   0x10000ULL                  /* 64 KiB per channel */
#define NV_CHAN_EXTRA_OBJS  8

struct chan_slot {
  struct nv_channel ch;
  struct nv_gart_bo ring_bo;  /* GPFIFO (8K) + kpush (16K) */
  struct nv_gart_bo mthd_bo;  /* CE fault method buffer (sysmem) */
  struct nv_gart_bo userd_sys_bo; /* fallback if VRAM disabled */
  struct nv_gart_bo inst_sys_bo;  /* fallback if VRAM disabled */
  volatile void *userd_va;
  uint64_t       userd_bar2_off;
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

static struct chan_slot g_chans[NV_CHAN_MAX];
static spinlock_t g_chan_lock;
static uint32_t g_next_rm_handle = 0xC1D00100U;
static uint32_t g_ce_mthdbuf_size = 0x10000U; /* 64 KiB fallback */
static uint32_t g_default_ce_engine = NV2080_ENGINE_TYPE_COPY0;
static uint32_t g_gr_ce_engine = NV2080_ENGINE_TYPE_COPY0;
static int g_chan_subsys_init = 0;
static rm_fifo_dev_info_table_params_t g_fifo_dev_info;

static struct gr_ctxbuf_desc g_gr_ctxbufs[NV_GR_MAX_CTXBUFS];
static uint32_t g_gr_ctxbuf_nr = 0;
static uint64_t g_gr_global_pas[NV_GR_MAX_CTXBUFS];
static volatile int g_gr_init_state = 0; /* 0=uninit, 1=busy, 2=ready, -1=failed */
static volatile int g_promote_busy = 0;
static rm_kgr_ctxbuf_info_params_t g_kgr_info_buf;
static rm_promote_ctx_params_t g_promote_par_buf;

static void chan_zero(void *dst, uint64_t len) {
  uint8_t *b = (uint8_t *)dst;
  for (uint64_t i = 0; i < len; i++) b[i] = 0;
}

static uint32_t alloc_rm_handle(void) {
  return __atomic_add_fetch(&g_next_rm_handle, 1, __ATOMIC_RELAXED);
}

/* Emit a GP-FIFO method packet header (SEC_OP_INC_METHOD = 1). */
static inline uint32_t push_hdr_inc(uint32_t subc, uint32_t mthd, uint32_t count) {
  return (1U << 29) | ((count & 0x1FFFU) << 16) | ((subc & 7U) << 13) |
         ((mthd >> 2) & 0xFFFU);
}

/* ---- Subsystem Initialization ------------------------------------------- */

int nv_chan_init_subsystem(void) {
  if (__atomic_load_n(&g_chan_subsys_init, __ATOMIC_ACQUIRE))
    return 0;

  const struct nv_hw_info *hw = nv_get_hw_info();
  if (hw && hw->gsp_ready && hw->internal_client && hw->internal_subdevice) {
    rm_ce_mthdbuf_size_params_t p;
    chan_zero(&p, sizeof(p));
    if (nv_gsp_rm_ctrl(hw->internal_client, hw->internal_subdevice,
                       NV2080_CTRL_CMD_CE_GET_FAULT_METHOD_BUFFER_SIZE,
                       &p, sizeof(p)) == 0 && p.size >= 0x1000U) {
      g_ce_mthdbuf_size = (p.size + 0xFFFU) & ~0xFFFU;
    }

    chan_zero(&g_fifo_dev_info, sizeof(g_fifo_dev_info));
    if (nv_gsp_rm_ctrl(hw->internal_client, hw->internal_subdevice,
                       NV2080_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE,
                       &g_fifo_dev_info, sizeof(g_fifo_dev_info)) == 0 &&
        g_fifo_dev_info.numEntries > 0) {
      uint32_t gr_runlist = 0xFFFFFFFFU;
      uint32_t n = g_fifo_dev_info.numEntries;
      if (n > NV2080_FIFO_DEV_INFO_MAX_ENTRIES)
        n = NV2080_FIFO_DEV_INFO_MAX_ENTRIES;
      for (uint32_t i = 0; i < n; i++) {
        uint32_t rmid = g_fifo_dev_info.entries[i].engineData[NV2080_ENGINE_INFO_RM_ENGINE_TYPE];
        if (rmid == NV2080_ENGINE_TYPE_GRAPHICS) {
          gr_runlist = g_fifo_dev_info.entries[i].engineData[NV2080_ENGINE_INFO_RUNLIST];
          break;
        }
      }
      uint32_t first_ce = 0;
      uint32_t async_ce = 0;
      for (uint32_t i = 0; i < n; i++) {
        uint32_t rmid = g_fifo_dev_info.entries[i].engineData[NV2080_ENGINE_INFO_RM_ENGINE_TYPE];
        uint32_t rl = g_fifo_dev_info.entries[i].engineData[NV2080_ENGINE_INFO_RUNLIST];
        if (rmid >= NV2080_ENGINE_TYPE_COPY0 && rmid <= NV2080_ENGINE_TYPE_COPY9) {
          if (!first_ce) first_ce = rmid;
          if (!async_ce && rl != gr_runlist) async_ce = rmid;
        }
      }
      if (async_ce) g_default_ce_engine = async_ce;
      else if (first_ce) g_default_ce_engine = first_ce;
      uint32_t gr_ce = 0;
      for (uint32_t i = 0; i < n; i++) {
        uint32_t rmid = g_fifo_dev_info.entries[i].engineData[NV2080_ENGINE_INFO_RM_ENGINE_TYPE];
        uint32_t rl = g_fifo_dev_info.entries[i].engineData[NV2080_ENGINE_INFO_RUNLIST];
        if (rmid >= NV2080_ENGINE_TYPE_COPY0 && rmid <= NV2080_ENGINE_TYPE_COPY9 &&
            rl == gr_runlist) {
          gr_ce = rmid;
          break;
        }
      }
      if (gr_ce) g_gr_ce_engine = gr_ce;
      else if (first_ce) g_gr_ce_engine = first_ce;
    }
  }
  __atomic_store_n(&g_chan_subsys_init, 1, __ATOMIC_RELEASE);
  return 0;
}

/* Bind an nv_vmm to an external GSP-RM VASpace (client/device/subdev/0x90F1). */
static int ensure_vmm_rm_vaspace(struct nv_vmm *vmm) {
  if (!vmm) return -EINVAL;
  if (vmm->rm_vaspace_handle != 0) return 0;

  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->gsp_ready) return -ENODEV;

  uint32_t hClient = alloc_rm_handle();
  rm_nv0000_alloc_params_t cpar;
  chan_zero(&cpar, sizeof(cpar));
  cpar.hClient = hClient;
  cpar.processID = 0xFFFFFFFFU; /* ~0U per OpenRM r535/r570 client_ctor */
  uint32_t cpar_sz = (hw->fw_ver[0] == '5' && hw->fw_ver[1] == '7')
                         ? (uint32_t)sizeof(cpar)
                         : 108U;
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
  vpar.index = 0; /* NV_VASPACE_ALLOCATION_INDEX_GPU_NEW */
  vpar.flags = (1U << 3); /* IS_EXTERNALLY_OWNED */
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
  spd.numEntries = 4; /* 2-bit PD3 [48:47] */
  spd.flags = vmm->pdb_sysmem ? 1U : 0U; /* 1=SYSMEM_COH, 0=VIDMEM */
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
  vmm->rm_vaspace_handle = hVas;
  return 0;

log_fail:
  {
    static uint32_t vas_fail_cnt = 0;
    if (vas_fail_cnt++ < 8u) {
      uart_puts("[NV CHAN] ensure_vmm_rm_vaspace FAIL step=");
      uart_puts(fail_step ? fail_step : "?");
      uart_puts(" rc="); print_int(rc);
      uart_puts(" pdb=0x"); uart_print_hex(vmm->pdb_phys);
      uart_puts("\n");
      if (vas_fail_cnt <= 2u) nv_gsp_dump_logs();
    }
  }
  return rc;
}

/* ---- GR Golden Context & Channel Promotion (r535_gr.c / 570.144) -------- */

static uint8_t pow2_ceil_shift(uint32_t v) {
  if (v <= 1U) return 0;
  return (uint8_t)(32 - __builtin_clz(v - 1U));
}

static uint64_t vmm_alloc_ctx_va(struct nv_vmm *vmm, uint64_t align_bytes,
                                 uint64_t map_size) {
  uint64_t fl = spinlock_acquire_irqsave(&g_chan_lock);
  if (vmm->gr_va_next == 0) {
    if (vmm->kernel_managed_size >= 0x10000000ULL &&
        vmm->kernel_managed_addr >= 0x40000000ULL &&
        vmm->kernel_managed_addr + 0x10000000ULL <= (1ULL << 40)) {
      vmm->gr_va_next = vmm->kernel_managed_addr;
    } else {
      vmm->gr_va_next = 0x0000000040000000ULL;
    }
  }
  uint64_t va = (vmm->gr_va_next + align_bytes - 1ULL) & ~(align_bytes - 1ULL);
  uint64_t end = va + map_size;
  if (end <= (1ULL << 40))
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
  uint32_t gp_cls = hw->gpfifo_class ? hw->gpfifo_class : AMPERE_CHANNEL_GPFIFO_A;
  rm_chan_alloc_params_t chpar;
  chan_zero(&chpar, sizeof(chpar));
  chpar.gpFifoOffset = gp_va;
  chpar.gpFifoEntries = gp_entries;
  /* Let GSP-RM allocate any free ChID >= KFIFO_NUM_GSP_RESERVED_CHANNELS
   * (setting PAGE_FIXED=1 with page=0 forces ChID=0 and fails with 0x51).
   * Golden GR channel sets PRIVILEGED_CHANNEL_TRUE (bit 5). */
  chpar.flags = priv ? (1U << 5) : 0U;
  chpar.hVASpace = rm_vaspace;
  chpar.engineType = eng_type;

  chpar.instanceMem.base = inst_phys;
  chpar.instanceMem.size = inst_size;
  chpar.instanceMem.addressSpace = inst_sys ? 1U : 2U;
  chpar.instanceMem.cacheAttrib = inst_sys ? 0U : 1U;

  chpar.userdMem.base = userd_phys;
  chpar.userdMem.size = 0x200ULL;
  chpar.userdMem.addressSpace = userd_sys ? 1U : 2U;
  chpar.userdMem.cacheAttrib = userd_sys ? 0U : 1U;

  chpar.ramfcMem.base = inst_phys;
  chpar.ramfcMem.size = 0x200ULL;
  chpar.ramfcMem.addressSpace = chpar.instanceMem.addressSpace;
  chpar.ramfcMem.cacheAttrib = chpar.instanceMem.cacheAttrib;

  chpar.mthdbufMem.base = mthdbuf_phys;
  chpar.mthdbufMem.size = g_ce_mthdbuf_size;
  chpar.mthdbufMem.addressSpace = 1U;
  chpar.mthdbufMem.cacheAttrib = 0U;

  /* INTERNALFLAGS: PRIVILEGE=ADMIN(1) or USER(0), ERROR=NONE(1<<2), ECC=NONE(1<<4). */
  chpar.internalFlags = (priv ? 1U : 0U) | (1U << 2) | (1U << 4);

  uint32_t chpar_sz = (hw->fw_ver[0] == '5' && hw->fw_ver[1] == '7')
                          ? (uint32_t)sizeof(chpar)
                          : (uint32_t)(sizeof(chpar) - 8U);
  if (gp_cls_out) *gp_cls_out = gp_cls;
  int rc = nv_gsp_rm_alloc(rm_client, rm_device, hChan, gp_cls, &chpar, chpar_sz);
  if (rc != 0 && gp_cls != AMPERE_CHANNEL_GPFIFO_A) {
    rc = nv_gsp_rm_alloc(rm_client, rm_device, hChan, AMPERE_CHANNEL_GPFIFO_A,
                         &chpar, chpar_sz);
  }
  if (rc != 0 && gp_cls != HOPPER_CHANNEL_GPFIFO_A) {
    rc = nv_gsp_rm_alloc(rm_client, rm_device, hChan, HOPPER_CHANNEL_GPFIFO_A,
                         &chpar, chpar_sz);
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
    { NV0080_CTX_ID_GRAPHICS,                 NV2080_PROMOTE_BUF_MAIN,          0, 1, 0 },
    { NV0080_CTX_ID_GRAPHICS_PATCH,           NV2080_PROMOTE_BUF_PATCH,         0, 1, 0 },
    { NV0080_CTX_ID_GRAPHICS_BUNDLE_CB,       NV2080_PROMOTE_BUF_BUNDLE_CB,     1, 0, 0 },
    { NV0080_CTX_ID_GRAPHICS_PAGEPOOL_GLOBAL, NV2080_PROMOTE_BUF_PAGEPOOL,      1, 0, 0 },
    { NV0080_CTX_ID_GRAPHICS_ATTRIBUTE_CB,    NV2080_PROMOTE_BUF_ATTRIBUTE_CB,  1, 0, 0 },
    { NV0080_CTX_ID_GRAPHICS_RTV_CB_GLOBAL,   NV2080_PROMOTE_BUF_RTV_CB_GLOBAL, 1, 0, 0 },
    { NV0080_CTX_ID_GRAPHICS_FECS_EVENT,      NV2080_PROMOTE_BUF_FECS_EVENT,    1, 1, 0 },
    { NV0080_CTX_ID_GRAPHICS_PRIV_ACCESS_MAP, NV2080_PROMOTE_BUF_PRIV_ACCESS_MAP, 1, 1, 1 },
  };
  int found = -1;
  for (uint32_t k = 0; k < sizeof(map) / sizeof(map[0]); k++) {
    if (map[k].id0 == eng_id) { found = (int)k; break; }
  }
  if (found < 0 || g_gr_ctxbuf_nr >= NV_GR_MAX_CTXBUFS)
    return;

  uint32_t sz = raw_size;
  if (map[found].id1 == NV2080_PROMOTE_BUF_MAIN)
    sz = ((sz + 0xFFFU) & ~0xFFFU) + 64U * 0x1000U; /* per-subctx headers */
  if (sz == 0)
    return;

  uint8_t pg = 12;
  if (sz >= (1U << 21)) pg = 21;
  else if (sz >= (1U << 16)) pg = 16;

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
      e->physAttr = 4U; /* VIDMEM */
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

static int gr_ensure_golden_ctx(void) {
  int st = __atomic_load_n(&g_gr_init_state, __ATOMIC_ACQUIRE);
  if (st == 2) return 0;
  if (st == -1) return -EIO;

  if (__atomic_compare_exchange_n(&g_gr_init_state, &st, 1, 0,
                                  __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    const struct nv_hw_info *hw = nv_get_hw_info();
    if (!hw || !hw->gsp_ready || !hw->internal_client || !hw->internal_subdevice) {
      __atomic_store_n(&g_gr_init_state, -1, __ATOMIC_RELEASE);
      return -ENODEV;
    }

    chan_zero(&g_kgr_info_buf, sizeof(g_kgr_info_buf));
    uint32_t kgr_sz = (hw->fw_ver[0] == '5' && hw->fw_ver[1] == '7')
                          ? (uint32_t)sizeof(g_kgr_info_buf) : 1600U;
    int rc = nv_gsp_rm_ctrl(hw->internal_client, hw->internal_subdevice,
                            NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO,
                            &g_kgr_info_buf, kgr_sz);
    if (rc != 0) {
      uint32_t alt_sz = (kgr_sz == 1664U) ? 1600U : 1664U;
      chan_zero(&g_kgr_info_buf, sizeof(g_kgr_info_buf));
      rc = nv_gsp_rm_ctrl(hw->internal_client, hw->internal_subdevice,
                          NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO,
                          &g_kgr_info_buf, alt_sz);
    }
    if (rc != 0) {
      uart_puts("[NV M4] KGR_GET_CONTEXT_BUFFERS_INFO FAIL rc="); print_int(rc);
      uart_puts(" fw="); uart_puts(hw->fw_ver);
      uart_puts("\n");
      __atomic_store_n(&g_gr_init_state, -1, __ATOMIC_RELEASE);
      return rc;
    }

    g_gr_ctxbuf_nr = 0;
    chan_zero(g_gr_ctxbufs, sizeof(g_gr_ctxbufs));
    chan_zero(g_gr_global_pas, sizeof(g_gr_global_pas));
    for (uint32_t i = 0; i < NV0080_CTX_ID_COUNT; i++) {
      gr_record_ctxbuf_info(i, g_kgr_info_buf.engineContextBuffersInfo[0].engine[i].size);
    }
    if (g_gr_ctxbuf_nr == 0) {
      __atomic_store_n(&g_gr_init_state, -1, __ATOMIC_RELEASE);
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
    rc = nv_vram_alloc(NV_CHAN_USERD_SIZE, NV_PAGE_4K, &g_userd);
    if (rc != 0) goto golden_destroy_vmm;
    nv_pramin_zero(g_userd, NV_CHAN_USERD_SIZE);

    hGoldenChan = alloc_rm_handle();
    rc = alloc_rm_gpfifo_channel(hw, golden_vmm.rm_client, golden_vmm.rm_device,
                                 golden_vmm.rm_vaspace_handle, hGoldenChan,
                                 NV2080_ENGINE_TYPE_GRAPHICS, 1 /* priv */,
                                 0ULL, 512U,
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
    uint32_t gr_cls = hw->gr_class ? hw->gr_class : ADA_A;
    rc = nv_gsp_rm_alloc(golden_vmm.rm_client, hGoldenChan, hThreed, gr_cls, 0, 0);
    if (rc != 0) {
      hThreed = 0;
      uart_puts("[NV M4] golden 0xC997 alloc FAIL rc="); print_int(rc);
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
      __atomic_store_n(&g_gr_init_state, 2, __ATOMIC_RELEASE);
      return 0;
    }

golden_fail:
    for (uint32_t i = 0; i < g_gr_ctxbuf_nr; i++) {
      if (g_gr_global_pas[i]) {
        nv_vram_free(g_gr_global_pas[i], g_gr_ctxbufs[i].alloc_size);
        g_gr_global_pas[i] = 0;
      }
    }
    __atomic_store_n(&g_gr_init_state, -1, __ATOMIC_RELEASE);
    return rc ? rc : -EIO;
  }

  while ((st = __atomic_load_n(&g_gr_init_state, __ATOMIC_ACQUIRE)) == 1)
    __asm__ volatile("pause");
  return st == 2 ? 0 : -EIO;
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
  (void)nv_sync_map_into_vmm(vmm);

  uint64_t fl = spinlock_acquire_irqsave(&g_chan_lock);
  int slot_idx = -1;
  for (int i = 0; i < NV_CHAN_MAX; i++) {
    if (!g_chans[i].ch.used) {
      chan_zero(&g_chans[i], sizeof(g_chans[i]));
      g_chans[i].ch.used = 1;
      g_chans[i].ch.chid = (uint32_t)(i + 1);
      g_chans[i].ch.hw_chid = (uint32_t)(16 + i); /* stay clear of RM rsvd chids */
      slot_idx = i;
      break;
    }
  }
  spinlock_release_irqrestore(&g_chan_lock, fl);
  if (slot_idx < 0) {
    static uint32_t chan_full_cnt = 0;
    if (chan_full_cnt++ < 8u) uart_puts("[NV CHAN] g_chans pool full (-ENOSPC)\n");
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

  /* Allocate coherent sysmem ring BO: GPFIFO (8K) + kpush (16K) = 24K. */
  rc = nv_gart_alloc(NV_CHAN_GPFIFO_BYTES + NV_CHAN_KPUSH_BYTES, 1, &cs->ring_bo);
  if (rc != 0) goto fail;
  ch->gpfifo_phys = cs->ring_bo.contig_phys;
  ch->kpush_phys = cs->ring_bo.contig_phys + NV_CHAN_GPFIFO_BYTES;
  ch->gpfifo_gpu_va = NV_CHAN_RESERVE_VA + (uint64_t)slot_idx * NV_CHAN_VA_STRIDE;
  ch->kpush_gpu_va = ch->gpfifo_gpu_va + NV_CHAN_GPFIFO_BYTES;

  rc = nv_mmu_map_range(vmm, ch->gpfifo_gpu_va,
                        NV_CHAN_GPFIFO_BYTES + NV_CHAN_KPUSH_BYTES,
                        NV_PAGE_4K, NV_MEM_TARGET_SYSMEM, cs->ring_bo.contig_phys,
                        &cs->ring_bo, 0, 0, 0, 0);
  if (rc != 0) goto fail;

  /* Allocate CE fault method buffer in coherent sysmem. */
  rc = nv_gart_alloc(g_ce_mthdbuf_size, 1, &cs->mthd_bo);
  if (rc != 0) goto fail;
  ch->mthdbuf_phys = cs->mthd_bo.contig_phys;

  /* Allocate instance memory (4K) & USERD (4K) in VRAM if possible. */
  if (nv_vram_total_bytes() >= 0x100000ULL &&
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

  /* Query work submit token (doorbell handle), combining runlist ID into bits
   * [31:16] per ga100_chan_doorbell_handle when RM omits it. */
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
  for (uint32_t e = 0;
       e < g_fifo_dev_info.numEntries && e < NV2080_FIFO_DEV_INFO_MAX_ENTRIES;
       e++) {
    if (g_fifo_dev_info.entries[e].engineData[NV2080_ENGINE_INFO_RM_ENGINE_TYPE] ==
        ch->engine_type) {
      rl_id = g_fifo_dev_info.entries[e].engineData[NV2080_ENGINE_INFO_RUNLIST];
      break;
    }
  }
  if (rl_id != 0 && (ch->doorbell_token >> 16) == 0)
    ch->doorbell_token = (rl_id << 16) | (ch->doorbell_token & 0xFFFFU);

  /* Promote GR context buffers (MAIN + 64*4K subctx, PATCH, global ctxbufs)
   * with priv=1 before any 3D/Compute object alloc or pushbuffer submit. */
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
    if (chan_fail_cnt++ < 8u) {
      uart_puts("[NV CHAN] create FAIL chid="); print_int((int)ch->chid);
      uart_puts(" eng=0x"); uart_print_hex(eng_type);
      uart_puts(" rc="); print_int(rc);
      uart_puts(" gr_st="); print_int(__atomic_load_n(&g_gr_init_state, __ATOMIC_ACQUIRE));
      uart_puts("\n");
      if (chan_fail_cnt <= 2u) nv_gsp_dump_logs();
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

  /* Unmap GR ctxbufs AFTER ch->rm_chan is freed per r535_gr_chan_dtor. */
  gr_cleanup_channel_ctx(ch->vmm, cs->gr_vas, cs->gr_map_sizes,
                         cs->gr_local_pas, cs->gr_local_sizes);

  if (ch->vmm && ch->gpfifo_gpu_va)
    nv_mmu_unmap_range(ch->vmm, ch->gpfifo_gpu_va,
                       NV_CHAN_GPFIFO_BYTES + NV_CHAN_KPUSH_BYTES);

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
  if ((oclass & 0xFFU) == 0xB5U) {
    /* NVC0B5_ALLOCATION_PARAMETERS (8 bytes) */
    struct {
      uint32_t version;
      uint32_t engineType;
    } cepar = {
      1U,
      (ch->engine_type >= NV2080_ENGINE_TYPE_COPY0 &&
       ch->engine_type <= NV2080_ENGINE_TYPE_COPY9)
          ? ch->engine_type
          : g_gr_ce_engine
    };
    rc = nv_gsp_rm_alloc(ch->rm_client, ch->rm_chan, h, oclass,
                         &cepar, (uint32_t)sizeof(cepar));
  } else {
    rc = nv_gsp_rm_alloc(ch->rm_client, ch->rm_chan, h, oclass, 0, 0);
  }
  if (rc == 0) {
    if (oclass == ADA_A) ch->rm_obj_gr = h;
    else if (oclass == ADA_COMPUTE_A) ch->rm_obj_comp = h;
    else if ((oclass & 0xFFU) == 0xB5U && !ch->rm_obj_ce) ch->rm_obj_ce = h;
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

static void gpfifo_append(struct chan_slot *cs, uint64_t pb_va, uint32_t bytes) {
  struct nv_channel *ch = &cs->ch;
  if ((pb_va >> 40) != 0) {
    static uint32_t hi_va_warns = 0;
    if (hi_va_warns++ < 16U) {
      uart_puts("[NV WARN] GP_ENTRY pb_va>=1TiB truncated! va=0x");
      uart_print_hex(pb_va);
      uart_puts(" chid="); print_int((int)ch->chid);
      uart_puts("\n");
    }
  }
  volatile uint32_t *userd = (volatile uint32_t *)cs->userd_va;
  uint32_t next_put = (ch->gpfifo_put + 1) & (NV_CHAN_GPFIFO_NUM - 1);
  /* Ensure GPFIFO ring has a free slot before overwriting an unread entry. */
  for (uint32_t spin = 0; spin < 200000; spin++) {
    uint32_t gp_get = userd[NV_USERD_GP_GET >> 2] & (NV_CHAN_GPFIFO_NUM - 1);
    if (next_put != gp_get)
      break;
    __asm__ volatile("pause");
  }
  volatile uint32_t *gp = (volatile uint32_t *)phys_to_virt(ch->gpfifo_phys);
  uint32_t idx = ch->gpfifo_put & (NV_CHAN_GPFIFO_NUM - 1);
  uint32_t w0 = (uint32_t)(pb_va & 0xFFFFFFFFULL);
  uint32_t w1 = ((uint32_t)(pb_va >> 32) & 0xFFU) | ((bytes >> 2) << 10);
  gp[idx * 2 + 0] = w0;
  gp[idx * 2 + 1] = w1;
  ch->gpfifo_put = next_put;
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

static void chan_doorbell_kick(struct chan_slot *cs) {
  struct nv_channel *ch = &cs->ch;
  volatile uint32_t *userd = (volatile uint32_t *)cs->userd_va;

  __asm__ volatile("sfence" ::: "memory");
  userd[NV_USERD_GP_PUT >> 2] = ch->gpfifo_put;
  __asm__ volatile("sfence" ::: "memory");
  if (!cs->userd_sys_bo.contig_phys)
    (void)userd[0]; /* flush BAR2 posted write if userd is in VRAM */
  nv_wr32(NV_USERMODE_NOTIFY_CHANNEL_PENDING, ch->doorbell_token);
}

static uint64_t kpush_emit_words(struct chan_slot *cs, const uint32_t *words,
                                 uint32_t nwords) {
  struct nv_channel *ch = &cs->ch;
  uint32_t max_words = (uint32_t)(NV_CHAN_KPUSH_BYTES / 4ULL);
  if (ch->kpush_cur + nwords > max_words)
    ch->kpush_cur = 0;
  uint32_t start = ch->kpush_cur;
  volatile uint32_t *dst = (volatile uint32_t *)phys_to_virt(ch->kpush_phys);
  for (uint32_t i = 0; i < nwords; i++)
    dst[start + i] = words[i];
  ch->kpush_cur += nwords;
  return ch->kpush_gpu_va + (uint64_t)start * 4ULL;
}

int nv_chan_submit_multi(struct nv_channel *ch, const uint64_t *push_vas,
                         const uint32_t *push_lens, uint32_t push_count,
                         const uint64_t *wait_sem_vas,
                         const uint64_t *wait_sem_vals, uint32_t wait_count,
                         uint64_t sig_sem_va, uint64_t sig_sem_val,
                         int trigger_msi, uint64_t *seqno_out) {
  if (!ch || !ch->used || wait_count > NV_CHAN_MAX_HW_WAITS) return -EINVAL;
  struct chan_slot *cs = (struct chan_slot *)ch;

  uint64_t fl = spinlock_acquire_irqsave(&g_chan_lock);

  /* 1. Optional batched 64-bit hardware semaphore acquires before pushbufs. */
  if (wait_count > 0 && wait_sem_vas && wait_sem_vals) {
    uint32_t w[NV_CHAN_MAX_HW_WAITS * 6U];
    uint32_t nw = 0;
    for (uint32_t i = 0; i < wait_count; i++) {
      uint64_t va = wait_sem_vas[i];
      if (!va) continue;
      uint64_t val = wait_sem_vals[i];
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_SEM_ADDR_LO, 5);
      w[nw++] = (uint32_t)(va & 0xFFFFFFFFULL);
      w[nw++] = (uint32_t)(va >> 32);
      w[nw++] = (uint32_t)(val & 0xFFFFFFFFULL);
      w[nw++] = (uint32_t)(val >> 32);
      w[nw++] = NVC36F_SEM_OP_ACQ_STRICT_GEQ | NVC36F_SEM_PAYLOAD_64BIT;
    }
    if (nw > 0) {
      uint64_t pb = kpush_emit_words(cs, w, nw);
      gpfifo_append(cs, pb, nw * 4U);
    }
  }

  /* 2. User command pushbuffers. */
  for (uint32_t i = 0; i < push_count; i++) {
    if (push_lens && push_lens[i] > 0) {
      ch->last_pb_va = push_vas[i];
      ch->last_pb_bytes = push_lens[i];
      gpfifo_append(cs, push_vas[i], push_lens[i]);
    }
  }

  /* 3. Optional 64-bit WFI semaphore release + non-stall MSI interrupt. */
  if (sig_sem_va != 0 || trigger_msi) {
    uint32_t w[8];
    uint32_t nw = 0;
    if (sig_sem_va != 0) {
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_SEM_ADDR_LO, 5);
      w[nw++] = (uint32_t)(sig_sem_va & 0xFFFFFFFFULL);
      w[nw++] = (uint32_t)(sig_sem_va >> 32);
      w[nw++] = (uint32_t)(sig_sem_val & 0xFFFFFFFFULL);
      w[nw++] = (uint32_t)(sig_sem_val >> 32);
      w[nw++] = NVC36F_SEM_OP_RELEASE | NVC36F_SEM_RELEASE_WFI_EN |
                NVC36F_SEM_PAYLOAD_64BIT;
    }
    if (trigger_msi) {
      w[nw++] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_NON_STALL_INTERRUPT, 1);
      w[nw++] = 0;
    }
    uint64_t pb = kpush_emit_words(cs, w, nw);
    gpfifo_append(cs, pb, nw * 4U);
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
  /* OFFSET_IN_UPPER/LOWER, OFFSET_OUT_UPPER/LOWER, PITCH_IN/OUT, LINE_LENGTH_IN, LINE_COUNT */
  dst[n++] = push_hdr_inc(NV_SUBCH_CE, NVA0B5_OFFSET_IN_UPPER, 8);
  dst[n++] = (uint32_t)(src_va >> 32);
  dst[n++] = (uint32_t)(src_va & 0xFFFFFFFFULL);
  dst[n++] = (uint32_t)(dst_va >> 32);
  dst[n++] = (uint32_t)(dst_va & 0xFFFFFFFFULL);
  dst[n++] = bytes;
  dst[n++] = bytes;
  dst[n++] = bytes;
  dst[n++] = 1;
  /* LAUNCH_DMA: NON_PIPELINED(2) | FLUSH_ENABLE(1<<2) | SRC_PITCH(1<<7) | DST_PITCH(1<<8) */
  dst[n++] = push_hdr_inc(NV_SUBCH_CE, NVA0B5_LAUNCH_DMA, 1);
  dst[n++] = 2U | (1U << 2) | (1U << 7) | (1U << 8);
  return n;
}

int nv_chan_selftest_ce(void) {
  const struct nv_hw_info *hw = nv_get_hw_info();
  if (!hw || !hw->ready || !hw->gsp_ready) {
    uart_puts("[NV M3] selftest skipped (no GSP-ready AD102)\n");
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

  const uint64_t SRC_VA = 0x10000000ULL;
  const uint64_t DST_VA = 0x10100000ULL;
  const uint64_t VRM_VA = 0x10200000ULL;
  const uint64_t PB_VA  = 0x10300000ULL;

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
  for (uint32_t i = 0; i < 1024; i++) {
    src[i] = 0xA55A0000U ^ (i * 0x01010101U);
    dst[i] = 0;
  }

  rc = nv_chan_create(&vmm, NV2080_ENGINE_TYPE_COPY0, &ch);
  if (rc != 0) {
    uart_puts("[NV M3] selftest nv_chan_create failed rc=");
    print_int(rc);
    uart_puts("\n");
    goto out_vram;
  }

  uint32_t ce_cls = hw->ce_class ? hw->ce_class : AMPERE_DMA_COPY_B;
  uint32_t actual_ce_cls = ce_cls;
  uint32_t hCe = alloc_rm_handle();
  rc = nv_chan_alloc_engine_obj(ch, hCe, ce_cls);
  if (rc != 0 && ce_cls != HOPPER_DMA_COPY_A) {
    actual_ce_cls = HOPPER_DMA_COPY_A;
    rc = nv_chan_alloc_engine_obj(ch, hCe, actual_ce_cls);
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
  /* Subchannel 4 SET_OBJECT (mthd 0x0000) NVCLASS expects 16-bit class ID. */
  pb[nw++] = push_hdr_inc(NV_SUBCH_CE, 0x0000U, 1);
  pb[nw++] = actual_ce_cls;
  nw += ce_emit_copy(&pb[nw], SRC_VA, VRM_VA, 4096U);
  nw += ce_emit_copy(&pb[nw], VRM_VA, DST_VA, 4096U);

  nv_mmu_flush_tlb(&vmm);

  uint64_t msi_before = nv_sync_irq_count();
  uint64_t t0_ns = nv_ptimer_read();
  uint32_t pb_bytes = nw * 4U;
  rc = nv_chan_submit(ch, &PB_VA, &pb_bytes, 1, 0, 0, sem_va, 0x123456789ABCDEF0ULL, 1, 0);
  if (rc != 0) goto out_sem;

  rc = nv_sync_wait_sem_slot(sem_slot, 0x123456789ABCDEF0ULL, 2000000ULL);
  uint64_t t1_ns = nv_ptimer_read();
  if (rc != 0) {
    struct chan_slot *cs = (struct chan_slot *)ch;
    volatile uint32_t *u = (volatile uint32_t *)cs->userd_va;
    uint32_t bar2_get = u ? u[NV_USERD_GP_GET >> 2] : 0xDEAD0000U;
    uint32_t bar2_put = u ? u[NV_USERD_GP_PUT >> 2] : 0xDEAD0000U;
    uint32_t pram_get = 0xDEAD0001U, pram_put = 0xDEAD0001U;
    if (!cs->userd_sys_bo.contig_phys) {
      nv_pramin_read(ch->userd_phys + NV_USERD_GP_GET, &pram_get, 4);
      nv_pramin_read(ch->userd_phys + NV_USERD_GP_PUT, &pram_put, 4);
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
    uart_puts("\n[NV M3] MMU fault status=0x"); uart_print_hex(nv_rd32(0xB83094U));
    uart_puts(" lo=0x"); uart_print_hex(nv_rd32(0xB83080U));
    uart_puts(" hi=0x"); uart_print_hex(nv_rd32(0xB83084U));
    uart_puts(" info=0x"); uart_print_hex(nv_rd32(0xB83090U));
    uart_puts("\n");
    nv_bar2_dump_debug(cs->userd_bar2_off);
    nv_gsp_dump_logs();
    goto out_sem;
  }
  uint64_t msi_after = nv_sync_irq_count();
  uint64_t lat_us = (t1_ns >= t0_ns) ? ((t1_ns - t0_ns) / 1000ULL) : 0ULL;

  for (uint32_t i = 0; i < 1024; i++) {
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
  uart_puts(")\n");

  /* M4: Verify GR golden context + channel PROMOTE_CTX + 0xC997 + sem + MSI. */
  struct nv_gart_bo gr_pb_bo = {0};
  struct nv_channel *gr_ch = 0;
  uint32_t gr_sem_slot = 0;
  uint64_t gr_sem_va = 0;
  const uint64_t GR_PB_VA = 0x10400000ULL;
  if (nv_gart_alloc(NV_PAGE_4K, 1, &gr_pb_bo) == 0 &&
      nv_mmu_map_range(&vmm, GR_PB_VA, NV_PAGE_4K, NV_PAGE_4K,
                       NV_MEM_TARGET_SYSMEM, gr_pb_bo.contig_phys,
                       &gr_pb_bo, 0, 0, 0, 0) == 0 &&
      nv_chan_create(&vmm, NV2080_ENGINE_TYPE_GRAPHICS, &gr_ch) == 0 &&
      nv_sync_alloc_sem_slot(&gr_sem_va, &gr_sem_slot) == 0) {
    uint32_t gr_cls = hw->gr_class ? hw->gr_class : ADA_A;
    uint32_t hGr = alloc_rm_handle();
    rc = nv_chan_alloc_engine_obj(gr_ch, hGr, gr_cls);
    if (rc != 0) {
      uart_puts("[NV M4] GR selftest alloc 0xC997 FAIL rc="); print_int(rc);
      uart_puts("\n");
    } else {
      uint32_t *gpb = (uint32_t *)phys_to_virt(gr_pb_bo.contig_phys);
      gpb[0] = push_hdr_inc(NV_SUBCH_3D, 0x0000U, 1);
      gpb[1] = gr_cls;
      nv_mmu_flush_tlb(&vmm);

      uint64_t gm0 = nv_sync_irq_count();
      uint64_t gt0 = nv_ptimer_read();
      uint32_t gpb_bytes = 8U;
      rc = nv_chan_submit(gr_ch, &GR_PB_VA, &gpb_bytes, 1, 0, 0,
                          gr_sem_va, 0xCAFE000000000001ULL, 1, 0);
      if (rc == 0)
        rc = nv_sync_wait_sem_slot(gr_sem_slot, 0xCAFE000000000001ULL, 2000000ULL);
      uint64_t gt1 = nv_ptimer_read();
      uint64_t gm1 = nv_sync_irq_count();
      if (rc == 0) {
        uint64_t glat = (gt1 >= gt0) ? ((gt1 - gt0) / 1000ULL) : 0ULL;
        uart_puts("[NV M4] GR chan+0xC997+sem PASS (msi_delta=");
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

void nv_chan_dump_active_debug(void) {
  uart_puts("[NV DIAG] sems[1..12]:");
  for (uint32_t s = 1; s <= 12U; s++) {
    uart_puts(" "); print_int((int)s);
    uart_puts("=0x"); uart_print_hex(nv_sync_read_sem(s));
  }
  uart_puts("\n");

  for (int i = 0; i < NV_CHAN_MAX; i++) {
    if (!g_chans[i].ch.used) continue;
    struct chan_slot *cs = &g_chans[i];
    struct nv_channel *ch = &cs->ch;
    volatile uint32_t *u = (volatile uint32_t *)cs->userd_va;
    uint32_t bget = u ? u[NV_USERD_GP_GET >> 2] : 0xDEAD0000U;
    uint32_t bput = u ? u[NV_USERD_GP_PUT >> 2] : 0xDEAD0000U;
    uint32_t pget = 0xDEAD0001U, pput = 0xDEAD0001U;
    if (!cs->userd_sys_bo.contig_phys && ch->userd_phys) {
      nv_pramin_read(ch->userd_phys + NV_USERD_GP_GET, &pget, 4);
      nv_pramin_read(ch->userd_phys + NV_USERD_GP_PUT, &pput, 4);
    }
    uart_puts("[NV DIAG] ch="); print_int((int)ch->chid);
    uart_puts(" eng=0x"); uart_print_hex(ch->engine_type);
    uart_puts(" tok=0x"); uart_print_hex(ch->doorbell_token);
    uart_puts(" sw_put="); print_int((int)ch->gpfifo_put);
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
    uint32_t gstart = (bget < NV_CHAN_GPFIFO_NUM && bget != bput)
                          ? bget
                          : ((ch->gpfifo_put > 8U) ? (ch->gpfifo_put - 8U) : 0U);
    uint32_t ngp = (bget < NV_CHAN_GPFIFO_NUM && bget != bput) ? 12U : 8U;
    for (uint32_t k = 0; k < ngp; k++) {
      uint32_t g = (gstart + k) & (NV_CHAN_GPFIFO_NUM - 1U);
      if (bget != bput && g == (bput & (NV_CHAN_GPFIFO_NUM - 1U)))
        break;
      uint32_t w0 = gp[g * 2 + 0];
      uint32_t w1 = gp[g * 2 + 1];
      uint64_t gva = ((uint64_t)(w1 & 0xFFU) << 32) | (uint64_t)w0;
      uint32_t gbytes = ((w1 >> 10) & 0x1FFFFFU) << 2;
      uart_puts("  gp["); uart_print_hex(g);
      uart_puts("] va=0x"); uart_print_hex(gva);
      uart_puts(" len="); print_int((int)gbytes);
      if (ch->vmm && k < 3U && gva && gbytes >= 4U) {
        uint64_t epte = 0, epa = 0;
        uint32_t epg = 0;
        int esys = 0;
        if (nv_mmu_lookup_pte(ch->vmm, gva, &epte, &epa, &epg, &esys) == 0) {
          uint32_t ndw = gbytes >> 2;
          if (ndw > 12U) ndw = 12U;
          uint32_t dw[12] = {0};
          if (esys) {
            volatile uint32_t *vp = (volatile uint32_t *)phys_to_virt(epa);
            for (uint32_t d = 0; d < ndw; d++) dw[d] = vp[d];
          } else {
            nv_pramin_read(epa, dw, ndw * 4U);
          }
          uart_puts(" dw:");
          for (uint32_t d = 0; d < ndw; d++) {
            uart_puts(" "); uart_print_hex(dw[d]);
          }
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
          uint32_t dw[24] = {0};
          if (psys) {
            volatile uint32_t *vp = (volatile uint32_t *)phys_to_virt(ppa);
            for (int k = 0; k < 24; k++) dw[k] = vp[k];
          } else {
            nv_pramin_read(ppa, dw, sizeof(dw));
          }
          uart_puts(" pb_dw:");
          for (int k = 0; k < 24; k++) {
            uart_puts(" "); uart_print_hex(dw[k]);
          }
        }
        uart_puts("\n");
      }
    }

    volatile uint32_t *kp = (volatile uint32_t *)phys_to_virt(ch->kpush_phys);
    uint32_t kstart = (ch->kpush_cur > 16U) ? (ch->kpush_cur - 16U) : 0U;
    uart_puts("  kpush["); print_int((int)kstart);
    uart_puts(".."); print_int((int)ch->kpush_cur); uart_puts("]:");
    for (uint32_t k = kstart; k < ch->kpush_cur && k < (uint32_t)(NV_CHAN_KPUSH_BYTES / 4ULL); k++) {
      uart_puts(" "); uart_print_hex(kp[k]);
    }
    uart_puts("\n");
  }
  uart_puts("[NV DIAG] PFIFO_INTR=0x"); uart_print_hex(nv_rd32(0x002100U));
  uart_puts(" PGRAPH_INTR=0x"); uart_print_hex(nv_rd32(0x400100U));
  uart_puts(" PGRAPH_STATUS=0x"); uart_print_hex(nv_rd32(0x400700U));
  uart_puts(" MMU fault status=0x"); uart_print_hex(nv_rd32(0xB83094U));
  uart_puts(" lo=0x"); uart_print_hex(nv_rd32(0xB83080U));
  uart_puts(" hi=0x"); uart_print_hex(nv_rd32(0xB83084U));
  uart_puts(" info=0x"); uart_print_hex(nv_rd32(0xB83090U));
  uart_puts("\n");
  nv_gsp_dump_logs();
}

#endif /* __x86_64__ */
