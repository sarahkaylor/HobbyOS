#ifdef __x86_64__

#include "nv_priv.h"
#include "nv_internal.h"
#include "ext2_vfs.h"
#include "fs.h"
#include "frame.h"
#include "kmem.h"
#include "vfs.h"

#define NV_VGPU_MSG_FUNCTION_GET_GSP_STATIC_INFO       65U
#define NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO       72U
#define NV_VGPU_MSG_FUNCTION_SET_REGISTRY              73U
#define NV_VGPU_MSG_EVENT_GSP_INIT_DONE                0x1001U

#define NV2080_CTRL_CMD_GPU_GET_FERMI_GPC_INFO           0x20800137U
#define NV2080_CTRL_CMD_GPU_GET_FERMI_TPC_INFO           0x20800138U
#define NV2080_CTRL_CMD_INTERNAL_INTR_GET_KERNEL_TABLE   0x20800A5CU
#define NV2080_CTRL_CMD_INTERNAL_PERF_BOOST_SET_2X       0x20800A9AU
#define NV2080_CTRL_CMD_INTERNAL_PERF_BOOST_SET_3X       0x20800AA0U
#define NV2080_CTRL_CMD_INTERNAL_PERF_BOOST_CLEAR_3X     0x20800AA1U
#define NV2080_CTRL_CMD_PERF_BOOST                       0x2080200AU
#define NV2080_CTRL_CMD_PERF_SET_POWERSTATE              0x2080205BU
#define NV2080_CTRL_CMD_PERF_GET_CURRENT_PSTATE          0x20802068U
#define NV2080_CTRL_CMD_BUS_SET_PCIE_SPEED               0x20801805U
#define NV2080_CTRL_CMD_INTERNAL_INIT_USER_SHARED_DATA   0x20800AFEU
#define NV2080_CTRL_CMD_INTERNAL_USER_SHARED_DATA_SET_DATA_POLL 0x20800AFFU

#define NV2080_CTRL_PERF_POWER_SOURCE_AC                 0x00000000U
#define NV_PTRIM_SYS_GPCPLL_COEFF                        0x00137004U

#define NV2080_CTRL_PERF_BOOST_FLAGS_CMD_CLEAR           0x00000000U
#define NV2080_CTRL_PERF_BOOST_FLAGS_CMD_BOOST_TO_MAX    0x00000002U
#define NV2080_CTRL_PERF_BOOST_DURATION_MAX              3600U
#define NV2080_CTRL_PERF_BOOST_DURATION_VALID_MAX        3599U
#define NV2080_CTRL_PERF_BOOST_DURATION_INFINITE         0xFFFFFFFFU

#define GSP_FW_WPR_META_MAGIC    0xDC3AAE21371A60B3ULL
#define GSP_FW_WPR_META_REVISION 1ULL

struct nvfw_bin_hdr {
  uint32_t bin_magic;
  uint32_t bin_ver;
  uint32_t bin_size;
  uint32_t header_offset;
  uint32_t data_offset;
  uint32_t data_size;
};

struct nvfw_hs_header_v2 {
  uint32_t sig_prod_offset;
  uint32_t sig_prod_size;
  uint32_t patch_loc;
  uint32_t patch_sig;
  uint32_t meta_data_offset;
  uint32_t meta_data_size;
  uint32_t num_sig;
  uint32_t header_offset;
  uint32_t header_size;
};

struct nvfw_hs_load_header_v2 {
  uint32_t os_code_offset;
  uint32_t os_code_size;
  uint32_t os_data_offset;
  uint32_t os_data_size;
  uint32_t num_apps;
  struct {
    uint32_t offset;
    uint32_t size;
    uint32_t data_offset;
    uint32_t data_size;
  } app[];
};

struct rm_riscv_ucode_desc {
  uint32_t version;
  uint32_t bootloaderOffset;
  uint32_t bootloaderSize;
  uint32_t bootloaderParamOffset;
  uint32_t bootloaderParamSize;
  uint32_t riscvElfOffset;
  uint32_t riscvElfSize;
  uint32_t appVersion;
  uint32_t manifestOffset;
  uint32_t manifestSize;
  uint32_t monitorDataOffset;
  uint32_t monitorDataSize;
  uint32_t monitorCodeOffset;
  uint32_t monitorCodeSize;
  uint32_t bIsMonitorEnabled;
  uint32_t swbromCodeOffset;
  uint32_t swbromCodeSize;
  uint32_t swbromDataOffset;
  uint32_t swbromDataSize;
  uint32_t fbReservedSize;
  uint32_t bSignedAsCode;
};

struct gsp_wpr_meta {
  uint64_t magic;
  uint64_t revision;
  uint64_t sysmemAddrOfRadix3Elf;
  uint64_t sizeOfRadix3Elf;
  uint64_t sysmemAddrOfBootloader;
  uint64_t sizeOfBootloader;
  uint64_t bootloaderCodeOffset;
  uint64_t bootloaderDataOffset;
  uint64_t bootloaderManifestOffset;
  uint64_t sysmemAddrOfSignature;
  uint64_t sizeOfSignature;
  uint64_t gspFwRsvdStart;
  uint64_t nonWprHeapOffset;
  uint64_t nonWprHeapSize;
  uint64_t gspFwWprStart;
  uint64_t gspFwHeapOffset;
  uint64_t gspFwHeapSize;
  uint64_t gspFwOffset;
  uint64_t bootBinOffset;
  uint64_t frtsOffset;
  uint64_t frtsSize;
  uint64_t gspFwWprEnd;
  uint64_t fbSize;
  uint64_t vgaWorkspaceOffset;
  uint64_t vgaWorkspaceSize;
  uint64_t bootCount;
  uint64_t partitionRpcAddr;
  uint16_t partitionRpcRequestOffset;
  uint16_t partitionRpcReplyOffset;
  uint32_t elfCodeOffset;
  uint32_t elfDataOffset;
  uint32_t elfCodeSize;
  uint32_t elfDataSize;
  uint32_t lsUcodeVersion;
  uint8_t  gspFwHeapVfPartitionCount;
  uint8_t  flags;
  uint8_t  padding[2];
  uint32_t pmuReservedSize;
  uint64_t verified;
};
_Static_assert(sizeof(struct gsp_wpr_meta) == 256, "GspFwWprMeta must be 256 bytes");

struct libos_mem_region_arg {
  uint64_t id8;
  uint64_t pa;
  uint64_t size;
  uint8_t  kind;
  uint8_t  loc;
};

struct gsp_args_r535 {
  struct {
    uint64_t sharedMemPhysAddr;
    uint32_t pageTableEntryCount;
    uint64_t cmdQueueOffset;
    uint64_t statQueueOffset;
    uint64_t locklessCmdQueueOffset;
    uint64_t locklessStatQueueOffset;
  } msgq;
  struct {
    uint32_t oldLevel;
    uint32_t flags;
    uint8_t  bInPMTransition;
  } sr;
  uint32_t gpuInstance;
  struct {
    uint64_t pa;
    uint64_t size;
  } profilerArgs;
};

struct gsp_args_r570 {
  struct {
    uint64_t sharedMemPhysAddr;
    uint32_t pageTableEntryCount;
    uint64_t cmdQueueOffset;
    uint64_t statQueueOffset;
  } msgq;
  struct {
    uint32_t oldLevel;
    uint32_t flags;
    uint8_t  bInPMTransition;
  } sr;
  uint32_t gpuInstance;
  uint8_t  bDmemStack;
  struct {
    uint64_t pa;
    uint64_t size;
  } profilerArgs;
};

struct nv_acpi_method_data {
  uint8_t bValid;
  struct {
    uint32_t status;
    uint32_t acpiIdListLen;
    uint32_t acpiIdList[16];
  } dod;
  struct {
    uint32_t status;
    uint32_t jtCaps;
    uint16_t jtRevId;
    uint8_t  bSBIOSCaps;
  } jt;
  struct {
    uint32_t tableLen;
    struct { uint32_t a, b, c; } mode[16];
    struct { uint32_t a, b, c; } part[16];
    struct { uint32_t a, b, c; } state[16];
  } mux;
  struct {
    uint32_t status;
    uint32_t optimusCaps;
  } caps;
};

struct nv_businfo {
  uint16_t deviceID;
  uint16_t vendorID;
  uint16_t subdeviceID;
  uint16_t subvendorID;
  uint8_t  revisionID;
};

struct nv_vf_info {
  uint32_t totalVFs;
  uint32_t firstVFOffset;
  uint64_t FirstVFBar0Address;
  uint64_t FirstVFBar1Address;
  uint64_t FirstVFBar2Address;
  uint8_t  b64bitBar0;
  uint8_t  b64bitBar1;
  uint8_t  b64bitBar2;
};

struct gsp_system_info_r535 {
  uint64_t gpuPhysAddr;
  uint64_t gpuPhysFbAddr;
  uint64_t gpuPhysInstAddr;
  uint64_t nvDomainBusDeviceFunc;
  uint64_t simAccessBufPhysAddr;
  uint64_t pcieAtomicsOpMask;
  uint64_t consoleMemSize;
  uint64_t maxUserVa;
  uint32_t pciConfigMirrorBase;
  uint32_t pciConfigMirrorSize;
  uint8_t  oorArch;
  uint64_t clPdbProperties;
  uint32_t Chipset;
  uint8_t  bGpuBehindBridge;
  uint8_t  bMnocAvailable;
  uint8_t  bUpstreamL0sUnsupported;
  uint8_t  bUpstreamL1Unsupported;
  uint8_t  bUpstreamL1PorSupported;
  uint8_t  bUpstreamL1PorMobileOnly;
  uint8_t  upstreamAddressValid;
  struct nv_businfo FHBBusInfo;
  struct nv_businfo chipsetIDInfo;
  struct nv_acpi_method_data acpiMethodData;
  uint32_t hypervisorType;
  uint8_t  bIsPassthru;
  uint64_t sysTimerOffsetNs;
  struct nv_vf_info gspVFInfo;
};

struct gsp_system_info_r570 {
  uint64_t gpuPhysAddr;
  uint64_t gpuPhysFbAddr;
  uint64_t gpuPhysInstAddr;
  uint64_t gpuPhysIoAddr;
  uint64_t nvDomainBusDeviceFunc;
  uint64_t simAccessBufPhysAddr;
  uint64_t notifyOpSharedSurfacePhysAddr;
  uint64_t pcieAtomicsOpMask;
  uint64_t consoleMemSize;
  uint64_t maxUserVa;
  uint32_t pciConfigMirrorBase;
  uint32_t pciConfigMirrorSize;
  uint32_t PCIDeviceID;
  uint32_t PCISubDeviceID;
  uint32_t PCIRevisionID;
  uint32_t pcieAtomicsCplDeviceCapMask;
  uint8_t  oorArch;
  uint64_t clPdbProperties;
  uint32_t Chipset;
  uint8_t  bGpuBehindBridge;
  uint8_t  bFlrSupported;
  uint8_t  b64bBar0Supported;
  uint8_t  bMnocAvailable;
  uint32_t chipsetL1ssEnable;
  uint8_t  bUpstreamL0sUnsupported;
  uint8_t  bUpstreamL1Unsupported;
  uint8_t  bUpstreamL1PorSupported;
  uint8_t  bUpstreamL1PorMobileOnly;
  uint8_t  bSystemHasMux;
  uint8_t  upstreamAddressValid;
  struct nv_businfo FHBBusInfo;
  struct nv_businfo chipsetIDInfo;
  struct nv_acpi_method_data acpiMethodData;
  uint32_t hypervisorType;
  uint8_t  bIsPassthru;
  uint64_t sysTimerOffsetNs;
  struct nv_vf_info gspVFInfo;
  uint8_t  bIsPrimary;
  uint8_t  isGridBuild;
  uint32_t pcieConfigRegLinkCap;
  uint32_t gridBuildCsp;
  uint8_t  bPreserveVideoMemoryAllocations;
  uint8_t  bTdrEventSupported;
  uint8_t  bFeatureStretchVblankCapable;
  uint8_t  bEnableDynamicGranularityPageArrays;
  uint8_t  bClockBoostSupported;
  uint8_t  bRouteDispIntrsToCPU;
  uint64_t hostPageSize;
};
_Static_assert(sizeof(struct gsp_system_info_r570) == 928,
               "GspSystemInfo r570 must be 928 bytes");

