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
#define NVA06F_CTRL_CMD_GPFIFO_SCHEDULE         0xA06F0103U
#define NVA06F_CTRL_CMD_BIND                    0xA06F0104U
#define NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN 0xC36F0108U

#define NV2080_ENGINE_TYPE_GRAPHICS             0x00000001U
#define NV2080_ENGINE_TYPE_COPY0                0x00000009U
#define NV2080_ENGINE_TYPE_COPY9                0x00000012U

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

/* ---- Static Channel Pool & Lock ----------------------------------------- */

#define NV_CHAN_INST_SIZE   0x1000ULL
#define NV_CHAN_USERD_SIZE  0x1000ULL
#define NV_CHAN_GPFIFO_BYTES (NV_CHAN_GPFIFO_NUM * 8ULL) /* 8 KiB */
#define NV_CHAN_KPUSH_BYTES 0x4000ULL                   /* 16 KiB */
#define NV_CHAN_RESERVE_VA  0x0000000020000000ULL       /* kernel-helper VA base */
#define NV_CHAN_VA_STRIDE   0x10000ULL                  /* 64 KiB per channel */

struct chan_slot {
  struct nv_channel ch;
  struct nv_gart_bo ring_bo;  /* GPFIFO (8K) + kpush (16K) */
  struct nv_gart_bo mthd_bo;  /* CE fault method buffer (sysmem) */
  struct nv_gart_bo userd_sys_bo; /* fallback if VRAM disabled */
  struct nv_gart_bo inst_sys_bo;  /* fallback if VRAM disabled */
  volatile void *userd_va;
  uint64_t       userd_bar2_off;
};

static struct chan_slot g_chans[NV_CHAN_MAX];
static spinlock_t g_chan_lock;
static uint32_t g_next_rm_handle = 0xC1D00100U;
static uint32_t g_ce_mthdbuf_size = 0x10000U; /* 64 KiB fallback */
static uint32_t g_default_ce_engine = NV2080_ENGINE_TYPE_COPY0;
static int g_chan_subsys_init = 0;
static rm_fifo_dev_info_table_params_t g_fifo_dev_info;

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
  int rc = nv_gsp_rm_alloc(hClient, hClient, hClient, NV01_ROOT, &cpar, cpar_sz);
  if (rc != 0) return rc;

  uint32_t hDevice = alloc_rm_handle();
  rm_nv0080_alloc_params_t dpar;
  chan_zero(&dpar, sizeof(dpar));
  dpar.hClientShare = hClient;
  rc = nv_gsp_rm_alloc(hClient, hClient, hDevice, NV01_DEVICE_0, &dpar, sizeof(dpar));
  if (rc != 0) {
    nv_gsp_rm_free(hClient, 0, hClient);
    return rc;
  }

  uint32_t hSubdev = alloc_rm_handle();
  rm_nv2080_alloc_params_t spar;
  chan_zero(&spar, sizeof(spar));
  rc = nv_gsp_rm_alloc(hClient, hDevice, hSubdev, NV20_SUBDEVICE_0, &spar, sizeof(spar));
  if (rc != 0) {
    nv_gsp_rm_free(hClient, hClient, hDevice);
    nv_gsp_rm_free(hClient, 0, hClient);
    return rc;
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
    return rc;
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
    return rc;
  }

  vmm->rm_client = hClient;
  vmm->rm_device = hDevice;
  vmm->rm_vaspace_handle = hVas;
  /* Save subdevice handle inside kernel_managed_addr low bits? No, re-use or
   * allocate channel directly under hDevice; TSG goes under hDevice! */
  (void)hSubdev;
  return 0;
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
  if (slot_idx < 0) return -ENOSPC;

  struct chan_slot *cs = &g_chans[slot_idx];
  struct nv_channel *ch = &cs->ch;
  ch->vmm = vmm;
  ch->rm_client = vmm->rm_client;
  ch->rm_device = vmm->rm_device;
  ch->rm_vaspace = vmm->rm_vaspace_handle;

  /* Pick NV2080 engine type (Copy Engine vs Graphics). */
  uint32_t eng_type = engine_hint ? engine_hint : NV2080_ENGINE_TYPE_GRAPHICS;
  if (eng_type == NV2080_ENGINE_TYPE_COPY0)
    eng_type = g_default_ce_engine;
  ch->engine_type = eng_type;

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
  uint32_t gp_cls = hw->gpfifo_class ? hw->gpfifo_class : AMPERE_CHANNEL_GPFIFO_A;
  rm_chan_alloc_params_t chpar;
  chan_zero(&chpar, sizeof(chpar));
  chpar.gpFifoOffset = ch->gpfifo_gpu_va;
  chpar.gpFifoEntries = NV_CHAN_GPFIFO_NUM;
  /* Let GSP-RM allocate any free ChID >= KFIFO_NUM_GSP_RESERVED_CHANNELS
   * (setting PAGE_FIXED=1 with page=0 forces ChID=0 and fails with 0x51). */
  chpar.flags = 0;
  chpar.hVASpace = ch->rm_vaspace;
  chpar.engineType = eng_type;

  chpar.instanceMem.base = ch->inst_phys;
  chpar.instanceMem.size = ch->inst_size;
  chpar.instanceMem.addressSpace = ch->inst_sysmem ? 1U : 2U;
  chpar.instanceMem.cacheAttrib = ch->inst_sysmem ? 0U : 1U;

  chpar.userdMem.base = ch->userd_phys;
  chpar.userdMem.size = 0x200ULL;
  chpar.userdMem.addressSpace = cs->userd_sys_bo.contig_phys ? 1U : 2U;
  chpar.userdMem.cacheAttrib = cs->userd_sys_bo.contig_phys ? 0U : 1U;

  chpar.ramfcMem.base = ch->inst_phys;
  chpar.ramfcMem.size = 0x200ULL;
  chpar.ramfcMem.addressSpace = chpar.instanceMem.addressSpace;
  chpar.ramfcMem.cacheAttrib = chpar.instanceMem.cacheAttrib;

  chpar.mthdbufMem.base = ch->mthdbuf_phys;
  chpar.mthdbufMem.size = g_ce_mthdbuf_size;
  chpar.mthdbufMem.addressSpace = 1U; /* sysmem coherent */
  chpar.mthdbufMem.cacheAttrib = 0U;

  /* INTERNALFLAGS: PRIVILEGE=USER(0), ERROR_NOTIFIER=NONE(1<<2), ECC=NONE(1<<4). */
  chpar.internalFlags = (1U << 2) | (1U << 4);

  /* sizeof(chpar) is 368B (360B + 4B tpcConfigID + 4B trailing align pad). */
  uint32_t chpar_sz = (hw->fw_ver[0] == '5' && hw->fw_ver[1] == '7')
                          ? (uint32_t)sizeof(chpar)
                          : (uint32_t)(sizeof(chpar) - 8U);
  rc = nv_gsp_rm_alloc(ch->rm_client, ch->rm_device, ch->rm_chan, gp_cls,
                       &chpar, chpar_sz);
  if (rc != 0 && gp_cls != AMPERE_CHANNEL_GPFIFO_A) {
    rc = nv_gsp_rm_alloc(ch->rm_client, ch->rm_device, ch->rm_chan,
                         AMPERE_CHANNEL_GPFIFO_A, &chpar, chpar_sz);
  }
  if (rc != 0 && gp_cls != HOPPER_CHANNEL_GPFIFO_A) {
    rc = nv_gsp_rm_alloc(ch->rm_client, ch->rm_device, ch->rm_chan,
                         HOPPER_CHANNEL_GPFIFO_A, &chpar, chpar_sz);
  }
  if (rc != 0) {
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
    uart_puts(" sz="); print_int((int)chpar_sz);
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

  /* Query work submit token (doorbell handle), falling back to hw_chid. */
  rm_work_submit_token_params_t tok;
  tok.workSubmitToken = ch->hw_chid;
  if (nv_gsp_rm_ctrl(ch->rm_client, ch->rm_chan,
                     NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN,
                     &tok, sizeof(tok)) == 0 && tok.workSubmitToken != 0) {
    ch->doorbell_token = tok.workSubmitToken;
  } else {
    ch->doorbell_token = ch->hw_chid;
  }

  *out = ch;
  return 0;

fail:
  nv_chan_destroy(ch);
  return rc ? rc : -EIO;
}