struct fb_region_info_entry {
  uint64_t base __attribute__((aligned(8)));
  uint64_t limit __attribute__((aligned(8)));
  uint64_t reserved __attribute__((aligned(8)));
  uint32_t performance;
  uint8_t  supportCompressed;
  uint8_t  supportISO;
  uint8_t  bProtected;
  uint8_t  blackList[17];
};

struct fb_region_info_params {
  uint32_t numFBRegions;
  struct fb_region_info_entry fbRegion[16] __attribute__((aligned(8)));
};

struct gsp_static_info_r535 {
  uint8_t  grCapsBits[23];
  struct { uint32_t index, flags, length; uint8_t data[256]; } gidInfo;
  struct { uint32_t gpcMask; } gpcInfo;
  struct { uint32_t gpcId, tpcMask; } tpcInfo[32];
  struct { uint32_t gpcId, zcullMask; } zcullInfo[32];
  struct {
    uint32_t BoardID;
    char chipSKU[4];
    char chipSKUMod[2];
    char project[5];
    char projectSKU[5];
    char CDP[6];
    char projectSKUMod[2];
    uint32_t businessCycle;
  } SKUInfo;
  struct fb_region_info_params fbRegionInfoParams;
  uint32_t computeBranding;
  struct {
    uint32_t totalVFs, firstVfOffset, vfFeatureMask;
    uint64_t FirstVFBar0Address __attribute__((aligned(8)));
    uint64_t FirstVFBar1Address __attribute__((aligned(8)));
    uint64_t FirstVFBar2Address __attribute__((aligned(8)));
    uint64_t bar0Size __attribute__((aligned(8)));
    uint64_t bar1Size __attribute__((aligned(8)));
    uint64_t bar2Size __attribute__((aligned(8)));
    uint8_t  b64bitBar0, b64bitBar1, b64bitBar2;
    uint8_t  bSriovEnabled, bSriovHeavyEnabled;
    uint8_t  bEmulateVFBar0TlbInvalidationRegister;
    uint8_t  bClientRmAllocatedCtxBuffer;
  } sriovCaps;
  uint32_t sriovMaxGfid;
  uint32_t engineCaps[3];
  uint32_t SM_info[9];
  uint8_t  poisonFuseEnabled;
  uint64_t fb_length;
  uint32_t fbio_mask;
  uint32_t fb_bus_width;
  uint32_t fb_ram_type;
  uint32_t fbp_mask;
  uint32_t l2_cache_size;
  uint32_t gfxpBufferSize[8];
  uint32_t gfxpBufferAlignment[8];
  char     gpuNameString[64];
  char     gpuShortNameString[64];
  uint16_t gpuNameString_Unicode[64];
  uint8_t  bGpuInternalSku, bIsQuadroGeneric, bIsQuadroAd, bIsNvidiaNvs;
  uint8_t  bIsVgx, bGeforceSmb, bIsTitan, bIsTesla, bIsMobile;
  uint8_t  bIsGc6Rtd3Allowed, bIsGcOffRtd3Allowed, bIsGcoffLegacyAllowed;
  uint64_t bar1PdeBase;
  uint64_t bar2PdeBase;
  uint8_t  bVbiosValid;
  uint32_t vbiosSubVendor;
  uint32_t vbiosSubDevice;
  uint8_t  bPageRetirementSupported;
  uint8_t  bSplitVasBetweenServerClientRm;
  uint8_t  bClRootportNeedsNosnoopWAR;
  struct { uint32_t a, b; } displaylessMaxHeads;
  struct { uint32_t a, b, c; } displaylessMaxResolution;
  uint64_t displaylessMaxPixels;
  uint32_t hInternalClient;
  uint32_t hInternalDevice;
  uint32_t hInternalSubdevice;
  uint8_t  bSelfHostedMode;
  uint8_t  bAtsSupported;
  uint8_t  bIsGpuUefi;
};

struct gsp_static_info_r570 {
  uint8_t  grCapsBits[23];
  struct { uint32_t index, flags, length; uint8_t data[256]; } gidInfo;
  struct {
    uint32_t BoardID;
    char chipSKU[9];
    char chipSKUMod[5];
    uint32_t skuConfigVersion;
    char project[5];
    char projectSKU[5];
    char CDP[6];
    char projectSKUMod[2];
    uint32_t businessCycle;
  } SKUInfo;
  struct fb_region_info_params fbRegionInfoParams;
  struct {
    uint32_t totalVFs, firstVfOffset, vfFeatureMask;
    uint64_t FirstVFBar0Address __attribute__((aligned(8)));
    uint64_t FirstVFBar1Address __attribute__((aligned(8)));
    uint64_t FirstVFBar2Address __attribute__((aligned(8)));
    uint64_t bar0Size __attribute__((aligned(8)));
    uint64_t bar1Size __attribute__((aligned(8)));
    uint64_t bar2Size __attribute__((aligned(8)));
    uint8_t  b64bitBar0, b64bitBar1, b64bitBar2;
    uint8_t  bSriovEnabled, bSriovHeavyEnabled;
    uint8_t  bEmulateVFBar0TlbInvalidationRegister;
    uint8_t  bClientRmAllocatedCtxBuffer;
    uint8_t  bNonPowerOf2ChannelCountSupported;
    uint8_t  bVfResizableBAR1Supported;
  } sriovCaps;
  uint32_t sriovMaxGfid;
  uint32_t engineCaps[3];
  uint8_t  poisonFuseEnabled;
  uint64_t fb_length;
  uint64_t fbio_mask;
  uint32_t fb_bus_width;
  uint32_t fb_ram_type;
  uint64_t fbp_mask;
  uint32_t l2_cache_size;
  char     gpuNameString[64];
  char     gpuShortNameString[64];
  uint16_t gpuNameString_Unicode[64];
  uint8_t  bGpuInternalSku, bIsQuadroGeneric, bIsQuadroAd, bIsNvidiaNvs;
  uint8_t  bIsVgx, bGeforceSmb, bIsTitan, bIsTesla, bIsMobile;
  uint8_t  bIsGc6Rtd3Allowed, bIsGc8Rtd3Allowed, bIsGcOffRtd3Allowed;
  uint8_t  bIsGcoffLegacyAllowed, bIsMigSupported;
  uint16_t RTD3GC6TotalBoardPower;
  uint16_t RTD3GC6PerstDelay;
  uint64_t bar1PdeBase;
  uint64_t bar2PdeBase;
  uint8_t  bVbiosValid;
  uint32_t vbiosSubVendor;
  uint32_t vbiosSubDevice;
  uint8_t  bPageRetirementSupported;
  uint8_t  bSplitVasBetweenServerClientRm;
  uint8_t  bClRootportNeedsNosnoopWAR;
  struct { uint32_t a, b; } displaylessMaxHeads;
  struct { uint32_t a, b, c; } displaylessMaxResolution;
  uint64_t displaylessMaxPixels;
  uint32_t hInternalClient;
  uint32_t hInternalDevice;
  uint32_t hInternalSubdevice;
  uint8_t  bSelfHostedMode;
  uint8_t  bAtsSupported;
  uint8_t  bIsGpuUefi;
  uint8_t  bIsEfiInit;
  struct { uint32_t a, b, c; } ecidInfo[2];
  struct { uint64_t nonWprHeapOffset, frtsOffset; } fwWprLayoutOffset;
};
_Static_assert(sizeof(struct gsp_static_info_r570) == 1656,
               "GspStaticConfigInfo r570 must be 1656 bytes");
_Static_assert(__builtin_offsetof(struct gsp_static_info_r570, bar1PdeBase) == 1536,
               "bar1PdeBase offset must be 1536");
_Static_assert(__builtin_offsetof(struct gsp_static_info_r570, bar2PdeBase) == 1544,
               "bar2PdeBase offset must be 1544");
_Static_assert(__builtin_offsetof(struct gsp_static_info_r570, hInternalClient) == 1600,
               "hInternalClient offset must be 1600");

struct packed_registry_entry {
  uint32_t nameOffset;
  uint8_t  type;
  uint32_t data;
  uint32_t length;
};

struct packed_registry_table {
  uint32_t size;
  uint32_t numEntries;
  struct packed_registry_entry entries[];
};

struct intr_kernel_table_entry {
  uint16_t engineIdx;
  uint32_t pmcIntrMask;
  uint32_t vectorStall;
  uint32_t vectorNonStall;
};

struct intr_kernel_table_params {
  uint32_t tableLen;
  struct intr_kernel_table_entry table[128];
  struct { uint8_t s, e; } subtreeMap[7];
};

struct elf64_ehdr_nv {
  uint8_t  e_ident[16];
  uint16_t e_type;
  uint16_t e_machine;
  uint32_t e_version;
  uint64_t e_entry;
  uint64_t e_phoff;
  uint64_t e_shoff;
  uint32_t e_flags;
  uint16_t e_ehsize;
  uint16_t e_phentsize;
  uint16_t e_phnum;
  uint16_t e_shentsize;
  uint16_t e_shnum;
  uint16_t e_shstrndx;
};

struct elf64_shdr_nv {
  uint32_t sh_name;
  uint32_t sh_type;
  uint64_t sh_flags;
  uint64_t sh_addr;
  uint64_t sh_offset;
  uint64_t sh_size;
  uint32_t sh_link;
  uint32_t sh_info;
  uint64_t sh_addralign;
  uint64_t sh_entsize;
};

/* Global GSP boot state retained for resume/cleanup/sequencer */
static int g_is_r570;
static uint32_t g_boot_app_version;
static struct nv_dma_buf g_libos_buf;
static struct nv_dma_buf g_loginit_buf;
static struct nv_dma_buf g_logintr_buf;
static struct nv_dma_buf g_logrm_buf;
static struct nv_dma_buf g_rmargs_buf;
static struct nv_dma_buf g_shm_buf;
static struct nv_dma_buf g_wpr_meta_buf;
static struct nv_dma_buf g_boot_fw_buf;
static struct nv_dma_buf g_sig_buf;
static struct nv_dma_buf g_rx3_lvl0;
static struct nv_dma_buf g_rx3_lvl1;
static struct nv_dma_buf g_rx3_lvl2;
static struct nv_dma_buf g_booter_load_buf;
static struct nv_dma_buf g_booter_unload_buf;
static uint64_t *g_fw_page_phys;
static uint32_t g_fw_page_cnt;
static uint32_t g_fw_page_tbl_pages;

static uint32_t nv_strlen(const char *s) {
  uint32_t n = 0;
  while (s[n])
    n++;
  return n;
}

static void nv_strcpy(char *dst, const char *src, uint32_t cap) {
  uint32_t i = 0;
  while (i + 1 < cap && src[i]) {
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

static int nv_streq(const char *a, const char *b) {
  while (*a && *b && *a == *b) {
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static uint64_t libos_id8(const char *name) {
  uint64_t id = 0;
  for (int i = 0; i < 8 && name[i]; i++)
    id = (id << 8) | (uint8_t)name[i];
  return id;
}

static void create_pte_array(uint64_t *ptes, uint64_t phys, uint32_t size) {
  uint32_t n = (size + 4095U) / 4096U;
  for (uint32_t i = 0; i < n; i++)
    ptes[i] = phys + ((uint64_t)i << 12);
}

static uint32_t popcount32(uint32_t x) {
  uint32_t c = 0;
  while (x) {
    c += x & 1U;
    x >>= 1;
  }
  return c;
}

static int fls32_gsp(uint32_t x) {
  int r = 0;
  while (x) {
    r++;
    x >>= 1;
  }
  return r;
}

static int open_fw_file(const char *stem, const char *ver, struct file *f_out,
                        uint64_t *size_out) {
  static const char *const prefixes[] = {
      "/EXT/fw/nvidia/ad102/gsp/",
      "/EXT/fw/ad102/gsp/",
      "/EXT/fw/",
  };
  char path[VFS_PATH_MAX];
  for (int p = 0; p < 3; p++) {
    memset(f_out, 0, sizeof(*f_out));
    uint32_t n = 0;
    const char *pre = prefixes[p];
    while (*pre && n + 1 < sizeof(path))
      path[n++] = *pre++;
    const char *s = stem;
    while (*s && n + 1 < sizeof(path))
      path[n++] = *s++;
    if (ver && *ver) {
      if (n + 1 < sizeof(path))
        path[n++] = '-';
      const char *v = ver;
      while (*v && n + 1 < sizeof(path))
        path[n++] = *v++;
    }
    const char *ext = ".bin";
    while (*ext && n + 1 < sizeof(path))
      path[n++] = *ext++;
    path[n] = '\0';

    if (ext2v_open(path, 0, 0, f_out) == 0) {
      int64_t sz = ext2v_size(f_out);
      if (sz > 0) {
        *size_out = (uint64_t)sz;
        return 0;
      }
      ext2v_close(f_out);
    }
  }
  return -2;
}

static int load_fw_dma_file(const char *stem, const char *ver,
                            struct nv_dma_buf *out) {
  struct file f;
  uint64_t sz = 0;
  int rc = open_fw_file(stem, ver, &f, &sz);
  if (rc < 0)
    return rc;
  if (sz == 0 || sz > 32ULL * 1024ULL * 1024ULL) {
    ext2v_close(&f);
    return -22;
  }
  rc = nv_dma_alloc(out, (uint32_t)sz);
  if (rc < 0) {
    ext2v_close(&f);
    return rc;
  }
  uint64_t off = 0;
  while (off < sz) {
    uint32_t want = (sz - off > 65536ULL) ? 65536U : (uint32_t)(sz - off);
    int r = ext2v_pread(&f, out->virt + off, (int)want, (int64_t)off);
    if (r <= 0) {
      nv_dma_free(out);
      ext2v_close(&f);
      return -5;
    }
    off += (uint64_t)r;
  }
  ext2v_close(&f);
  return 0;
}

/* Stream .fwimage (many 4K pages -> radix3) + .fwsignature_ad10x directly from ext2. */
static int load_gsp_elf_radix3(const char *ver, uint64_t *fw_size_out) {
  struct file f;
  uint64_t elf_sz = 0;
  int rc = open_fw_file("gsp", ver, &f, &elf_sz);
  if (rc < 0)
    return rc;

  struct elf64_ehdr_nv ehdr;
  if (ext2v_pread(&f, &ehdr, sizeof(ehdr), 0) != (int)sizeof(ehdr)) {
    ext2v_close(&f);
    return -5;
  }
  if (ehdr.e_ident[0] != 0x7FU || ehdr.e_ident[1] != 'E' ||
      ehdr.e_ident[2] != 'L' || ehdr.e_ident[3] != 'F' ||
      ehdr.e_ident[4] != 2U || ehdr.e_shnum == 0 ||
      ehdr.e_shstrndx >= ehdr.e_shnum) {
    ext2v_close(&f);
    return -22;
  }

  uint32_t shtab_sz = (uint32_t)ehdr.e_shnum * (uint32_t)sizeof(struct elf64_shdr_nv);
  struct nv_dma_buf sh_buf;
  if (nv_dma_alloc(&sh_buf, shtab_sz) < 0) {
    ext2v_close(&f);
    return -12;
  }
  if (ext2v_pread(&f, sh_buf.virt, (int)shtab_sz, (int64_t)ehdr.e_shoff) !=
      (int)shtab_sz) {
    nv_dma_free(&sh_buf);
    ext2v_close(&f);
    return -5;
  }

  const struct elf64_shdr_nv *shdrs = (const struct elf64_shdr_nv *)sh_buf.virt;
  const struct elf64_shdr_nv *str_sh = &shdrs[ehdr.e_shstrndx];
  if (str_sh->sh_size == 0 || str_sh->sh_size > 65536ULL) {
    nv_dma_free(&sh_buf);
    ext2v_close(&f);
    return -22;
  }

  struct nv_dma_buf str_buf;
  if (nv_dma_alloc(&str_buf, (uint32_t)str_sh->sh_size + 1U) < 0) {
    nv_dma_free(&sh_buf);
    ext2v_close(&f);
    return -12;
  }
  if (ext2v_pread(&f, str_buf.virt, (int)str_sh->sh_size,
                  (int64_t)str_sh->sh_offset) != (int)str_sh->sh_size) {
    nv_dma_free(&str_buf);
    nv_dma_free(&sh_buf);
    ext2v_close(&f);
    return -5;
  }

  uint64_t img_off = 0, img_sz = 0, sig_off = 0, sig_sz = 0;
  int has_blackwell_sig = 0;
  for (uint16_t i = 0; i < ehdr.e_shnum; i++) {
    uint32_t noff = shdrs[i].sh_name;
    if (noff >= str_sh->sh_size)
      continue;
    const char *sname = (const char *)(str_buf.virt + noff);
    if (nv_streq(sname, ".fwimage")) {
      img_off = shdrs[i].sh_offset;
      img_sz = shdrs[i].sh_size;
    } else if (nv_streq(sname, ".fwsignature_ad10x")) {
      sig_off = shdrs[i].sh_offset;
      sig_sz = shdrs[i].sh_size;
    } else if (nv_streq(sname, ".fwsignature_gb10x") ||
               nv_streq(sname, ".fwsignature_gb20x")) {
      has_blackwell_sig = 1;
    }
  }
  if (!ver || !*ver)
    g_is_r570 = has_blackwell_sig ? 1 : 0;
  nv_dma_free(&str_buf);
  nv_dma_free(&sh_buf);

  if (!img_sz || !sig_sz) {
    uart_puts("[NV] FAIL: ELF missing .fwimage or .fwsignature_ad10x\n");
    ext2v_close(&f);
    return -22;
  }

  /* Read .fwsignature_ad10x */
  uint32_t sig_alloc = ((uint32_t)sig_sz + 255U) & ~255U;
  if (nv_dma_alloc(&g_sig_buf, sig_alloc) < 0) {
    ext2v_close(&f);
    return -12;
  }
  if (ext2v_pread(&f, g_sig_buf.virt, (int)sig_sz, (int64_t)sig_off) !=
      (int)sig_sz) {
    ext2v_close(&f);
    return -5;
  }
  g_sig_buf.size = sig_alloc;

  /* Stream .fwimage page by page into individual 4K frames + radix3 lvl2/1/0. */
  uint32_t npages = (uint32_t)((img_sz + 4095ULL) / 4096ULL);
  if (npages > 512U * 512U) {
    ext2v_close(&f);
    return -22;
  }

  uint32_t lvl2_sz = (((npages * 8U) + 4095U) & ~4095U);
  if (nv_dma_alloc(&g_rx3_lvl0, 4096U) < 0 ||
      nv_dma_alloc(&g_rx3_lvl1, 4096U) < 0 ||
      nv_dma_alloc(&g_rx3_lvl2, lvl2_sz) < 0) {
    ext2v_close(&f);
    return -12;
  }

  g_fw_page_tbl_pages = (npages * 8U + 4095U) / 4096U;
  uint64_t pa_tbl_phys = frame_alloc_contig((int)g_fw_page_tbl_pages);
  if (!pa_tbl_phys) {
    ext2v_close(&f);
    return -12;
  }
  g_fw_page_phys = (uint64_t *)phys_to_virt(pa_tbl_phys);
  g_fw_page_cnt = 0;

  *(uint64_t *)g_rx3_lvl0.virt = g_rx3_lvl1.phys;
  uint64_t *lvl1_ptes = (uint64_t *)g_rx3_lvl1.virt;
  uint32_t lvl2_pages = lvl2_sz / 4096U;
  for (uint32_t i = 0; i < lvl2_pages; i++)
    lvl1_ptes[i] = g_rx3_lvl2.phys + ((uint64_t)i << 12);

  uint64_t *lvl2_ptes = (uint64_t *)g_rx3_lvl2.virt;
  for (uint32_t i = 0; i < npages; i++) {
    uint64_t pa = frame_alloc();
    if (!pa) {
      ext2v_close(&f);
      return -12;
    }
    g_fw_page_phys[g_fw_page_cnt++] = pa;
    uint8_t *dst = (uint8_t *)phys_to_virt(pa);
    uint64_t foff = img_off + ((uint64_t)i << 12);
    uint64_t rem = img_sz - ((uint64_t)i << 12);
    uint32_t want = (rem > 4096ULL) ? 4096U : (uint32_t)rem;
    if (want < 4096U)
      memset(dst, 0, 4096U);
    if (ext2v_pread(&f, dst, (int)want, (int64_t)foff) != (int)want) {
      ext2v_close(&f);
      return -5;
    }
    lvl2_ptes[i] = pa;
  }

  ext2v_close(&f);
  *fw_size_out = img_sz;
  return 0;
}

static int run_booter_on_sec2(struct nv_dma_buf *blob, uint32_t mbox0_in,
                              uint32_t mbox1_in) {
  const struct nvfw_bin_hdr *hdr = (const struct nvfw_bin_hdr *)blob->virt;
  const struct nvfw_hs_header_v2 *hshdr =
      (const struct nvfw_hs_header_v2 *)(blob->virt + hdr->header_offset);
  const struct nvfw_hs_load_header_v2 *lhdr =
      (const struct nvfw_hs_load_header_v2 *)(blob->virt + hshdr->header_offset);

  const uint32_t *meta = (const uint32_t *)(blob->virt + hshdr->meta_data_offset);
  uint32_t loc = *(const uint32_t *)(blob->virt + hshdr->patch_loc);
  uint32_t sig_off = *(const uint32_t *)(blob->virt + hshdr->patch_sig);
  uint32_t cnt = *(const uint32_t *)(blob->virt + hshdr->num_sig);
  uint32_t sig_size = cnt ? (hshdr->sig_prod_size / cnt) : 0;

  uint32_t fuse_ver = meta[0];
  uint32_t engine_id = meta[1];
  uint32_t ucode_id = meta[2];

  struct nv_dma_buf fw_img;
  uint32_t alloc_sz = (hdr->data_size + 255U) & ~255U;
  if (nv_dma_alloc(&fw_img, alloc_sz) < 0)
    return -12;
  memcpy(fw_img.virt, blob->virt + hdr->data_offset, hdr->data_size);

  /* ga100_flcn_fw_signature */
  uint32_t reg_fuse = 0;
  if (engine_id & 0x00000001U)
    reg_fuse = nv_rd32(0x824140U + (ucode_id - 1U) * 4U);
  else if (engine_id & 0x00000004U)
    reg_fuse = nv_rd32(0x824100U + (ucode_id - 1U) * 4U);
  else if (engine_id & 0x00000400U)
    reg_fuse = nv_rd32(0x8241C0U + (ucode_id - 1U) * 4U);

  int idx = (int)cnt - 1;
  if (reg_fuse) {
    uint32_t rver = (uint32_t)fls32_gsp(reg_fuse);
    if (fuse_ver < rver) {
      nv_dma_free(&fw_img);
      return -22;
    }
    idx = (int)(fuse_ver - rver);
  }
  if (idx < 0 || (uint32_t)idx >= cnt) {
    nv_dma_free(&fw_img);
    return -22;
  }

  uint32_t src_sig = hshdr->sig_prod_offset + sig_off + (uint32_t)idx * sig_size;
  memcpy(fw_img.virt + loc, blob->virt + src_sig, sig_size);

  uint32_t imem_off = lhdr->app[0].offset;
  uint32_t imem_sz = lhdr->app[0].size;
  uint32_t dmem_off = lhdr->os_data_offset;
  uint32_t dmem_sz = lhdr->os_data_size;
  uint32_t dmem_sign = loc - lhdr->os_data_offset;
  uint32_t boot_addr = lhdr->app[0].offset;
  if (imem_off != 0U) {
    uart_puts("[NV] NOTE: sec2 booter app[0].offset=0x");
    uart_print_hex(imem_off);
    uart_puts("\n");
  }

  int rc = nv_falcon_reset_and_enable(NV_FLCN_SEC2_BASE, 1);
  if (rc == 0) {
    nv_mask32(NV_FLCN_SEC2_BASE + 0x624U, 0x00000080U, 0x00000080U);
    nv_wr32(NV_FLCN_SEC2_BASE + 0x10CU, 0);
    nv_mask32(NV_FLCN_SEC2_BASE + 0x600U, 0x00010007U, 0x00000005U);
    rc = nv_falcon_dma_write(NV_FLCN_SEC2_BASE, fw_img.virt, fw_img.phys,
                             imem_off, NV_FLCN_MEM_IMEM, 0, imem_sz, 1);
  }
  if (rc == 0) {
    rc = nv_falcon_dma_write(NV_FLCN_SEC2_BASE, fw_img.virt, fw_img.phys,
                             dmem_off, NV_FLCN_MEM_DMEM, 0, dmem_sz, 0);
  }
  if (rc == 0) {
    uint32_t m0 = 0, m1 = 0;
    rc = nv_falcon_boot_hs(NV_FLCN_SEC2_BASE, 0x1000U, dmem_sign,
                           (uint16_t)engine_id, (uint8_t)ucode_id, boot_addr,
                           mbox0_in, mbox1_in, &m0, &m1, 5000);
  }

  nv_dma_free(&fw_img);
  return rc;
}

int nv_gsp_seq_core_resume(void) {
  int rc = nv_falcon_reset_and_enable(NV_FLCN_GSP_BASE, 0);
  if (rc < 0)
    return rc;
  nv_mask32(NV_FLCN_GSP_BASE + 0x1668U, 0x00000111U, 0x00000111U);

  nv_wr32(NV_FLCN_GSP_BASE + 0x040U, (uint32_t)(g_libos_buf.phys & 0xFFFFFFFFULL));
  nv_wr32(NV_FLCN_GSP_BASE + 0x044U, (uint32_t)(g_libos_buf.phys >> 32));

  /* Start SEC2 */
  if (nv_rd32(NV_FLCN_SEC2_BASE + 0x100U) & 0x00000040U)
    nv_wr32(NV_FLCN_SEC2_BASE + 0x130U, 0x00000002U);
  else
    nv_wr32(NV_FLCN_SEC2_BASE + 0x100U, 0x00000002U);

  int ready = 0;
  for (int i = 0; i < 200000; i++) {
    if (nv_rd32(0x1180F8U) & 0x04000000U) {
      ready = 1;
      break;
    }
    nv_udelay(10);
  }
  if (!ready)
    return -110;

  uint32_t mbox0 = nv_rd32(NV_FLCN_SEC2_BASE + 0x040U);
  if (mbox0)
    return -5;

  nv_wr32(NV_FLCN_GSP_BASE + 0x080U, g_boot_app_version);
  return nv_gsp_riscv_active() ? 0 : -5;
}

static int send_set_system_info(void) {
  uint64_t bdf = ((uint64_t)g_nv_hw.bus << 8) | ((uint64_t)g_nv_hw.slot << 3) |
                 g_nv_hw.func;
  int err = 0;

  if (g_is_r570) {
    struct gsp_system_info_r570 *info = (struct gsp_system_info_r570 *)
        nv_gsp_rpc_get(NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO, sizeof(*info));
    if (!info)
      return -12;
    info->gpuPhysAddr = g_nv_hw.bar0_phys;
    info->gpuPhysFbAddr = g_nv_hw.bar1_phys;
    info->gpuPhysInstAddr = g_nv_hw.bar2_phys;
    info->nvDomainBusDeviceFunc = bdf;
    info->maxUserVa = 0x00007FFFFFFFFFFFULL;
    info->pciConfigMirrorBase = 0x088000U;
    info->pciConfigMirrorSize = 0x001000U;
    info->PCIDeviceID = ((uint32_t)g_nv_hw.device_id << 16) | g_nv_hw.vendor_id;
    info->PCISubDeviceID = nv_pci_read_cfg32(0x2CU);
    info->PCIRevisionID = g_nv_hw.revision;
    info->pcieConfigRegLinkCap = nv_pci_pcie_link_cap();
    /* PDB_PROP_CL_PCIE_CONFIG_ACCESSIBLE (0) | ASPM_L0S/L1_DISABLED (8,9) |
     * PDB_PROP_CL_IS_CHIPSET_IO_COHERENT (32) from chipset.c:clSyncWithGsp. */
    info->clPdbProperties =
        (1ULL << 0) | (1ULL << 8) | (1ULL << 9) | (1ULL << 32);
    info->bIsPrimary = 0;
    info->bPreserveVideoMemoryAllocations = 0;
    info->b64bBar0Supported = 0;
    info->hostPageSize = 4096ULL;
    (void)nv_gsp_rpc_push_reply(info, 2, 0, 0, &err);
  } else {
    struct gsp_system_info_r535 *info = (struct gsp_system_info_r535 *)
        nv_gsp_rpc_get(NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO, sizeof(*info));
    if (!info)
      return -12;
    info->gpuPhysAddr = g_nv_hw.bar0_phys;
    info->gpuPhysFbAddr = g_nv_hw.bar1_phys;
    info->gpuPhysInstAddr = g_nv_hw.bar2_phys;
    info->nvDomainBusDeviceFunc = bdf;
    info->maxUserVa = 0x00007FFFFFFFFFFFULL;
    info->pciConfigMirrorBase = 0x088000U;
    info->pciConfigMirrorSize = 0x001000U;
    (void)nv_gsp_rpc_push_reply(info, 2, 0, 0, &err);
  }
  return err;
}

static int send_set_registry(void) {
  static const struct {
    const char *key;
    uint32_t val;
  } kvs[6] = {
      {"RMSecBusResetEnable", 1U},
      {"RMForcePcieConfigSave", 1U},
      {"RMDevidCheckIgnore", 1U},
      /* Allow Gen2/Gen3/Gen4 + LOCK_AT_LOAD_ENABLE (bit 31) */
      {"RMPcieLinkSpeed", 0x80000015U},
      {"RmBootGspRmWithBoostClocks", 1U},
      {"RMRusdPollingInterval", 100U},
  };
  uint32_t str_len = 0;
  for (int i = 0; i < 6; i++)
    str_len += nv_strlen(kvs[i].key) + 1U;
  uint32_t tbl_sz = (uint32_t)sizeof(struct packed_registry_table) +
                    6U * (uint32_t)sizeof(struct packed_registry_entry) + str_len;

  struct packed_registry_table *tbl = (struct packed_registry_table *)
      nv_gsp_rpc_get(NV_VGPU_MSG_FUNCTION_SET_REGISTRY, tbl_sz);
  if (!tbl)
    return -12;

  tbl->size = tbl_sz;
  tbl->numEntries = 6U;
  uint32_t str_off = (uint32_t)sizeof(struct packed_registry_table) +
                     6U * (uint32_t)sizeof(struct packed_registry_entry);
  for (int i = 0; i < 6; i++) {
    uint32_t klen = nv_strlen(kvs[i].key) + 1U;
    tbl->entries[i].nameOffset = str_off;
    tbl->entries[i].type = 1U; /* REGISTRY_TABLE_ENTRY_TYPE_DWORD */
    tbl->entries[i].data = kvs[i].val;
    tbl->entries[i].length = 4U;
    memcpy((uint8_t *)tbl + str_off, kvs[i].key, klen);
    str_off += klen;
  }

  int err = 0;
  (void)nv_gsp_rpc_push_reply(tbl, 2, 0, 0, &err);
  return err;
}

static void record_fb_regions(const struct fb_region_info_params *info,
                              uint64_t heap_addr) {
  g_nv_hw.fb_region_nr = 0;
  uint64_t best_base = 0, best_size = 0;
  int last_usable = -1;

  uint32_t nr = info->numFBRegions;
  if (nr > NV_FB_REGION_MAX)
    nr = NV_FB_REGION_MAX;

  for (uint32_t i = 0; i < nr; i++) {
    const struct fb_region_info_entry *r = &info->fbRegion[i];
    if (!r->reserved && !r->bProtected) {
      uint64_t sz = (r->limit + 1ULL) - r->base;
      if (r->supportCompressed && r->supportISO) {
        g_nv_hw.fb_regions[g_nv_hw.fb_region_nr].base = r->base;
        g_nv_hw.fb_regions[g_nv_hw.fb_region_nr].size = sz;
        g_nv_hw.fb_region_nr++;
        if (sz > best_size) {
          best_base = r->base;
          best_size = sz;
        }
      }
      last_usable = (int)i;
    }
  }

  if (best_size == 0 && last_usable >= 0) {
    const struct fb_region_info_entry *r = &info->fbRegion[last_usable];
    best_base = r->base;
    best_size = (r->limit + 1ULL) - r->base;
  }

  /* Ensure usable range stays strictly below WPR2 / non-WPR heap! */
  if (best_base < heap_addr && best_base + best_size > heap_addr)
    best_size = heap_addr - best_base;

  g_nv_hw.vram_usable_base = best_base;
  g_nv_hw.vram_usable_size = best_size;
  for (uint32_t i = 0; i < g_nv_hw.fb_region_nr; i++) {
    uart_puts("[NV] FB region ");
    print_int((int)i);
    uart_puts(": base=");
    uart_print_hex(g_nv_hw.fb_regions[i].base);
    uart_puts(" size=");
    uart_print_hex(g_nv_hw.fb_regions[i].size);
    uart_puts("\n");
  }
}

static int fetch_static_info_and_intr(uint64_t heap_addr) {
  void *req = nv_gsp_rpc_get(NV_VGPU_MSG_FUNCTION_GET_GSP_STATIC_INFO,
                             g_is_r570
                                 ? (uint32_t)sizeof(struct gsp_static_info_r570)
                                 : (uint32_t)sizeof(struct gsp_static_info_r535));
  if (!req)
    return -12;

  int err = 0;
  uint32_t expect = g_is_r570 ? (uint32_t)sizeof(struct gsp_static_info_r570)
                              : (uint32_t)sizeof(struct gsp_static_info_r535);
  void *rep = nv_gsp_rpc_push_reply(req, 1, expect, 0, &err);
  if (!rep)
    return err ? err : -5;

  if (g_is_r570) {
    const struct gsp_static_info_r570 *s = (const struct gsp_static_info_r570 *)rep;
    g_nv_hw.internal_client = s->hInternalClient;
    g_nv_hw.internal_device = s->hInternalDevice;
    g_nv_hw.internal_subdevice = s->hInternalSubdevice;
    g_nv_hw.bar1_pde_base = s->bar1PdeBase;
    g_nv_hw.bar2_pde_base = s->bar2PdeBase;
    uart_puts("[NV] BAR PDBs: bar1=");
    uart_print_hex(g_nv_hw.bar1_pde_base);
    uart_puts(" bar2=");
    uart_print_hex(g_nv_hw.bar2_pde_base);
    uart_puts(" b2blk=");
    uart_print_hex(nv_rd32(0xB80F48U));
    uart_puts("\n");
    g_nv_hw.fbp_count = popcount32((uint32_t)s->fbp_mask) +
                        popcount32((uint32_t)(s->fbp_mask >> 32));
    nv_strcpy(g_nv_hw.gpu_name, s->gpuNameString, sizeof(g_nv_hw.gpu_name));
    record_fb_regions(&s->fbRegionInfoParams, heap_addr);
    nv_gsp_rpc_done(rep);

    /* Query GPC + TPC masks via internal RM controls on r570 */
    struct { uint32_t gpcMask; } gpc_p = {0};
    if (nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                       NV2080_CTRL_CMD_GPU_GET_FERMI_GPC_INFO, &gpc_p,
                       sizeof(gpc_p)) == 0) {
      for (int g = 0; g < 32; g++) {
        if (gpc_p.gpcMask & (1U << g)) {
          g_nv_hw.gpc_count++;
          struct { uint32_t gpcId, tpcMask; } tpc_p = {(uint32_t)g, 0};
          if (nv_gsp_rm_ctrl(g_nv_hw.internal_client,
                             g_nv_hw.internal_subdevice,
                             NV2080_CTRL_CMD_GPU_GET_FERMI_TPC_INFO, &tpc_p,
                             sizeof(tpc_p)) == 0)
            g_nv_hw.tpc_count += popcount32(tpc_p.tpcMask);
        }
      }
    }
  } else {
    const struct gsp_static_info_r535 *s = (const struct gsp_static_info_r535 *)rep;
    g_nv_hw.internal_client = s->hInternalClient;
    g_nv_hw.internal_device = s->hInternalDevice;
    g_nv_hw.internal_subdevice = s->hInternalSubdevice;
    g_nv_hw.bar1_pde_base = s->bar1PdeBase;
    g_nv_hw.bar2_pde_base = s->bar2PdeBase;
    uart_puts("[NV] BAR PDBs: bar1=");
    uart_print_hex(g_nv_hw.bar1_pde_base);
    uart_puts(" bar2=");
    uart_print_hex(g_nv_hw.bar2_pde_base);
    uart_puts(" b2blk=");
    uart_print_hex(nv_rd32(0xB80F48U));
    uart_puts("\n");
    g_nv_hw.fbp_count = popcount32(s->fbp_mask);
    nv_strcpy(g_nv_hw.gpu_name, s->gpuNameString, sizeof(g_nv_hw.gpu_name));
    record_fb_regions(&s->fbRegionInfoParams, heap_addr);
    for (int g = 0; g < 32; g++) {
      if (s->gpcInfo.gpcMask & (1U << g)) {
        g_nv_hw.gpc_count++;
        g_nv_hw.tpc_count += popcount32(s->tpcInfo[g].tpcMask);
      }
    }
    nv_gsp_rpc_done(rep);
  }

  /* Query GSP interrupt vector table and arm GSP stall + nonstall MSIs. */
  struct nv_dma_buf ktbl_buf;
  if (nv_dma_alloc(&ktbl_buf, sizeof(struct intr_kernel_table_params)) == 0) {
    struct intr_kernel_table_params *kt =
        (struct intr_kernel_table_params *)ktbl_buf.virt;
    if (nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                       NV2080_CTRL_CMD_INTERNAL_INTR_GET_KERNEL_TABLE, kt,
                       sizeof(*kt)) == 0) {
      uint32_t nonstall_vecs[128];
      uint32_t ns_nr = 0;
      uint32_t gsp_stall = 0xFFFFFFFFU;
      uint32_t len = kt->tableLen < 128U ? kt->tableLen : 128U;
      for (uint32_t i = 0; i < len; i++) {
        uint16_t eidx = kt->table[i].engineIdx;
        if (eidx == 50U /* MC_ENGINE_IDX_GSP */) {
          gsp_stall = kt->table[i].vectorStall;
          nv_intr_register_gsp(gsp_stall);
        }
        if (kt->table[i].vectorNonStall != 0xFFFFFFFFU && ns_nr < 128U) {
          nonstall_vecs[ns_nr++] = kt->table[i].vectorNonStall;
        }
      }
      nv_intr_register_nonstall_vecs(nonstall_vecs, ns_nr);
      nv_intr_enable_nonstall();
      uart_puts("[NV] INTR tableLen=");
      print_int((int)kt->tableLen);
      uart_puts(" gsp_stall=");
      print_int((int)gsp_stall);
      uart_puts(" nonstall=");
      print_int((int)ns_nr);
      uart_puts("\n");
      nv_wr32(NV_FLCN_GSP_BASE + 0x0004U, 0x00000040U);
    }
    nv_dma_free(&ktbl_buf);
  }

  return 0;
}

/* ---- GSP-RM User Shared Data (NV00DE / RUSD) live clock telemetry ---- */

#define NV00DE_RUSD_POLL_CLOCK   0x01ULL
#define NV00DE_RUSD_POLL_PERF    0x02ULL
#define NV00DE_RUSD_POLL_MEMORY  0x04ULL
#define NV00DE_RUSD_POLL_POWER   0x08ULL
#define NV00DE_RUSD_POLL_THERMAL 0x10ULL
#define NV00DE_RUSD_POLL_PCI     0x20ULL

#define RUSD_SEQ_START           0xFF00000000000000ULL

struct nv_rusd_bar1_info {
  volatile uint64_t ts;
  uint32_t bar1Size;
  uint32_t bar1AvailSize;
};

struct nv_rusd_pma_info {
  volatile uint64_t ts;
  uint64_t totalPmaMemory;
  uint64_t freePmaMemory;
};

struct nv_rusd_shadow_err {
  volatile uint64_t ts;
  uint32_t shadowErrContVal;
};

struct nv_rusd_gr_info {
  volatile uint64_t ts;
  uint8_t bCtxswLoggingEnabled;
};

struct nv_rusd_clk_public_infos {
  volatile uint64_t ts;
  uint32_t targetClkMHz[4]; /* 0=GRAPHICS, 1=MEMORY, 2=VIDEO, 3=SM */
};

struct nv_rusd_clk_throttle {
  volatile uint64_t ts;
  uint32_t reasonMask;
};

struct nv_rusd_perf_util {
  volatile uint64_t ts;
  uint32_t gpuPercentBusy;
  uint32_t memoryPercentBusy;
  struct {
    uint32_t clkPercentBusy;
    uint32_t samplingPeriodUs;
  } engUtil[4];
};

struct nv_rusd_mem_ecc {
  volatile uint64_t ts;
  struct {
    uint64_t correctedVolatile;
    uint64_t correctedAggregate;
    uint64_t uncorrectedVolatile;
    uint64_t uncorrectedAggregate;
  } count[3];
};

struct nv_rusd_cur_pstate {
  volatile uint64_t ts;
  uint32_t currentPstate;
};

struct nv_rusd_power_limits {
  volatile uint64_t ts;
  uint32_t requestedmW;
  uint32_t enforcedmW;
};

struct nv_rusd_temperature {
  volatile uint64_t ts;
  int32_t temperature; /* 24.8 fixed-point deg C */
};

struct nv_rusd_mem_row_remap {
  volatile uint64_t ts;
  uint32_t hist[5];
  uint32_t corrRows;
  uint32_t uncorrRows;
  uint8_t isPending;
  uint8_t hasFailure;
};

struct nv_rusd_avg_power {
  volatile uint64_t ts;
  uint32_t averageGpuPower;
  uint32_t averageModulePower;
  uint32_t averageMemoryPower;
};

struct nv_rusd_inst_power {
  volatile uint64_t ts;
  uint32_t instGpuPower;
  uint32_t instModulePower;
  uint32_t instCpuPower;
};

struct nv_rusd_pcie_data {
  volatile uint64_t ts;
  uint32_t data[9];
};

struct nv_rusd_shared_data {
  struct nv_rusd_bar1_info bar1MemoryInfo __attribute__((aligned(8)));
  struct nv_rusd_pma_info pmaMemoryInfo __attribute__((aligned(8)));
  struct nv_rusd_shadow_err shadowErrCont __attribute__((aligned(8)));
  struct nv_rusd_gr_info grInfo __attribute__((aligned(8)));
  struct nv_rusd_clk_public_infos clkPublicDomainInfos __attribute__((aligned(8)));
  struct nv_rusd_clk_throttle clkThrottleReason __attribute__((aligned(8)));
  struct nv_rusd_perf_util perfDevUtil __attribute__((aligned(8)));
  struct nv_rusd_mem_ecc memEcc __attribute__((aligned(8)));
  struct nv_rusd_cur_pstate perfCurrentPstate __attribute__((aligned(8)));
  struct nv_rusd_power_limits powerLimitGpu __attribute__((aligned(8)));
  struct nv_rusd_temperature temperatures[2] __attribute__((aligned(8)));
  struct nv_rusd_mem_row_remap memRowRemap __attribute__((aligned(8)));
  struct nv_rusd_avg_power avgPowerUsage __attribute__((aligned(8)));
  struct nv_rusd_inst_power instPowerUsage __attribute__((aligned(8)));
  struct nv_rusd_pcie_data pciBusData __attribute__((aligned(8)));
};

_Static_assert(sizeof(struct nv_rusd_shared_data) <= 4096U, "RUSD size");
_Static_assert(__builtin_offsetof(struct nv_rusd_shared_data,
                                  clkPublicDomainInfos) == 72U,
               "RUSD clkPublicDomainInfos offset");
_Static_assert(__builtin_offsetof(struct nv_rusd_shared_data,
                                  perfCurrentPstate) == 264U,
               "RUSD perfCurrentPstate offset");
_Static_assert(__builtin_offsetof(struct nv_rusd_shared_data,
                                  avgPowerUsage) == 368U,
               "RUSD avgPowerUsage offset");

static struct nv_dma_buf g_rusd_buf;
static int g_rusd_active;

static int rusd_ts_valid(uint64_t ts) {
  if (ts == 0ULL || ts == ~0ULL)
    return 0;
  if (ts >= RUSD_SEQ_START && (ts & 1ULL))
    return 0;
  return 1;
}

static int rusd_read_field(const void *src, void *dst, uint32_t len) {
  const volatile uint64_t *ts_ptr = (const volatile uint64_t *)src;
  for (int attempt = 0; attempt < 10; attempt++) {
    uint64_t ts0 = *ts_ptr;
    __asm__ volatile("lfence" ::: "memory");
    if (!rusd_ts_valid(ts0))
      continue;
    memcpy(dst, src, len);
    __asm__ volatile("lfence" ::: "memory");
    if (ts0 == *ts_ptr)
      return 1;
  }
  return 0;
}

static int init_rusd_telemetry(void) {
  if (g_rusd_active)
    return 0;
  if (!g_nv_hw.internal_client || !g_nv_hw.internal_subdevice)
    return -19;
  if (nv_dma_alloc(&g_rusd_buf, 4096U) < 0)
    return -12;
  nv_clflush_range(g_rusd_buf.virt, 4096U);

  struct {
    uint64_t physAddr;
  } init_p = { g_rusd_buf.phys };
  int init_rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client,
                               g_nv_hw.internal_subdevice,
                               NV2080_CTRL_CMD_INTERNAL_INIT_USER_SHARED_DATA,
                               &init_p, sizeof(init_p));
  if (init_rc < 0) {
    uart_puts("[NV] RUSD init rc=");
    print_int(init_rc);
    uart_puts("\n");
    return init_rc;
  }

  struct {
    uint64_t polledDataMask;
    uint32_t pollFrequencyMs;
    uint32_t pad;
  } poll_p = {
      NV00DE_RUSD_POLL_CLOCK | NV00DE_RUSD_POLL_PERF |
          NV00DE_RUSD_POLL_MEMORY | NV00DE_RUSD_POLL_POWER |
          NV00DE_RUSD_POLL_THERMAL | NV00DE_RUSD_POLL_PCI,
      100U,
      0U,
  };
  int poll_rc = nv_gsp_rm_ctrl(
      g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
      NV2080_CTRL_CMD_INTERNAL_USER_SHARED_DATA_SET_DATA_POLL, &poll_p,
      sizeof(poll_p));
  uart_puts("[NV] RUSD telemetry init_rc=");
  print_int(init_rc);
  uart_puts(" poll_rc=");
  print_int(poll_rc);
  uart_puts("\n");
  if (poll_rc == 0)
    g_rusd_active = 1;
  return poll_rc;
}

int nv_gsp_get_clocks(struct nv_clock_info *out) {
  if (!out)
    return -22;
  memset(out, 0, sizeof(*out));
  if (!g_rusd_active || !g_rusd_buf.virt)
    return -19;

  nv_clflush_range(g_rusd_buf.virt, sizeof(struct nv_rusd_shared_data));
  const struct nv_rusd_shared_data *sd =
      (const struct nv_rusd_shared_data *)g_rusd_buf.virt;

  struct nv_rusd_clk_public_infos clk;
  if (rusd_read_field(&sd->clkPublicDomainInfos, &clk, sizeof(clk))) {
    out->valid = 1;
    out->gpc_mhz = clk.targetClkMHz[0];
    out->mclk_mhz = clk.targetClkMHz[1];
    out->video_mhz = clk.targetClkMHz[2];
    out->sm_mhz = clk.targetClkMHz[3];
  }

  struct nv_rusd_cur_pstate pst;
  if (rusd_read_field(&sd->perfCurrentPstate, &pst, sizeof(pst)))
    out->pstate = pst.currentPstate;

  struct nv_rusd_clk_throttle thr;
  if (rusd_read_field(&sd->clkThrottleReason, &thr, sizeof(thr)))
    out->throttle = thr.reasonMask;

  struct nv_rusd_perf_util util;
  if (rusd_read_field(&sd->perfDevUtil, &util, sizeof(util))) {
    out->gpu_busy_pct = util.gpuPercentBusy;
    out->mem_busy_pct = util.memoryPercentBusy;
  }

  struct nv_rusd_avg_power avg_pwr;
  struct nv_rusd_inst_power inst_pwr;
  int got_avg = rusd_read_field(&sd->avgPowerUsage, &avg_pwr, sizeof(avg_pwr));
  int got_inst = rusd_read_field(&sd->instPowerUsage, &inst_pwr, sizeof(inst_pwr));
  if (got_inst && inst_pwr.instModulePower)
    out->power_mw = inst_pwr.instModulePower;
  else if (got_avg && avg_pwr.averageModulePower)
    out->power_mw = avg_pwr.averageModulePower;
  else if (got_inst && inst_pwr.instGpuPower)
    out->power_mw = inst_pwr.instGpuPower;
  else if (got_avg && avg_pwr.averageGpuPower)
    out->power_mw = avg_pwr.averageGpuPower;

  struct nv_rusd_power_limits lim;
  if (rusd_read_field(&sd->powerLimitGpu, &lim, sizeof(lim)))
    out->power_limit_mw = lim.enforcedmW ? lim.enforcedmW : lim.requestedmW;

  struct nv_rusd_temperature temp;
  if (rusd_read_field(&sd->temperatures[0], &temp, sizeof(temp)))
    out->temp_c = temp.temperature >> 8;

  uint16_t lnk_sta = nv_pci_pcie_link_sta();
  if (lnk_sta) {
    out->pcie_gen = (uint32_t)(lnk_sta & 0xFU);
    out->pcie_width = (uint32_t)((lnk_sta >> 4) & 0x3FU);
  }

  return out->valid ? 0 : -11;
}

static int nv_perf_boost_apply(int enable, uint32_t *used_cmd_out, int *ac_rc_out) {
  struct { uint32_t powerState; } pwr = { NV2080_CTRL_PERF_POWER_SOURCE_AC };
  int ac_rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                             NV2080_CTRL_CMD_PERF_SET_POWERSTATE, &pwr,
                             sizeof(pwr));
  if (ac_rc_out)
    *ac_rc_out = ac_rc;

  uint32_t used_cmd = 0;
  int rc = -22;

  if (enable) {
    struct {
      uint32_t flags;
      uint32_t boostDuration;
      uint32_t gfId;
      uint8_t  bOverrideInfinite;
      uint8_t  pad[3];
    } b3x = {
        NV2080_CTRL_PERF_BOOST_FLAGS_CMD_BOOST_TO_MAX,
        NV2080_CTRL_PERF_BOOST_DURATION_VALID_MAX,
        0U,
        0U,
        {0, 0, 0},
    };
    used_cmd = NV2080_CTRL_CMD_INTERNAL_PERF_BOOST_SET_3X;
    rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                        used_cmd, &b3x, sizeof(b3x));
    if (rc < 0) {
      b3x.boostDuration = NV2080_CTRL_PERF_BOOST_DURATION_INFINITE;
      rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                          used_cmd, &b3x, sizeof(b3x));
    }

    if (rc < 0) {
      struct {
        uint8_t  flags;
        uint8_t  pad[3];
        uint32_t duration;
      } b2x = {
          (uint8_t)NV2080_CTRL_PERF_BOOST_FLAGS_CMD_BOOST_TO_MAX,
          {0, 0, 0},
          NV2080_CTRL_PERF_BOOST_DURATION_VALID_MAX,
      };
      used_cmd = NV2080_CTRL_CMD_INTERNAL_PERF_BOOST_SET_2X;
      rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                          used_cmd, &b2x, sizeof(b2x));
      if (rc < 0) {
        b2x.duration = NV2080_CTRL_PERF_BOOST_DURATION_INFINITE;
        rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                            used_cmd, &b2x, sizeof(b2x));
      }
    }

    if (rc < 0) {
      struct {
        uint32_t flags;
        uint32_t duration;
      } boost = {
          NV2080_CTRL_PERF_BOOST_FLAGS_CMD_BOOST_TO_MAX,
          NV2080_CTRL_PERF_BOOST_DURATION_VALID_MAX,
      };
      used_cmd = NV2080_CTRL_CMD_PERF_BOOST;
      rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                          used_cmd, &boost, sizeof(boost));
    }
  } else {
    struct {
      uint8_t  bIsCudaClient;
      uint8_t  pad[3];
      uint32_t gfId;
    } c3x = {0U, {0, 0, 0}, 0U};
    used_cmd = NV2080_CTRL_CMD_INTERNAL_PERF_BOOST_CLEAR_3X;
    rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                        used_cmd, &c3x, sizeof(c3x));
    if (rc < 0) {
      struct {
        uint32_t flags;
        uint32_t duration;
      } clear_b = {NV2080_CTRL_PERF_BOOST_FLAGS_CMD_CLEAR, 0U};
      used_cmd = NV2080_CTRL_CMD_PERF_BOOST;
      rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                          used_cmd, &clear_b, sizeof(clear_b));
    }
  }

  if (used_cmd_out)
    *used_cmd_out = used_cmd;
  return rc;
}