void nv_chan_destroy(struct nv_channel *ch) {
  if (!ch || !ch->used) return;
  struct chan_slot *cs = (struct chan_slot *)ch;

  if (ch->rm_obj_ce) nv_gsp_rm_free(ch->rm_client, ch->rm_chan, ch->rm_obj_ce);
  if (ch->rm_obj_gr) nv_gsp_rm_free(ch->rm_client, ch->rm_chan, ch->rm_obj_gr);
  if (ch->rm_obj_comp) nv_gsp_rm_free(ch->rm_client, ch->rm_chan, ch->rm_obj_comp);
  if (ch->rm_chan) nv_gsp_rm_free(ch->rm_client, ch->rm_device, ch->rm_chan);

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
          : NV2080_ENGINE_TYPE_COPY0
    };
    rc = nv_gsp_rm_alloc(ch->rm_client, ch->rm_chan, h, oclass,
                         &cepar, (uint32_t)sizeof(cepar));
  } else {
    rc = nv_gsp_rm_alloc(ch->rm_client, ch->rm_chan, h, oclass, 0, 0);
  }
  if (rc == 0) {
    if (oclass == ADA_A) ch->rm_obj_gr = h;
    else if (oclass == ADA_COMPUTE_A) ch->rm_obj_comp = h;
    else ch->rm_obj_ce = h;
  }
  return rc;
}

int nv_chan_free_engine_obj(struct nv_channel *ch, uint32_t handle) {
  if (!ch || !ch->used || !ch->rm_chan || !handle)
    return -EINVAL;
  int rc = nv_gsp_rm_free(ch->rm_client, ch->rm_chan, handle);
  if (ch->rm_obj_gr == handle) ch->rm_obj_gr = 0;
  if (ch->rm_obj_comp == handle) ch->rm_obj_comp = 0;
  if (ch->rm_obj_ce == handle) ch->rm_obj_ce = 0;
  return rc;
}

/* ---- GPFIFO Entry Emit & Doorbell Kick ---------------------------------- */

static void gpfifo_append(struct chan_slot *cs, uint64_t pb_va, uint32_t bytes) {
  struct nv_channel *ch = &cs->ch;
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
  (void)nv_gsp_rm_free(vmm->rm_client, vmm->rm_client, vmm->rm_device);
  (void)nv_gsp_rm_free(vmm->rm_client, 0, vmm->rm_client);
  vmm->rm_vaspace_handle = 0;
  vmm->rm_device = 0;
  vmm->rm_client = 0;
}