void nv_gsp_log_clocks(const char *tag) {
  struct nv_clock_info ci;
  int rc = nv_gsp_get_clocks(&ci);
  if (rc < 0 && rc != -11)
    return;

  uint32_t bus_gen = 0;
  if (g_rusd_active && g_rusd_buf.virt) {
    const struct nv_rusd_shared_data *sd =
        (const struct nv_rusd_shared_data *)g_rusd_buf.virt;
    struct nv_rusd_pcie_data pd;
    if (rusd_read_field(&sd->pciBusData, &pd, sizeof(pd)))
      bus_gen = pd.data[0];
  }

  uart_puts("[NV] CLK(");
  uart_puts(tag ? tag : "?");
  uart_puts("): valid=");
  print_int((int)ci.valid);
  uart_puts(" pstate=0x");
  uart_print_hex(ci.pstate);
  uart_puts(" gpc=");
  print_int((int)ci.gpc_mhz);
  uart_puts("MHz mclk=");
  print_int((int)ci.mclk_mhz);
  uart_puts("MHz sm=");
  print_int((int)ci.sm_mhz);
  uart_puts("MHz busy=");
  print_int((int)ci.gpu_busy_pct);
  uart_puts("% pwr=");
  print_int((int)ci.power_mw);
  uart_puts("mW/");
  print_int((int)(ci.power_limit_mw / 1000U));
  uart_puts("W temp=");
  print_int((int)ci.temp_c);
  uart_puts("C pcie=Gen");
  print_int((int)ci.pcie_gen);
  uart_puts("x");
  print_int((int)ci.pcie_width);
  if (bus_gen) {
    uart_puts(" bus_gen=0x");
    uart_print_hex(bus_gen);
  }
  uart_puts(" thr=0x");
  uart_print_hex(ci.throttle);
  uart_puts("\n");

  if (tag && tag[0] == '3' && ci.valid && ci.pstate != 0x1U &&
      g_nv_hw.internal_client && g_nv_hw.internal_subdevice) {
    extern uint64_t timer_get_us(void);
    static uint64_t g_last_rearm_us;
    uint64_t now = timer_get_us();
    uint64_t prev = __atomic_load_n(&g_last_rearm_us, __ATOMIC_RELAXED);
    if (now >= prev + 15000000ULL &&
        __atomic_compare_exchange_n(&g_last_rearm_us, &prev, now, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
      uint32_t cmd = 0;
      (void)nv_perf_boost_apply(1, &cmd, 0);
    }
  }
}

int nv_perf_boost(int enable) {
  if (!g_nv_hw.internal_client || !g_nv_hw.internal_subdevice)
    return -19;

  uint32_t pll_before = nv_rd32(NV_PTRIM_SYS_GPCPLL_COEFF);
  struct { uint32_t currPstate; } pstate_before = {0}, pstate_after = {0};
  int prc_before = nv_gsp_rm_ctrl(g_nv_hw.internal_client,
                                  g_nv_hw.internal_subdevice,
                                  NV2080_CTRL_CMD_PERF_GET_CURRENT_PSTATE,
                                  &pstate_before, sizeof(pstate_before));

  uint32_t used_cmd = 0;
  int ac_rc = 0;
  int rc = nv_perf_boost_apply(enable, &used_cmd, &ac_rc);

  uint32_t pll_after = nv_rd32(NV_PTRIM_SYS_GPCPLL_COEFF);
  int prc_after = nv_gsp_rm_ctrl(g_nv_hw.internal_client,
                                 g_nv_hw.internal_subdevice,
                                 NV2080_CTRL_CMD_PERF_GET_CURRENT_PSTATE,
                                 &pstate_after, sizeof(pstate_after));
  uart_puts("[NV] PERF_BOOST ac_rc=");
  print_int(ac_rc);
  uart_puts(" cmd=0x");
  uart_print_hex(used_cmd);
  uart_puts(" rc=");
  print_int(rc);
  if (prc_before == 0 && prc_after == 0) {
    uart_puts(" pstate=0x");
    uart_print_hex(pstate_before.currPstate);
    uart_puts("->0x");
    uart_print_hex(pstate_after.currPstate);
  }
  uart_puts(" GPCPLL_COEFF=0x");
  uart_print_hex(pll_before);
  uart_puts("->0x");
  uart_print_hex(pll_after);
  uart_puts("\n");

  if (g_rusd_active && g_rusd_buf.virt) {
    const struct nv_rusd_shared_data *sd =
        (const struct nv_rusd_shared_data *)g_rusd_buf.virt;
    uint64_t ts0 = sd->clkPublicDomainInfos.ts;
    for (int t = 0; t < 150; t++) {
      nv_mdelay(2);
      nv_clflush_range((const void *)&sd->clkPublicDomainInfos, 32U);
      uint64_t ts1 = sd->clkPublicDomainInfos.ts;
      if (rusd_ts_valid(ts1) && ts1 != ts0)
        break;
    }
    nv_gsp_log_clocks(enable ? "boost" : "clear");
  }
  return rc;
}

int nv_gsp_init(struct nv_vbios_info *vbios) {
  static const char *const vers[3] = {"570.144", "535.113.01", ""};
  const char *chosen_ver = 0;

  if (!ext2v_mounted()) {
    uart_puts("[NV] FAIL: /EXT not mounted, cannot load GSP firmware\n");
    return -19;
  }

  for (int i = 0; i < 3; i++) {
    if (load_fw_dma_file("booter_load", vers[i], &g_booter_load_buf) == 0) {
      chosen_ver = vers[i];
      g_is_r570 = (i == 0);
      break;
    }
  }
  if (!chosen_ver) {
    uart_puts("[NV] FAIL: missing booter_load firmware under /EXT/fw/\n");
    return -2;
  }
  nv_strcpy(g_nv_hw.fw_ver, *chosen_ver ? chosen_ver : "custom",
            sizeof(g_nv_hw.fw_ver));

  struct nv_dma_buf bl_raw;
  if (load_fw_dma_file("booter_unload", chosen_ver, &g_booter_unload_buf) < 0 ||
      load_fw_dma_file("bootloader", chosen_ver, &bl_raw) < 0) {
    uart_puts("[NV] FAIL: missing booter_unload or bootloader firmware\n");
    return -2;
  }

  uint64_t elf_fw_size = 0;
  int rc = load_gsp_elf_radix3(chosen_ver, &elf_fw_size);
  if (rc < 0) {
    nv_dma_free(&bl_raw);
    return rc;
  }

  const struct nvfw_bin_hdr *bl_hdr = (const struct nvfw_bin_hdr *)bl_raw.virt;
  const struct rm_riscv_ucode_desc *bl_desc =
      (const struct rm_riscv_ucode_desc *)(bl_raw.virt + bl_hdr->header_offset);
  if (nv_dma_alloc(&g_boot_fw_buf, bl_hdr->data_size) < 0) {
    nv_dma_free(&bl_raw);
    return -12;
  }
  memcpy(g_boot_fw_buf.virt, bl_raw.virt + bl_hdr->data_offset, bl_hdr->data_size);
  uint32_t bl_code_off = bl_desc->monitorCodeOffset;
  uint32_t bl_data_off = bl_desc->monitorDataOffset;
  uint32_t bl_manifest_off = bl_desc->manifestOffset;
  g_boot_app_version = bl_desc->appVersion;
  nv_dma_free(&bl_raw);

  /* Shared cmdq/msgq + PTEs (0x40000 + 0x40000 + PTE pages) */
  uint32_t q_sz = 0x40000U;
  uint32_t pte_nr = (q_sz + q_sz) >> 12;
  pte_nr += (pte_nr * 8U + 4095U) / 4096U;
  uint32_t pte_sz = (pte_nr * 8U + 4095U) & ~4095U;
  if (nv_dma_alloc(&g_shm_buf, pte_sz + q_sz + q_sz) < 0)
    return -12;

  uint64_t *shm_ptes = (uint64_t *)g_shm_buf.virt;
  for (uint32_t i = 0; i < pte_nr; i++)
    shm_ptes[i] = g_shm_buf.phys + ((uint64_t)i << 12);

  nv_gsp_rpc_init(&g_shm_buf, pte_sz, pte_sz + q_sz, q_sz);

  /* Libos init args + LOGINIT/LOGINTR/LOGRM + RMARGS */
  if (nv_dma_alloc(&g_libos_buf, 0x1000U) < 0 ||
      nv_dma_alloc(&g_loginit_buf, 0x10000U) < 0 ||
      nv_dma_alloc(&g_logintr_buf, 0x10000U) < 0 ||
      nv_dma_alloc(&g_logrm_buf, 0x10000U) < 0 ||
      nv_dma_alloc(&g_rmargs_buf, 0x1000U) < 0 ||
      nv_dma_alloc(&g_wpr_meta_buf, 0x1000U) < 0)
    return -12;

  create_pte_array((uint64_t *)(g_loginit_buf.virt + 8U), g_loginit_buf.phys,
                   0x10000U);
  create_pte_array((uint64_t *)(g_logintr_buf.virt + 8U), g_logintr_buf.phys,
                   0x10000U);
  create_pte_array((uint64_t *)(g_logrm_buf.virt + 8U), g_logrm_buf.phys,
                   0x10000U);

  if (g_is_r570) {
    struct gsp_args_r570 *args = (struct gsp_args_r570 *)g_rmargs_buf.virt;
    args->msgq.sharedMemPhysAddr = g_shm_buf.phys;
    args->msgq.pageTableEntryCount = pte_nr;
    args->msgq.cmdQueueOffset = pte_sz;
    args->msgq.statQueueOffset = pte_sz + q_sz;
    args->bDmemStack = 1;
  } else {
    struct gsp_args_r535 *args = (struct gsp_args_r535 *)g_rmargs_buf.virt;
    args->msgq.sharedMemPhysAddr = g_shm_buf.phys;
    args->msgq.pageTableEntryCount = pte_nr;
    args->msgq.cmdQueueOffset = pte_sz;
    args->msgq.statQueueOffset = pte_sz + q_sz;
  }

  struct libos_mem_region_arg *largs =
      (struct libos_mem_region_arg *)g_libos_buf.virt;
  largs[0].id8 = libos_id8("LOGINIT");
  largs[0].pa = g_loginit_buf.phys;
  largs[0].size = 0x10000ULL;
  largs[0].kind = 1;
  largs[0].loc = 1;

  largs[1].id8 = libos_id8("LOGINTR");
  largs[1].pa = g_logintr_buf.phys;
  largs[1].size = 0x10000ULL;
  largs[1].kind = 1;
  largs[1].loc = 1;

  largs[2].id8 = libos_id8("LOGRM");
  largs[2].pa = g_logrm_buf.phys;
  largs[2].size = 0x10000ULL;
  largs[2].kind = 1;
  largs[2].loc = 1;

  largs[3].id8 = libos_id8("RMARGS");
  largs[3].pa = g_rmargs_buf.phys;
  largs[3].size = 0x1000ULL;
  largs[3].kind = 1;
  largs[3].loc = 1;

  /* Calculate AD102 WPR2 FB layout */
  uint64_t fb_size = g_nv_hw.vram_total;
  uint64_t vga_base = fb_size - 0x100000ULL;
  uint32_t vga_reg = nv_rd32(0x625F04U);
  if (vga_reg & 0x08U) {
    uint64_t va = (uint64_t)(vga_reg & 0xFFFFFF00U) << 8;
    vga_base = (va < vga_base) ? (fb_size - 0x20000ULL) : va;
  }
  uint64_t vga_size = fb_size - vga_base;

  uint64_t frts_size = 0x100000ULL;
  uint64_t frts_addr = (vga_base & ~0x1FFFFULL) - frts_size;
  uint64_t boot_addr =
      (frts_addr - g_boot_fw_buf.size) & ~0xFFFULL;
  uint64_t elf_addr =
      (boot_addr - elf_fw_size) & ~0xFFFFULL;

  uint64_t fb_gb = (fb_size + (1ULL << 30) - 1ULL) >> 30;
  uint64_t os_carveout = g_is_r570 ? (22ULL << 20) : (20ULL << 20);
  uint64_t min_mb = g_is_r570 ? 170ULL : 84ULL;
  uint64_t per_gb = (((96ULL << 10) * fb_gb) + 0xFFFFFULL) & ~0xFFFFFULL;
  uint64_t cli_alloc = (48ULL << 10) * 2048ULL;
  uint64_t heap_want = os_carveout + (8ULL << 20) + per_gb + cli_alloc;
  if (heap_want < (min_mb << 20))
    heap_want = (min_mb << 20);

  uint64_t heap_addr = (elf_addr - heap_want) & ~0xFFFFFULL;
  uint64_t heap_size = (elf_addr - heap_addr) & ~0xFFFFFULL;
  uint64_t wpr2_addr = (heap_addr - sizeof(struct gsp_wpr_meta)) & ~0xFFFFFULL;
  uint64_t nonwpr_size = 0x100000ULL;
  uint64_t nonwpr_addr = wpr2_addr - nonwpr_size;

  struct gsp_wpr_meta *meta = (struct gsp_wpr_meta *)g_wpr_meta_buf.virt;
  meta->magic = GSP_FW_WPR_META_MAGIC;
  meta->revision = GSP_FW_WPR_META_REVISION;
  meta->sysmemAddrOfRadix3Elf = g_rx3_lvl0.phys;
  meta->sizeOfRadix3Elf = elf_fw_size;
  meta->sysmemAddrOfBootloader = g_boot_fw_buf.phys;
  meta->sizeOfBootloader = g_boot_fw_buf.size;
  meta->bootloaderCodeOffset = bl_code_off;
  meta->bootloaderDataOffset = bl_data_off;
  meta->bootloaderManifestOffset = bl_manifest_off;
  meta->sysmemAddrOfSignature = g_sig_buf.phys;
  meta->sizeOfSignature = g_sig_buf.size;
  meta->gspFwRsvdStart = nonwpr_addr;
  meta->nonWprHeapOffset = nonwpr_addr;
  meta->nonWprHeapSize = nonwpr_size;
  meta->gspFwWprStart = wpr2_addr;
  meta->gspFwHeapOffset = heap_addr;
  meta->gspFwHeapSize = heap_size;
  meta->gspFwOffset = elf_addr;
  meta->bootBinOffset = boot_addr;
  meta->frtsOffset = frts_addr;
  meta->frtsSize = frts_size;
  meta->gspFwWprEnd = vga_base & ~0x1FFFFULL;
  meta->fbSize = fb_size;
  meta->vgaWorkspaceOffset = vga_base;
  meta->vgaWorkspaceSize = vga_size;

  g_nv_hw.fw_heap_base = nonwpr_addr;
  g_nv_hw.fw_heap_size = fb_size - nonwpr_addr;
  uart_puts("[NV] WPR2 layout: nonwpr=");
  uart_print_hex(nonwpr_addr);
  uart_puts(" wpr2=");
  uart_print_hex(wpr2_addr);
  uart_puts(" heap=");
  uart_print_hex(heap_addr);
  uart_puts(" heap_sz=");
  uart_print_hex(heap_size);
  uart_puts("\n");

  /* M1 WPR2 setup: run FWSEC-FRTS on GSP falcon! */
  rc = nv_fwsec_run_frts(vbios, frts_addr, (uint32_t)frts_size);
  if (rc < 0)
    return rc;

  /* Reset GSP into RISC-V mode before booter runs, and point MAILBOX to libos. */
  rc = nv_falcon_reset_and_enable(NV_FLCN_GSP_BASE, 0);
  if (rc < 0)
    return rc;
  nv_mask32(NV_FLCN_GSP_BASE + 0x1668U, 0x00000111U, 0x00000111U);
  nv_wr32(NV_FLCN_GSP_BASE + 0x040U, (uint32_t)(g_libos_buf.phys & 0xFFFFFFFFULL));
  nv_wr32(NV_FLCN_GSP_BASE + 0x044U, (uint32_t)(g_libos_buf.phys >> 32));
  g_nv_hw.ready = 1;

  /* Queue initial GSP-RM bootstrap RPCs before starting booter. */
  rc = send_set_system_info();
  if (rc == 0)
    rc = send_set_registry();
  if (rc < 0)
    return rc;

  /* Flush all DMA/GSP boot buffers so PCIe non-snoop reads never see stale lines. */
  nv_clflush_range(g_shm_buf.virt, g_shm_buf.size);
  nv_clflush_range(g_libos_buf.virt, g_libos_buf.size);
  nv_clflush_range(g_rmargs_buf.virt, g_rmargs_buf.size);
  nv_clflush_range(g_wpr_meta_buf.virt, g_wpr_meta_buf.size);
  nv_clflush_range(g_boot_fw_buf.virt, g_boot_fw_buf.size);
  nv_clflush_range(g_sig_buf.virt, g_sig_buf.size);
  nv_clflush_range(g_rx3_lvl0.virt, g_rx3_lvl0.size);
  nv_clflush_range(g_rx3_lvl1.virt, g_rx3_lvl1.size);
  nv_clflush_range(g_rx3_lvl2.virt, g_rx3_lvl2.size);
  for (uint32_t pi = 0; pi < g_fw_page_cnt; pi++)
    nv_clflush_range(phys_to_virt(g_fw_page_phys[pi]), 4096U);

  /* M2 Boot SEC2 booter_load with WprMeta physical address. */
  rc = run_booter_on_sec2(&g_booter_load_buf,
                          (uint32_t)(g_wpr_meta_buf.phys & 0xFFFFFFFFULL),
                          (uint32_t)(g_wpr_meta_buf.phys >> 32));
  if (rc < 0) {
    uart_puts("[NV] FAIL: SEC2 booter_load failed\n");
    return rc;
  }

  nv_wr32(NV_FLCN_GSP_BASE + 0x080U, g_boot_app_version);
  if (!nv_gsp_riscv_active()) {
    uart_puts("[NV] FAIL: GSP RISC-V not active after booter_load\n");
    return -5;
  }

  uart_puts("[NV] GSP RISC-V booted, awaiting GSP_INIT_DONE...\n");
  rc = nv_gsp_poll_msg(NV_VGPU_MSG_EVENT_GSP_INIT_DONE, 15000);
  if (rc < 0) {
    uart_puts("[NV] FAIL: timeout/error waiting for GSP_INIT_DONE\n");
    nv_gsp_rpc_dump_queues();
    if (g_shm_buf.virt && g_shm_buf.size >= 0x43000U) {
      const volatile uint64_t *ptes = (const volatile uint64_t *)g_shm_buf.virt;
      const volatile uint64_t *cmd_tx64 = (const volatile uint64_t *)(g_shm_buf.virt + 0x1000U);
      const volatile uint64_t *cmdq0 = (const volatile uint64_t *)(g_shm_buf.virt + 0x2000U);
      const volatile uint64_t *msgq0 = (const volatile uint64_t *)(g_shm_buf.virt + 0x42000U);
      const volatile uint32_t *cmdq0_32 = (const volatile uint32_t *)(g_shm_buf.virt + 0x2000U);
      uint32_t rpc_len = cmdq0_32[14]; /* offset 48+8 = 56 -> dword 14 */
      uint32_t msg_len = 48U + rpc_len;
      uint32_t qwords_chk = (msg_len + 7U) / 8U;
      if (qwords_chk > 512U)
        qwords_chk = 512U;
      uint64_t xsum = 0;
      for (uint32_t qi = 0; qi < qwords_chk; qi++)
        xsum ^= cmdq0[qi];
      uint32_t xsum32 = (uint32_t)(xsum >> 32) ^ (uint32_t)(xsum & 0xFFFFFFFFULL);

      uart_puts("[NV] SHM pa=");
      uart_print_hex(g_shm_buf.phys);
      uart_puts(" ptes=");
      for (int i = 0; i < 4; i++) {
        uart_puts(i ? "," : "");
        uart_print_hex(ptes[i]);
      }
      uart_puts("\n[NV] cmd_tx:");
      for (int i = 0; i < 4; i++) {
        uart_puts(" ");
        uart_print_hex(cmd_tx64[i]);
      }
      uart_puts("\n[NV] cmdq0 csum32=");
      uart_print_hex(xsum32);
      uart_puts(" msg_len=");
      print_int((int)msg_len);
      uart_puts("\n");
      for (int w = 0; w < 16; w += 4) {
        uart_puts("[NV] cmdq0 +");
        print_int(w);
        uart_puts(":");
        for (int k = 0; k < 4; k++) {
          uart_puts(" ");
          uart_print_hex(cmdq0[w + k]);
        }
        uart_puts("\n");
      }
      for (int w = 0; w < 8; w += 4) {
        uart_puts("[NV] msgq0 +");
        print_int(w);
        uart_puts(":");
        for (int k = 0; k < 4; k++) {
          uart_puts(" ");
          uart_print_hex(msgq0[w + k]);
        }
        uart_puts("\n");
      }
    }
    nv_gsp_dump_logs();
    return rc;
  }

  g_nv_hw.gsp_ready = 1;
  rc = fetch_static_info_and_intr(nonwpr_addr);
  if (rc < 0) {
    uart_puts("[NV] FAIL: GET_GSP_STATIC_INFO failed\n");
    g_nv_hw.gsp_ready = 0;
    return rc;
  }

  /* Release transient boot/fw buffers no longer referenced by GSP-RM. */
  nv_dma_free(&g_boot_fw_buf);
  nv_dma_free(&g_libos_buf);

  /* Initialize GSP-RM User Shared Data telemetry, request Gen4 PCIe, then boost. */
  (void)init_rusd_telemetry();
  {
    uint32_t lcap = nv_pci_pcie_link_cap();
    uint16_t sta_pre = nv_pci_pcie_link_sta();
    uint32_t max_spd = lcap & 0xFU;
    int spd_rc = 0;
    if (max_spd > 1U && max_spd <= 5U && (sta_pre & 0xFU) < max_spd) {
      struct { uint32_t busSpeed; } sp = { max_spd };
      spd_rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                              NV2080_CTRL_CMD_BUS_SET_PCIE_SPEED, &sp, sizeof(sp));
    }
    uint16_t sta_post = nv_pci_pcie_link_sta();
    uart_puts("[NV] PCIe link cap=0x");
    uart_print_hex(lcap);
    uart_puts(" sta=0x");
    uart_print_hex(sta_pre);
    uart_puts("->0x");
    uart_print_hex(sta_post);
    uart_puts(" (Gen");
    print_int((int)(sta_post & 0xFU));
    uart_puts("x");
    print_int((int)((sta_post >> 4) & 0x3FU));
    uart_puts(") spd_rc=");
    print_int(spd_rc);
    uart_puts("\n");
  }
  (void)nv_perf_boost(1);

  uart_puts("[NV] GSP-RM READY: ");
  uart_puts(g_nv_hw.gpu_name);
  uart_puts(" usable_fb=");
  print_int((int)(g_nv_hw.vram_usable_size >> 20));
  uart_puts(" MiB GPC=");
  print_int((int)g_nv_hw.gpc_count);
  uart_puts(" TPC=");
  print_int((int)g_nv_hw.tpc_count);
  uart_puts(" fw=");
  uart_puts(g_nv_hw.fw_ver);
  uart_puts("\n");

  return 0;
}

void nv_gsp_dump_logs(void) {
  nv_gsp_log_clocks("diag");
  nv_gsp_rpc_dump_queues();
  nv_gsp_drain_events();
  static const struct {
    const char *name;
    const struct nv_dma_buf *buf;
    uint32_t max_q;
  } logs[3] = {
      {"LOGINIT", &g_loginit_buf, 400U},
      {"LOGINTR", &g_logintr_buf, 128U},
      {"LOGRM", &g_logrm_buf, 128U},
  };
  for (int l = 0; l < 3; l++) {
    if (!logs[l].buf->virt || logs[l].buf->size < 16U)
      continue;
    const volatile uint64_t *hdr64 =
        (const volatile uint64_t *)logs[l].buf->virt;
    uint64_t put = hdr64[0];
    uint64_t cap = (logs[l].buf->size / 8U) - 1U;
    uint64_t n = put < cap ? put : cap;
    if (n > logs[l].max_q)
      n = logs[l].max_q;
    uart_puts("[NV] ");
    uart_puts(logs[l].name);
    uart_puts(" put=");
    uart_print_hex(put);
    uart_puts("\n");
    if (n == 0 || cap == 0)
      continue;
    uint64_t start_seq = (put > n) ? (put - n) : 0ULL;
    for (uint64_t off = 0; off < n; off += 4) {
      uint64_t seq_idx = start_seq + off + 1ULL;
      uart_puts("[NV] ");
      uart_puts(logs[l].name);
      uart_puts(" +");
      print_int((int)seq_idx);
      uart_puts(":");
      for (uint64_t k = 0; k < 4 && (off + k) < n; k++) {
        uint64_t slot = ((start_seq + off + k) % cap) + 1ULL;
        uart_puts(" ");
        uart_print_hex(hdr64[slot]);
      }
      uart_puts("\n");
    }
  }
}

int nv_init(void) {
  int rc = nv_pci_probe_and_init();
  if (rc < 0)
    return rc;

  struct nv_vbios_info vbios;
  rc = nv_vbios_init(&vbios);
  if (rc < 0)
    return rc;

  rc = nv_gsp_init(&vbios);
  nv_vbios_fini(&vbios);
  return rc;
}

#endif /* __x86_64__ */