static void chan_doorbell_kick(struct chan_slot *cs) {
  struct nv_channel *ch = &cs->ch;
  volatile uint32_t *userd = (volatile uint32_t *)cs->userd_va;

  __asm__ volatile("sfence" ::: "memory");
  userd[NV_USERD_GP_PUT >> 2] = ch->gpfifo_put;
  __asm__ volatile("sfence" ::: "memory");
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

int nv_chan_submit(struct nv_channel *ch, const uint64_t *push_vas,
                   const uint32_t *push_lens, uint32_t push_count,
                   uint64_t wait_sem_va, uint64_t wait_sem_val,
                   uint64_t sig_sem_va, uint64_t sig_sem_val,
                   int trigger_msi, uint64_t *seqno_out) {
  if (!ch || !ch->used) return -EINVAL;
  struct chan_slot *cs = (struct chan_slot *)ch;

  uint64_t fl = spinlock_acquire_irqsave(&g_chan_lock);

  /* 1. Optional 64-bit hardware semaphore acquire before user pushbufs. */
  if (wait_sem_va != 0) {
    uint32_t w[6];
    w[0] = push_hdr_inc(NV_SUBCH_HOST, NVC36F_SEM_ADDR_LO, 5);
    w[1] = (uint32_t)(wait_sem_va & 0xFFFFFFFFULL);
    w[2] = (uint32_t)(wait_sem_va >> 32);
    w[3] = (uint32_t)(wait_sem_val & 0xFFFFFFFFULL);
    w[4] = (uint32_t)(wait_sem_val >> 32);
    w[5] = NVC36F_SEM_OP_ACQ_STRICT_GEQ | NVC36F_SEM_PAYLOAD_64BIT;
    uint64_t pb = kpush_emit_words(cs, w, 6);
    gpfifo_append(cs, pb, 24);
  }

  /* 2. User command pushbuffers. */
  for (uint32_t i = 0; i < push_count; i++) {
    if (push_lens && push_lens[i] > 0)
      gpfifo_append(cs, push_vas[i], push_lens[i]);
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
    uart_puts("\n[NV M3] ADDRS pdb=0x"); uart_print_hex(vmm.pdb_phys);
    uart_puts(" gp=0x"); uart_print_hex(ch->gpfifo_phys);
    uart_puts(" pb=0x"); uart_print_hex(pb_bo.contig_phys);
    uart_puts(" src=0x"); uart_print_hex(src_bo.contig_phys);
    uart_puts(" dst=0x"); uart_print_hex(dst_bo.contig_phys);
    uart_puts(" inst=0x"); uart_print_hex(ch->inst_phys);
    uart_puts(" userd=0x"); uart_print_hex(ch->userd_phys);
    uart_puts(" vram=0x"); uart_print_hex(vram_pa);
    uart_puts("\n[NV M3] rB65000=0x"); uart_print_hex(nv_rd32(0xB65000U));
    uint32_t rl_id = 0, rl_pri = 0;
    for (uint32_t e = 0; e < g_fifo_dev_info.numEntries && e < NV2080_FIFO_DEV_INFO_MAX_ENTRIES; e++) {
      if (g_fifo_dev_info.entries[e].engineData[NV2080_ENGINE_INFO_RM_ENGINE_TYPE] == ch->engine_type) {
        rl_id = g_fifo_dev_info.entries[e].engineData[NV2080_ENGINE_INFO_RUNLIST];
        rl_pri = g_fifo_dev_info.entries[e].engineData[11]; /* RUNLIST_PRI_BASE */
        uart_puts(" engData[0..15]=");
        for (int k = 0; k < 16; k++) {
          uart_puts(" 0x"); uart_print_hex(g_fifo_dev_info.entries[e].engineData[k]);
        }
        break;
      }
    }
    if (rl_pri) {
      uart_puts("\n[NV M3] RL_PRI+88..98=");
      for (uint32_t off = 0x088U; off <= 0x098U; off += 4U) {
        uart_puts(" 0x"); uart_print_hex(nv_rd32(rl_pri + off));
      }
    }
    uint32_t ramfc[64];
    chan_zero(ramfc, sizeof(ramfc));
    if (!ch->inst_sysmem) {
      nv_pramin_read(ch->inst_phys, ramfc, sizeof(ramfc));
    } else {
      volatile const uint32_t *ip = (volatile const uint32_t *)phys_to_virt(ch->inst_phys);
      for (int k = 0; k < 64; k++) ramfc[k] = ip[k];
    }
    uart_puts("\n[NV M3] RAMFC 48/4c/88/8c/e4/e8/f4/f8=0x");
    uart_print_hex(ramfc[0x48 >> 2]); uart_puts(" 0x"); uart_print_hex(ramfc[0x4c >> 2]);
    uart_puts(" 0x"); uart_print_hex(ramfc[0x88 >> 2]); uart_puts(" 0x"); uart_print_hex(ramfc[0x8c >> 2]);
    uart_puts(" 0x"); uart_print_hex(ramfc[0xe4 >> 2]); uart_puts(" 0x"); uart_print_hex(ramfc[0xe8 >> 2]);
    uart_puts(" 0x"); uart_print_hex(ramfc[0xf4 >> 2]); uart_puts(" 0x"); uart_print_hex(ramfc[0xf8 >> 2]);
    uart_puts("\n");
    uint32_t rchid = ramfc[0xe8 >> 2] ? ramfc[0xe8 >> 2] : (ch->doorbell_token & 0xFFFFU);
    uint32_t alt_tok = (rl_id << 16) | (rchid & 0xFFFFU);
    if (alt_tok != ch->doorbell_token) {
      uart_puts("[NV M3] Retrying alt doorbell tok=0x"); uart_print_hex(alt_tok); uart_puts("\n");
      nv_wr32(NV_USERMODE_NOTIFY_CHANNEL_PENDING, alt_tok);
      int rc2 = nv_sync_wait_sem_slot(sem_slot, 0x123456789ABCDEF0ULL, 200000ULL);
      uart_puts("[NV M3] alt_tok rc="); print_int(rc2);
      uart_puts(" sem=0x"); uart_print_hex(nv_sync_read_sem(sem_slot));
      uart_puts(" bar2_get=0x"); uart_print_hex(u ? u[NV_USERD_GP_GET >> 2] : 0xDEAD0000U);
      uart_puts("\n");
    }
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
  rc = 0;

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

#endif /* __x86_64__ */
