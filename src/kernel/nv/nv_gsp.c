#ifdef __x86_64__

/*
 * nv_gsp.c - NVIDIA Ada (AD102: RTX 6000 Ada, RTX 4090) and Blackwell (GB202:
 * RTX 5090) GSP-RM firmware boot, bootstrap RPCs, RUSD live telemetry, and
 * P-state / PCIe Gen4-Gen5 performance management.
 *
 * Ada boot pipeline:
 *   1. Stream gsp-<ver>.bin ELF (.fwimage -> scattered 4 KiB pages indexed by
 *      a 3-level radix3 page table; .fwsignature_ad10x -> 256 B-aligned DMA buf)
 *      plus booter_load, booter_unload, and RISC-V bootloader blobs from /EXT.
 *   2. Compute top-of-VRAM WPR2 layout and run FWSEC-FRTS on GSP Falcon.
 *   3. Switch GSP to RISC-V mode, hand g_libos_buf.phys via GSP MAILBOX0/1,
 *      queue pre-boot RPCs (SET_SYSTEM_INFO, SET_REGISTRY), clflush DMA memory.
 *   4. Run HS-signed booter_load on SEC2 with g_wpr_meta_buf.phys; SEC2 copies
 *      firmware into WPR2, verifies signatures, locks WPR2, and starts GSP.
 *
 * Blackwell (GB202) boot pipeline (upstream Linux nouveau gh100/gb202):
 *   1. Wait for FSP ROM secure boot complete (NV_THERM_I2CS_SCRATCH == 0xFF).
 *   2. Load gsp-570.144.bin (.fwimage -> radix3 + .fwsignature_gb20x),
 *      bootloader-570.144.bin, and fmc-570.144.bin (ELF32 image/hash/pkey/sig).
 *   3. Populate GspFwWprMeta sizes only (ACR computes FB offsets) and
 *      GSP_FMC_BOOT_PARAMS, queue pre-boot RPCs, and clflush all DMA memory.
 *   4. Send MCTP/NVDM COT v2 message to FSP to authenticate and boot GSP-FMC,
 *      poll GSP Falcon lockdown release, then await GSP_INIT_DONE.
 *
 * Common post-boot pipeline:
 *   5. Wait for GSP_INIT_DONE, fetch static GPU/BAR/IRQ/WPR tables, arm MSIs,
 *      start RUSD telemetry, negotiate PCIe Gen4/Gen5, and apply P0 perf boost.
 */

#include "nv_priv.h"
#include "nv_internal.h"
#include "ext2_vfs.h"
#include "fs.h"
#include "frame.h"
#include "kmem.h"
#include "vfs.h"

/* Negative POSIX errno codes used across the bare-metal NV kernel subsystem. */
static constexpr int NV_ERR_NOENT    = -2;
static constexpr int NV_ERR_IO       = -5;
static constexpr int NV_ERR_AGAIN    = -11;
static constexpr int NV_ERR_NOMEM    = -12;
static constexpr int NV_ERR_NODEV    = -19;
static constexpr int NV_ERR_INVAL    = -22;
static constexpr int NV_ERR_TIMEDOUT = -110;

/* Common architectural sizes, bit shifts, and alignment masks. */
static constexpr uint32_t NV_PAGE_SHIFT       = 12U;
static constexpr uint32_t NV_PAGE_SIZE        = 1U << NV_PAGE_SHIFT;      /* 4 KiB */
static constexpr uint32_t NV_PAGE_MASK        = NV_PAGE_SIZE - 1U;
static constexpr uint32_t NV_PTE_SIZE         = 8U;                       /* 64-bit phys addr */
static constexpr uint32_t NV_QWORD_BYTES      = 8U;
static constexpr uint32_t NV_QWORD_MASK       = NV_QWORD_BYTES - 1U;
static constexpr uint32_t NV_DMA_256B_ALIGN   = 256U;                     /* Falcon DMA granularity */
static constexpr uint32_t NV_DMA_256B_MASK    = NV_DMA_256B_ALIGN - 1U;
static constexpr uint32_t NV_BITS_PER_BYTE    = 8U;
static constexpr uint32_t NV_HI32_SHIFT       = 32U;
static constexpr uint64_t NV_LO32_MASK        = 0xFFFFFFFFULL;
static constexpr uint32_t NV_KIB_SHIFT        = 10U;
static constexpr uint32_t NV_MIB_SHIFT        = 20U;
static constexpr uint32_t NV_GIB_SHIFT        = 30U;
static constexpr uint64_t NV_GIB_BYTES        = 1ULL << NV_GIB_SHIFT;
static constexpr uint32_t NV_MW_PER_WATT      = 1000U;

static constexpr uint64_t NV_ALIGN_4K_MASK    = 0xFFFULL;
static constexpr uint64_t NV_ALIGN_64K_MASK   = 0xFFFFULL;
static constexpr uint64_t NV_ALIGN_128K_MASK  = 0x1FFFFULL;
static constexpr uint64_t NV_ALIGN_1M_MASK    = 0xFFFFFULL;

/* GSP-RM vGPU RPC message functions and event IDs (r535 / r570.144). */
static constexpr uint32_t NV_VGPU_MSG_FUNCTION_UNLOADING_GUEST_DRIVER = 47U;
static constexpr uint32_t NV_VGPU_MSG_FUNCTION_GET_GSP_STATIC_INFO    = 65U;
static constexpr uint32_t NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO    = 72U;
static constexpr uint32_t NV_VGPU_MSG_FUNCTION_SET_REGISTRY           = 73U;
static constexpr uint32_t NV_VGPU_MSG_EVENT_GSP_INIT_DONE             = 0x1001U;

/* Clean GSP-RM unload constants (upstream r535_gsp_fini / gh100_gsp_fini / tu102_gsp_fini). */
static constexpr uint32_t NV2080_CTRL_GPU_SET_POWER_STATE_GPU_LEVEL_0 = 0x00000000U;
static constexpr uint32_t NV_GSP_LIBOS_PROCESSOR_SUSPENDED            = 0x80000000U;
static constexpr int      NV_GSP_UNLOAD_SUSPEND_TIMEOUT_MS            = 2000;
static constexpr int      NV_GSP_UNLOAD_HALT_TIMEOUT_MS               = 4000;
static constexpr uint32_t NV_BOOTER_UNLOAD_MBOX_NORMAL                = 0x000000FFU;
static constexpr uint32_t NV_RPC_UNLOAD_STRUCT_SIZE                   = 8U;

/* nv_gsp_rpc_push_reply() wait_reply modes (see nv_gsp_rpc.c). */
static constexpr int GSP_RPC_WAIT_REPLY     = 1; /* Synchronous RPC: wait for reply */
static constexpr int GSP_RPC_PUSH_BOOTSTRAP = 2; /* Pre-boot enqueue: sequence=0, no wait */

/* GSP-RM internal subdevice (NV2080) control command opcodes. */
static constexpr uint32_t NV2080_CTRL_CMD_GPU_GET_FERMI_GPC_INFO                = 0x20800137U;
static constexpr uint32_t NV2080_CTRL_CMD_GPU_GET_FERMI_TPC_INFO                = 0x20800138U;
static constexpr uint32_t NV2080_CTRL_CMD_INTERNAL_INTR_GET_KERNEL_TABLE        = 0x20800A5CU;
static constexpr uint32_t NV2080_CTRL_CMD_INTERNAL_PERF_BOOST_SET_2X            = 0x20800A9AU;
static constexpr uint32_t NV2080_CTRL_CMD_INTERNAL_PERF_BOOST_SET_3X            = 0x20800AA0U;
static constexpr uint32_t NV2080_CTRL_CMD_INTERNAL_PERF_BOOST_CLEAR_3X          = 0x20800AA1U;
static constexpr uint32_t NV2080_CTRL_CMD_INTERNAL_INIT_USER_SHARED_DATA        = 0x20800AFEU;
static constexpr uint32_t NV2080_CTRL_CMD_INTERNAL_USER_SHARED_DATA_SET_DATA_POLL = 0x20800AFFU;
static constexpr uint32_t NV2080_CTRL_CMD_BUS_SET_PCIE_SPEED                    = 0x20801805U;
static constexpr uint32_t NV2080_CTRL_CMD_PERF_BOOST                            = 0x2080200AU;
static constexpr uint32_t NV2080_CTRL_CMD_PERF_SET_POWERSTATE                   = 0x2080205BU;
static constexpr uint32_t NV2080_CTRL_CMD_PERF_GET_CURRENT_PSTATE               = 0x20802068U;

/* Power-source, P-state, and perf-boost control parameters. */
static constexpr uint32_t NV2080_CTRL_PERF_POWER_SOURCE_AC               = 0x00000000U;
static constexpr uint32_t NV2080_CTRL_PERF_PSTATES_P0                    = 0x00000001U;
static constexpr uint32_t NV2080_CTRL_PERF_BOOST_FLAGS_CMD_CLEAR         = 0x00000000U;
static constexpr uint32_t NV2080_CTRL_PERF_BOOST_FLAGS_CMD_BOOST_TO_MAX  = 0x00000002U;
/*
 * OpenRM's BOOST_SET_3X validator enforces a strict `< NV2080_CTRL_PERF_BOOST_DURATION_MAX`
 * check (3600 s), rejecting 3600 with NV_ERR_INVALID_ARGUMENT; 3599 s is the largest
 * accepted finite duration before falling back to INFINITE.
 */
static constexpr uint32_t NV2080_CTRL_PERF_BOOST_DURATION_MAX            = 3600U;
static constexpr uint32_t NV2080_CTRL_PERF_BOOST_DURATION_VALID_MAX      =
    NV2080_CTRL_PERF_BOOST_DURATION_MAX - 1U;
static constexpr uint32_t NV2080_CTRL_PERF_BOOST_DURATION_INFINITE       = 0xFFFFFFFFU;

/* GspFwWprMeta signature and structure version checked by SEC2 booter_load. */
static constexpr uint64_t GSP_FW_WPR_META_MAGIC    = 0xDC3AAE21371A60B3ULL;
static constexpr uint64_t GSP_FW_WPR_META_REVISION = 1ULL;

/* BAR0 registers outside nv_priv.h used during GSP boot, telemetry, and clock checks. */
static constexpr uint32_t NV_PTRIM_SYS_GPCPLL_COEFF                 = 0x00137004U;
static constexpr uint32_t NV_PGC6_BSI_SECURE_SCRATCH_14             = 0x001180F8U;
static constexpr uint32_t NV_PGC6_BSI_SCRATCH14_STAGE3_HANDOFF      = 0x04000000U; /* bit 26 */
static constexpr uint32_t NV_PDISP_VGA_WORKSPACE_BASE               = 0x00625F04U;
static constexpr uint32_t NV_PDISP_VGA_WORKSPACE_STATUS_VALID       = 0x00000008U;
static constexpr uint32_t NV_PDISP_VGA_WORKSPACE_ADDR_MASK          = 0xFFFFFF00U;
static constexpr uint32_t NV_PDISP_VGA_WORKSPACE_ADDR_SHIFT         = 8U;
static constexpr uint32_t NV_VFN_BAR2_BLOCK                         = 0x00B80F48U;

/* FPF anti-rollback fuse bases (stride 4 B per ucode_id - 1) and Falcon engine IDs. */
static constexpr uint32_t NV_FLCN_ENGINE_ID_PMU                     = 0x00000001U;
static constexpr uint32_t NV_FLCN_ENGINE_ID_SEC2                    = 0x00000004U;
static constexpr uint32_t NV_FLCN_ENGINE_ID_GSP                     = 0x00000400U;
static constexpr uint32_t NV_FUSE_OPT_FPF_SEC2_UCODE1_VER           = 0x00824100U;
static constexpr uint32_t NV_FUSE_OPT_FPF_PMU_UCODE1_VER            = 0x00824140U;
static constexpr uint32_t NV_FUSE_OPT_FPF_GSP_UCODE1_VER            = 0x008241C0U;
static constexpr uint32_t NV_FUSE_UCODE_VER_STRIDE                  = 4U;

/* Falcon / RISC-V / FBIF register offsets relative to NV_FLCN_{GSP,SEC2}_BASE. */
static constexpr uint32_t NV_PFALCON_FALCON_IRQSCLR                 = 0x0004U;
static constexpr uint32_t NV_PFALCON_FALCON_IRQSCLR_SWGEN0          = 0x00000040U;
static constexpr uint32_t NV_PFALCON_FALCON_MAILBOX0                = 0x0040U;
static constexpr uint32_t NV_PFALCON_FALCON_MAILBOX1                = 0x0044U;
static constexpr uint32_t NV_PFALCON_FALCON_OS                      = 0x0080U;
static constexpr uint32_t NV_PFALCON_FALCON_HWCFG2                  = 0x00F4U;
static constexpr uint32_t NV_PFALCON_HWCFG2_RISCV_BR_LOCKDOWN       = 1U << 13;
static constexpr uint32_t NV_PFALCON_FALCON_CPUCTL                  = 0x0100U;
static constexpr uint32_t NV_PFALCON_FALCON_CPUCTL_STARTCPU         = 0x00000002U;
static constexpr uint32_t NV_PFALCON_FALCON_CPUCTL_ALIAS_EN         = 0x00000040U;
static constexpr uint32_t NV_PFALCON_FALCON_DMACTL                  = 0x010CU;
static constexpr uint32_t NV_PFALCON_FALCON_CPUCTL_ALIAS            = 0x0130U;
static constexpr uint32_t NV_PFALCON_FBIF_TRANSCFG0                 = 0x0600U;
static constexpr uint32_t NV_PFALCON_FBIF_TRANSCFG_PHYS_MASK        = 0x00010007U;
/* TARGET=COHERENT_SYSMEM (1) | MEM_TYPE=PHYSICAL (4) */
static constexpr uint32_t NV_PFALCON_FBIF_TRANSCFG_COH_SYSMEM_PHYS  = 0x00000005U;
static constexpr uint32_t NV_PFALCON_FBIF_CTL                       = 0x0624U;
static constexpr uint32_t NV_PFALCON_FBIF_CTL_ALLOW_PHYS_NO_CTX     = 0x00000080U;
static constexpr uint32_t NV_FLCN_ADDR2_OFFSET                      = 0x1000U;
/* NV_PRISCV_RISCV_BCR_CTRL (addr2 + 0x668): VALID (0) | CORE_SELECT_RISCV (4) | BRFETCH (8). */
static constexpr uint32_t NV_PRISCV_RISCV_BCR_CTRL                  = 0x1668U;
static constexpr uint32_t NV_PRISCV_BCR_CTRL_CORE_SELECT_RISCV      = 0x00000111U;

/* Firmware I/O, ELF parsing, radix3 page tree, and HS metadata indices. */
static constexpr uint64_t NV_FW_MAX_FILE_SIZE       = 32ULL << NV_MIB_SHIFT; /* 32 MiB */
static constexpr uint32_t NV_FW_READ_CHUNK_SIZE     = 65536U;                /* 64 KiB */
static constexpr uint64_t NV_ELF_SHSTRTAB_MAX_SIZE  = 65536ULL;
static constexpr uint32_t NV_ELF_NIDENT             = 16U;
static constexpr uint32_t NV_ELF_EI_MAG0            = 0U;
static constexpr uint32_t NV_ELF_EI_MAG1            = 1U;
static constexpr uint32_t NV_ELF_EI_MAG2            = 2U;
static constexpr uint32_t NV_ELF_EI_MAG3            = 3U;
static constexpr uint32_t NV_ELF_EI_CLASS           = 4U;
static constexpr uint8_t  NV_ELF_MAG0               = 0x7FU;
static constexpr uint8_t  NV_ELF_MAG1               = 'E';
static constexpr uint8_t  NV_ELF_MAG2               = 'L';
static constexpr uint8_t  NV_ELF_MAG3               = 'F';
static constexpr uint8_t  NV_ELF_CLASS_32           = 1U;
static constexpr uint8_t  NV_ELF_CLASS_64           = 2U;
static constexpr uint32_t NV_ELF_SHT_PROGBITS       = 1U;
static constexpr uint32_t NV_ELF_SHT_STRTAB         = 3U;
static constexpr uint32_t NV_CRC32_POLY_REV         = 0xEDB88320U;
static constexpr uint32_t NV_CRC32_INIT             = 0xFFFFFFFFU;
static constexpr uint32_t NV_GSP_FMC_MAX_PKEY_BYTES = 384U;
static constexpr uint32_t NV_GSP_FMC_MAX_SIG_BYTES  = 384U;

static constexpr uint32_t RADIX3_PTES_PER_PAGE      = NV_PAGE_SIZE / NV_PTE_SIZE; /* 512 */
static constexpr uint32_t RADIX3_MAX_LEAF_PAGES     =
    RADIX3_PTES_PER_PAGE * RADIX3_PTES_PER_PAGE; /* 262,144 pages = 1 GiB max ELF */

static constexpr uint32_t NVFW_HS_META_FUSE_VER_IDX  = 0U;
static constexpr uint32_t NVFW_HS_META_ENGINE_ID_IDX = 1U;
static constexpr uint32_t NVFW_HS_META_UCODE_ID_IDX  = 2U;

/* GSP-RM ABI sizes, offsets, and table limits. */
static constexpr uint32_t GSP_WPR_META_ABI_SIZE               = 256U;
static constexpr uint32_t GSP_ARGS_R535_ABI_SIZE              = 80U;
static constexpr uint32_t GSP_SYSINFO_R535_ABI_SIZE           = 664U;
static constexpr uint32_t GSP_SYSINFO_R535_PASSTHRU_OFF       = 608U;
static constexpr uint32_t GSP_STATIC_INFO_R535_ABI_SIZE       = 2168U;
static constexpr uint32_t GSP_STATIC_INFO_R535_NAME_OFF       = 1820U;
static constexpr uint32_t GSP_STATIC_INFO_R535_BAR1_PDE_OFF   = 2088U;
static constexpr uint32_t GSP_STATIC_INFO_R535_BAR2_PDE_OFF   = 2096U;
static constexpr uint32_t GSP_STATIC_INFO_R535_CLIENT_OFF     = 2152U;
static constexpr uint32_t GSP_SYSINFO_R570_ABI_SIZE           = 928U;
static constexpr uint32_t GSP_STATIC_INFO_R570_ABI_SIZE       = 1656U;
static constexpr uint32_t GSP_STATIC_INFO_R570_BAR1_PDE_OFF   = 1536U;
static constexpr uint32_t GSP_STATIC_INFO_R570_BAR2_PDE_OFF   = 1544U;
static constexpr uint32_t GSP_STATIC_INFO_R570_CLIENT_OFF     = 1600U;
static constexpr uint32_t GSP_MAX_GPCS                        = 32U;
static constexpr uint32_t NV_INTR_KERNEL_TABLE_MAX            = 128U;
static constexpr uint32_t NV_INTR_SUBTREE_MAP_MAX             = 7U;
static constexpr uint32_t NV_INTR_VECTOR_INVALID              = 0xFFFFFFFFU;
static constexpr uint16_t MC_ENGINE_IDX_GSP                   = 50U;

/* GspSystemInfo, PCIe link capability/status, and SET_REGISTRY constants. */
static constexpr uint32_t NV_PCI_BDF_BUS_SHIFT                = 8U;
static constexpr uint32_t NV_PCI_BDF_SLOT_SHIFT               = 3U;
static constexpr uint32_t NV_PCI_DEVID_SHIFT                  = 16U;
static constexpr uint8_t  NV_PCI_CFG_SUBSYS_ID_OFF            = 0x2CU;
static constexpr uint64_t NV_HOST_MAX_USER_VA                 = 0x00007FFFFFFFFFFFULL;
static constexpr uint32_t NV_PCI_CFG_MIRROR_BASE              = 0x088000U;
static constexpr uint32_t NV_PCI_CFG_MIRROR_SIZE              = 0x001000U;
/* Chipset PDB properties (OpenRM chipset.c:clSyncWithGsp). */
static constexpr uint64_t NV_CL_PDB_PCIE_CONFIG_ACCESSIBLE    = 1ULL << 0;
static constexpr uint64_t NV_CL_PDB_ASPM_L0S_DISABLED         = 1ULL << 8;
static constexpr uint64_t NV_CL_PDB_ASPM_L1_DISABLED          = 1ULL << 9;
static constexpr uint64_t NV_CL_PDB_CHIPSET_IO_COHERENT       = 1ULL << 32;

/* PCIe Express Link Capabilities (MLS) and Link Status (CLS / NLW) masks. */
static constexpr uint32_t PCI_EXP_LNKCAP_MLS_MASK             = 0x000FU;
static constexpr uint16_t PCI_EXP_LNKSTA_CLS_MASK             = 0x000FU;
static constexpr uint32_t PCI_EXP_LNKSTA_NLW_SHIFT            = 4U;
static constexpr uint16_t PCI_EXP_LNKSTA_NLW_MASK             = 0x003FU;
static constexpr uint32_t PCIE_SPEED_GEN1                     = 1U;
static constexpr uint32_t PCIE_SPEED_GEN4                     = 4U;
static constexpr uint32_t PCIE_SPEED_GEN5                     = 5U;

/* SET_REGISTRY DWORD entry encoding and RMPcieLinkSpeed bitflags. */
static constexpr uint8_t  NV_REG_ENTRY_TYPE_DWORD             = 1U;
static constexpr uint32_t NV_REG_DWORD_SIZE                   = 4U;
static constexpr uint32_t NV_REG_PCIE_SPEED_ALLOW_GEN2        = 0x00000001U;
static constexpr uint32_t NV_REG_PCIE_SPEED_ALLOW_GEN3        = 0x00000004U;
static constexpr uint32_t NV_REG_PCIE_SPEED_ALLOW_GEN4        = 0x00000010U;
static constexpr uint32_t NV_REG_PCIE_SPEED_ALLOW_GEN5        = 0x00000040U;
static constexpr uint32_t NV_REG_PCIE_SPEED_LOCK_AT_LOAD      = 0x80000000U;
static constexpr uint32_t NV_REG_PCIE_LINK_SPEED_GEN4_LOCK    =
    NV_REG_PCIE_SPEED_LOCK_AT_LOAD | NV_REG_PCIE_SPEED_ALLOW_GEN4 |
    NV_REG_PCIE_SPEED_ALLOW_GEN3 | NV_REG_PCIE_SPEED_ALLOW_GEN2;
static constexpr uint32_t NV_REG_PCIE_LINK_SPEED_GEN5_LOCK    =
    NV_REG_PCIE_LINK_SPEED_GEN4_LOCK | NV_REG_PCIE_SPEED_ALLOW_GEN5;
static constexpr uint32_t NV_RUSD_POLL_INTERVAL_MS            = 100U;

/* LibOS init arguments, RPC queue sizing, and top-of-VRAM WPR2 layout parameters. */
static constexpr int      LIBOS_ID8_MAX_CHARS                 = 8;
static constexpr uint8_t  LIBOS_MEM_REGION_CONTIGUOUS         = 1U;
static constexpr uint8_t  LIBOS_MEM_REGION_LOC_SYSMEM         = 1U;
static constexpr uint32_t LIBOS_LOG_PTE_ARRAY_OFF             = 8U; /* after 64-bit put head */
static constexpr uint32_t GSP_RPC_QUEUE_SIZE                  = 0x40000U; /* 256 KiB per ring */
static constexpr uint32_t GSP_LIBOS_LOG_BUF_SIZE              = 0x10000U; /* 64 KiB per log */

static constexpr uint64_t NV_VGA_WORKSPACE_DEFAULT_SIZE       = 0x100000ULL; /* 1 MiB */
static constexpr uint64_t NV_VGA_WORKSPACE_FALLBACK_SIZE      = 0x020000ULL; /* 128 KiB */
static constexpr uint64_t NV_GSP_FRTS_SIZE                    = 0x100000ULL; /* 1 MiB */
static constexpr uint64_t NV_GSP_NON_WPR_HEAP_SIZE            = 0x100000ULL; /* 1 MiB (Ada) */
static constexpr uint64_t NV_GSP_NON_WPR_HEAP_SIZE_GH100      = 0x200000ULL; /* 2 MiB (GH100/GB10x) */
static constexpr uint64_t NV_GSP_NON_WPR_HEAP_SIZE_GB20X      = 0x220000ULL; /* 2.125 MiB (GB20x) */
/* r570_wpr_libos3_gb20x: ALIGN(0x800000 + 0x1000000 + 0x1000, 0x20000) = 0x1820000 */
static constexpr uint32_t NV_GSP_PMU_RSVD_SIZE_BLACKWELL      = 0x1820000U;
static constexpr uint32_t NV_GSP_FSP_RSVD_ALIGN               = 0x200000U; /* 2 MiB */
static constexpr uint32_t NV_GSP_FSP_RSVD_ALIGN_MASK          = NV_GSP_FSP_RSVD_ALIGN - 1U;
static constexpr uint64_t NV_GSP_HEAP_OS_CARVEOUT_R570        = 22ULL << NV_MIB_SHIFT;
static constexpr uint64_t NV_GSP_HEAP_OS_CARVEOUT_R535        = 20ULL << NV_MIB_SHIFT;
static constexpr uint64_t NV_GSP_HEAP_BASE_OVERHEAD           = 8ULL << NV_MIB_SHIFT;
static constexpr uint64_t NV_GSP_HEAP_BASE_OVERHEAD_GH100     = 14ULL << NV_MIB_SHIFT;
static constexpr uint64_t NV_GSP_HEAP_MIN_R570                = 170ULL << NV_MIB_SHIFT;
static constexpr uint64_t NV_GSP_HEAP_MIN_R535                = 84ULL << NV_MIB_SHIFT;
static constexpr uint64_t NV_GSP_HEAP_PER_GB_VRAM             = 96ULL << NV_KIB_SHIFT;
static constexpr uint64_t NV_GSP_HEAP_CLIENT_ALLOC_UNIT       = 48ULL << NV_KIB_SHIFT;
static constexpr uint64_t NV_GSP_HEAP_CLIENT_ALLOC_COUNT      = 2048ULL;

/* Polling limits, timeouts, and diagnostic dump constants. */
static constexpr uint32_t NV_SEC2_BOOTER_TIMEOUT_MS           = 5000U;
static constexpr int      NV_GSP_HANDOFF_POLL_TRIES           = 200000; /* 200k * 10 us = 2 s */
static constexpr uint64_t NV_GSP_HANDOFF_POLL_DELAY_US        = 10ULL;
static constexpr uint32_t NV_GSP_FMC_LOCKDOWN_TIMEOUT_MS      = 4000U;
static constexpr uint64_t NV_GSP_FMC_POLL_STEP_MS             = 1ULL;
static constexpr uint32_t NV_GSP_PRI_LOCKDOWN_MASK            = 0xFFFFFF00U;
static constexpr uint32_t NV_GSP_PRI_LOCKDOWN_VAL             = 0xBADF4100U;
static constexpr uint32_t GSP_INIT_DONE_TIMEOUT_MS            = 15000U;
static constexpr uint64_t NV_BOOST_REARM_MIN_INTERVAL_US      = 15000000ULL; /* 15 s */
static constexpr char     NV_CLK_TAG_3D_PREFIX                = '3';

/* Diagnostic dump offsets into g_shm_buf when GSP_INIT_DONE times out. */
static constexpr uint32_t GSP_SHM_CMDQ_TX_HDR_OFF             = 0x01000U;
static constexpr uint32_t GSP_SHM_CMDQ_MSG0_OFF               = 0x02000U;
static constexpr uint32_t GSP_SHM_MSGQ_MSG0_OFF               = 0x42000U;
static constexpr uint32_t GSP_SHM_DIAG_MIN_SIZE               = 0x43000U;
static constexpr uint32_t GSP_MSG_HDR_BYTES                   = 48U;
static constexpr uint32_t GSP_MSG_RPC_LEN_DWORD_IDX           = 14U; /* (48 + 8) / 4 */
static constexpr uint32_t GSP_MSG_DIAG_MAX_QWORDS             = 512U;
static constexpr uint32_t GSP_DUMP_LOGINIT_MAX_QWORDS         = 400U;
static constexpr uint32_t GSP_DUMP_LOG_TAIL_QWORDS            = 128U;
static constexpr uint32_t GSP_LOG_BUF_MIN_BYTES               = 2U * NV_QWORD_BYTES;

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

/*
 * 256-byte WPR2 metadata handoff structure shared between the host driver,
 * SEC2 HS booter_load, and GSP-RM (OpenRM GspFwWprMeta, revision 1).
 */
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
_Static_assert(sizeof(struct gsp_wpr_meta) == GSP_WPR_META_ABI_SIZE,
               "GspFwWprMeta must be 256 bytes");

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
_Static_assert(sizeof(struct gsp_args_r535) == GSP_ARGS_R535_ABI_SIZE,
               "GSP_ARGUMENTS_CACHED r535 must be 80 bytes");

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

struct nv_acpi_method_data_r535 {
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
  } mux;
  struct {
    uint32_t status;
    uint32_t optimusCaps;
  } caps;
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
  struct nv_acpi_method_data_r535 acpiMethodData;
  uint32_t hypervisorType;
  uint8_t  bIsPassthru;
  uint64_t sysTimerOffsetNs;
  struct nv_vf_info gspVFInfo;
};
_Static_assert(sizeof(struct gsp_system_info_r535) == GSP_SYSINFO_R535_ABI_SIZE,
               "GspSystemInfo r535 must be 664 bytes");
_Static_assert(__builtin_offsetof(struct gsp_system_info_r535, bIsPassthru) ==
                   GSP_SYSINFO_R535_PASSTHRU_OFF,
               "GspSystemInfo r535 bIsPassthru offset must be 608");

/*
 * OpenRM 570.144 GspSystemInfo RPC payload (exact 928-byte wire ABI).
 * Compared to r535, r570 adds PCI IDs, pcieConfigRegLinkCap, clPdbProperties
 * flags, feature booleans, and hostPageSize — pcieConfigRegLinkCap and
 * clPdbProperties are critical for PCIe Gen4 negotiation and coherent sysmem.
 */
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
_Static_assert(sizeof(struct gsp_system_info_r570) == GSP_SYSINFO_R570_ABI_SIZE,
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
  struct fb_region_info_entry fbRegion[NV_FB_REGION_MAX] __attribute__((aligned(8)));
};

struct gsp_static_info_r535 {
  uint8_t  grCapsBits[23];
  struct { uint32_t index, flags, length; uint8_t data[256]; } gidInfo;
  struct { uint32_t gpcMask; } gpcInfo;
  struct { uint32_t gpcId, tpcMask; } tpcInfo[GSP_MAX_GPCS];
  struct { uint32_t gpcId, zcullMask; } zcullInfo[GSP_MAX_GPCS];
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
  uint32_t engineCaps[2];
  uint32_t SM_info[9];
  uint8_t  poisonFuseEnabled;
  uint64_t fb_length;
  uint32_t fbio_mask;
  uint32_t fb_bus_width;
  uint32_t fb_ram_type;
  uint32_t fbp_mask;
  uint32_t l2_cache_size;
  uint32_t gfxpBufferSize[5];
  uint32_t gfxpBufferAlignment[5];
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
_Static_assert(sizeof(struct gsp_static_info_r535) == GSP_STATIC_INFO_R535_ABI_SIZE,
               "GspStaticConfigInfo r535 must be 2168 bytes");
_Static_assert(__builtin_offsetof(struct gsp_static_info_r535, gpuNameString) ==
                   GSP_STATIC_INFO_R535_NAME_OFF,
               "r535 gpuNameString offset must be 1820");
_Static_assert(__builtin_offsetof(struct gsp_static_info_r535, bar1PdeBase) ==
                   GSP_STATIC_INFO_R535_BAR1_PDE_OFF,
               "r535 bar1PdeBase offset must be 2088");
_Static_assert(__builtin_offsetof(struct gsp_static_info_r535, bar2PdeBase) ==
                   GSP_STATIC_INFO_R535_BAR2_PDE_OFF,
               "r535 bar2PdeBase offset must be 2096");
_Static_assert(__builtin_offsetof(struct gsp_static_info_r535, hInternalClient) ==
                   GSP_STATIC_INFO_R535_CLIENT_OFF,
               "r535 hInternalClient offset must be 2152");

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
_Static_assert(sizeof(struct gsp_static_info_r570) == GSP_STATIC_INFO_R570_ABI_SIZE,
               "GspStaticConfigInfo r570 must be 1656 bytes");
_Static_assert(__builtin_offsetof(struct gsp_static_info_r570, bar1PdeBase) ==
                   GSP_STATIC_INFO_R570_BAR1_PDE_OFF,
               "bar1PdeBase offset must be 1536");
_Static_assert(__builtin_offsetof(struct gsp_static_info_r570, bar2PdeBase) ==
                   GSP_STATIC_INFO_R570_BAR2_PDE_OFF,
               "bar2PdeBase offset must be 1544");
_Static_assert(__builtin_offsetof(struct gsp_static_info_r570, hInternalClient) ==
                   GSP_STATIC_INFO_R570_CLIENT_OFF,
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
  struct intr_kernel_table_entry table[NV_INTR_KERNEL_TABLE_MAX];
  struct { uint8_t s, e; } subtreeMap[NV_INTR_SUBTREE_MAP_MAX];
};

/*
 * Hopper/Blackwell GSP-FMC boot parameter handoff structure passed via
 * NVDM_PAYLOAD_COT.gspBootArgsSysmemOffset (exact 80-byte OpenRM 570.144 ABI).
 */
static constexpr uint32_t GSP_DMA_TARGET_COHERENT_SYSTEM    = 1U;
static constexpr uint32_t GSP_DMA_TARGET_NONCOHERENT_SYSTEM = 2U;
static constexpr uint32_t GSP_FMC_BOOT_PARAMS_ABI_SIZE      = 80U;
static constexpr uint32_t GSP_FMC_BOOT_RM_PARAMS_OFF        = 8U;
static constexpr uint32_t GSP_FMC_RM_PARAMS_OFF             = 40U;

struct gsp_fmc_boot_params {
  struct {
    uint32_t regkeys;
  } initParams;
  struct {
    uint32_t target;
    uint32_t gspRmDescSize;
    uint64_t gspRmDescOffset;
    uint64_t wprCarveoutOffset;
    uint32_t wprCarveoutSize;
    uint8_t  bIsGspRmBoot;
  } bootGspRmParams;
  struct {
    uint32_t target;
    uint64_t bootArgsOffset;
  } gspRmParams;
  struct {
    uint32_t target;
    uint64_t payloadBufferOffset;
    uint32_t payloadBufferSize;
  } gspSpdmParams;
};
_Static_assert(sizeof(struct gsp_fmc_boot_params) == GSP_FMC_BOOT_PARAMS_ABI_SIZE,
               "GSP_FMC_BOOT_PARAMS must be 80 bytes");
_Static_assert(__builtin_offsetof(struct gsp_fmc_boot_params, bootGspRmParams) ==
                   GSP_FMC_BOOT_RM_PARAMS_OFF,
               "GSP_FMC_BOOT_PARAMS.bootGspRmParams offset must be 8");
_Static_assert(__builtin_offsetof(struct gsp_fmc_boot_params, gspRmParams) ==
                   GSP_FMC_RM_PARAMS_OFF,
               "GSP_FMC_BOOT_PARAMS.gspRmParams offset must be 40");

struct elf32_ehdr_nv {
  uint8_t  e_ident[NV_ELF_NIDENT];
  uint16_t e_type;
  uint16_t e_machine;
  uint32_t e_version;
  uint32_t e_entry;
  uint32_t e_phoff;
  uint32_t e_shoff;
  uint32_t e_flags;
  uint16_t e_ehsize;
  uint16_t e_phentsize;
  uint16_t e_phnum;
  uint16_t e_shentsize;
  uint16_t e_shnum;
  uint16_t e_shstrndx;
};

struct elf32_shdr_nv {
  uint32_t sh_name;
  uint32_t sh_type;
  uint32_t sh_flags;
  uint32_t sh_addr;
  uint32_t sh_offset;
  uint32_t sh_size;
  uint32_t sh_link;
  uint32_t sh_info;
  uint32_t sh_addralign;
  uint32_t sh_entsize;
};

struct elf64_ehdr_nv {
  uint8_t  e_ident[NV_ELF_NIDENT];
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
static struct nv_dma_buf g_fmc_fw_buf;
static struct nv_dma_buf g_fmc_args_buf;
static uint64_t *g_fw_page_phys;
static uint32_t g_fw_page_cnt;
static uint32_t g_fw_page_tbl_pages;
static int g_gsp_unloaded;

/* OpenRM rpc_unloading_guest_driver_v1F_07 wire payload (8 bytes). */
struct rpc_unloading_guest_driver {
  uint8_t  bInPMTransition;
  uint8_t  bGc6Entering;
  uint8_t  pad[2];
  uint32_t newLevel;
};
_Static_assert(sizeof(struct rpc_unloading_guest_driver) == NV_RPC_UNLOAD_STRUCT_SIZE,
               "rpc_unloading_guest_driver must be 8 bytes");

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
  for (int i = 0; i < LIBOS_ID8_MAX_CHARS && name[i]; i++)
    id = (id << NV_BITS_PER_BYTE) | (uint8_t)name[i];
  return id;
}

static void create_pte_array(uint64_t *ptes, uint64_t phys, uint32_t size) {
  uint32_t n = (size + NV_PAGE_MASK) / NV_PAGE_SIZE;
  for (uint32_t i = 0; i < n; i++)
    ptes[i] = phys + ((uint64_t)i << NV_PAGE_SHIFT);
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

static const char *nv_fw_chip_dir(void) {
  if (g_nv_hw.arch == NV_ARCH_BLACKWELL)
    return "gb202";
  if (g_nv_hw.arch == NV_ARCH_BLACKWELL_GB100)
    return "gb100";
  if (g_nv_hw.arch == NV_ARCH_HOPPER)
    return "gh100";
  return "ad102";
}

static const char *nv_fw_sig_section(void) {
  if (g_nv_hw.arch == NV_ARCH_BLACKWELL)
    return ".fwsignature_gb20x";
  if (g_nv_hw.arch == NV_ARCH_BLACKWELL_GB100)
    return ".fwsignature_gb10x";
  if (g_nv_hw.arch == NV_ARCH_HOPPER)
    return ".fwsignature_gh100";
  return ".fwsignature_ad10x";
}

static uint32_t nv_crc32_le(const uint8_t *data, uint32_t len) {
  uint32_t crc = NV_CRC32_INIT;
  for (uint32_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (uint32_t b = 0; b < NV_BITS_PER_BYTE; b++)
      crc = (crc >> 1) ^ ((crc & 1U) ? NV_CRC32_POLY_REV : 0U);
  }
  return crc ^ NV_CRC32_INIT;
}

static uint32_t path_append(char *dst, uint32_t pos, uint32_t cap, const char *s) {
  while (*s && pos + 1U < cap)
    dst[pos++] = *s++;
  return pos;
}

static constexpr uint32_t NV_FW_S_IFMT  = 0170000U;
static constexpr uint32_t NV_FW_S_IFREG = 0100000U;

static int64_t fw_file_size(struct file *f) {
  struct vfs_mount *m = f ? f->vfs_mnt : 0;
  if (!m || !m->ops || !m->ops->fstat)
    return NV_ERR_NODEV;
  struct k_stat st;
  memset(&st, 0, sizeof(st));
  int rc = m->ops->fstat(m, f, &st);
  if (rc < 0)
    return rc;
  if ((st.st_mode & NV_FW_S_IFMT) != NV_FW_S_IFREG || st.st_size <= 0)
    return NV_ERR_INVAL;
  return (int64_t)st.st_size;
}

static int fw_file_pread(struct file *f, void *buf, int size, int64_t off) {
  struct vfs_mount *m = f ? f->vfs_mnt : 0;
  if (!m || !m->ops || !m->ops->pread)
    return NV_ERR_NODEV;
  return m->ops->pread(m, f, buf, size, off);
}

static void fw_file_close(struct file *f) {
  struct vfs_mount *m = f ? f->vfs_mnt : 0;
  if (m && m->ops && m->ops->close)
    (void)m->ops->close(m, f);
}

/*
 * Open an NVIDIA GSP firmware blob via unified VFS so both dual-disk /EXT
 * setups and single-disk ext4 root installs work transparently (including
 * Debian 13 usrmerge /lib -> usr/lib and relative ../../ga102/gsp symlinks).
 */
static int open_fw_file(const char *stem, const char *ver, struct file *f_out,
                        uint64_t *size_out) {
  const char *chip = nv_fw_chip_dir();
  static constexpr int PREFIX_COUNT = 5;
  char path[VFS_PATH_MAX];
  for (int p = 0; p < PREFIX_COUNT; p++) {
    memset(f_out, 0, sizeof(*f_out));
    uint32_t n = 0;
    if (p == 0) {
      n = path_append(path, n, sizeof(path), "/EXT/fw/nvidia/");
      n = path_append(path, n, sizeof(path), chip);
      n = path_append(path, n, sizeof(path), "/gsp/");
    } else if (p == 1) {
      n = path_append(path, n, sizeof(path), "/EXT/fw/");
      n = path_append(path, n, sizeof(path), chip);
      n = path_append(path, n, sizeof(path), "/gsp/");
    } else if (p == 2) {
      n = path_append(path, n, sizeof(path), "/EXT/fw/");
    } else if (p == 3) {
      n = path_append(path, n, sizeof(path), "/usr/lib/firmware/nvidia/");
      n = path_append(path, n, sizeof(path), chip);
      n = path_append(path, n, sizeof(path), "/gsp/");
    } else {
      n = path_append(path, n, sizeof(path), "/lib/firmware/nvidia/");
      n = path_append(path, n, sizeof(path), chip);
      n = path_append(path, n, sizeof(path), "/gsp/");
    }
    n = path_append(path, n, sizeof(path), stem);
    if (ver && *ver) {
      n = path_append(path, n, sizeof(path), "-");
      n = path_append(path, n, sizeof(path), ver);
    }
    n = path_append(path, n, sizeof(path), ".bin");
    path[n] = '\0';

    if (vfs_open(path, 0, 0, f_out) == 0) {
      struct vfs_mount *m = f_out->vfs_mnt;
      if (m && m->ops && m->ops->pread) {
        int64_t sz = fw_file_size(f_out);
        if (sz > 0) {
          *size_out = (uint64_t)sz;
          return 0;
        }
      }
      fw_file_close(f_out);
    }
  }
  return NV_ERR_NOENT;
}

static int load_fw_dma_file(const char *stem, const char *ver,
                            struct nv_dma_buf *out) {
  struct file f;
  uint64_t sz = 0;
  int rc = open_fw_file(stem, ver, &f, &sz);
  if (rc < 0)
    return rc;
  if (sz == 0 || sz > NV_FW_MAX_FILE_SIZE) {
    fw_file_close(&f);
    return NV_ERR_INVAL;
  }
  rc = nv_dma_alloc(out, (uint32_t)sz);
  if (rc < 0) {
    fw_file_close(&f);
    return rc;
  }
  uint64_t off = 0;
  while (off < sz) {
    uint32_t want = (sz - off > (uint64_t)NV_FW_READ_CHUNK_SIZE)
                        ? NV_FW_READ_CHUNK_SIZE
                        : (uint32_t)(sz - off);
    int r = fw_file_pread(&f, out->virt + off, (int)want, (int64_t)off);
    if (r <= 0) {
      nv_dma_free(out);
      fw_file_close(&f);
      return NV_ERR_IO;
    }
    off += (uint64_t)r;
  }
  fw_file_close(&f);
  return 0;
}

/*
 * Stream the GSP firmware ELF directly from VFS (/EXT or rootfs /usr/lib/firmware)
 * into a 3-level radix3 page tree expected by SEC2 booter_load
 * (GspFwWprMeta.sysmemAddrOfRadix3Elf):
 *   g_rx3_lvl0 (1 page) -> single 64-bit PA pointing to g_rx3_lvl1
 *   g_rx3_lvl1 (1 page) -> up to 512 64-bit PAs pointing to g_rx3_lvl2 pages
 *   g_rx3_lvl2 (N pages) -> 64-bit PAs of scattered 4 KiB frames holding .fwimage
 *
 * Also extracts .fwsignature_ad10x (256 B-aligned for Falcon DMA) and probes for
 * Blackwell signature sections to auto-detect r570 vs r535 when no version is pinned.
 */
static int load_gsp_elf_radix3(const char *ver, uint64_t *fw_size_out) {
  struct file f;
  uint64_t elf_sz = 0;
  int rc = open_fw_file("gsp", ver, &f, &elf_sz);
  if (rc < 0)
    return rc;

  uart_puts("[NV] GSP fw: ");
  uart_puts(f.path);
  uart_puts("\n");

  struct elf64_ehdr_nv ehdr;
  if (fw_file_pread(&f, &ehdr, sizeof(ehdr), 0) != (int)sizeof(ehdr)) {
    fw_file_close(&f);
    return NV_ERR_IO;
  }
  if (ehdr.e_ident[NV_ELF_EI_MAG0] != NV_ELF_MAG0 ||
      ehdr.e_ident[NV_ELF_EI_MAG1] != NV_ELF_MAG1 ||
      ehdr.e_ident[NV_ELF_EI_MAG2] != NV_ELF_MAG2 ||
      ehdr.e_ident[NV_ELF_EI_MAG3] != NV_ELF_MAG3 ||
      ehdr.e_ident[NV_ELF_EI_CLASS] != NV_ELF_CLASS_64 ||
      ehdr.e_shnum == 0 || ehdr.e_shstrndx >= ehdr.e_shnum) {
    fw_file_close(&f);
    return NV_ERR_INVAL;
  }

  uint32_t shtab_sz = (uint32_t)ehdr.e_shnum * (uint32_t)sizeof(struct elf64_shdr_nv);
  struct nv_dma_buf sh_buf;
  if (nv_dma_alloc(&sh_buf, shtab_sz) < 0) {
    fw_file_close(&f);
    return NV_ERR_NOMEM;
  }
  if (fw_file_pread(&f, sh_buf.virt, (int)shtab_sz, (int64_t)ehdr.e_shoff) !=
      (int)shtab_sz) {
    nv_dma_free(&sh_buf);
    fw_file_close(&f);
    return NV_ERR_IO;
  }

  const struct elf64_shdr_nv *shdrs = (const struct elf64_shdr_nv *)sh_buf.virt;
  const struct elf64_shdr_nv *str_sh = &shdrs[ehdr.e_shstrndx];
  if (str_sh->sh_size == 0 || str_sh->sh_size > NV_ELF_SHSTRTAB_MAX_SIZE) {
    nv_dma_free(&sh_buf);
    fw_file_close(&f);
    return NV_ERR_INVAL;
  }

  struct nv_dma_buf str_buf;
  if (nv_dma_alloc(&str_buf, (uint32_t)str_sh->sh_size + 1U) < 0) {
    nv_dma_free(&sh_buf);
    fw_file_close(&f);
    return NV_ERR_NOMEM;
  }
  if (fw_file_pread(&f, str_buf.virt, (int)str_sh->sh_size,
                    (int64_t)str_sh->sh_offset) != (int)str_sh->sh_size) {
    nv_dma_free(&str_buf);
    nv_dma_free(&sh_buf);
    fw_file_close(&f);
    return NV_ERR_IO;
  }

  uint64_t img_off = 0, img_sz = 0, sig_off = 0, sig_sz = 0;
  int has_blackwell_sig = 0;
  const char *want_sig = nv_fw_sig_section();
  for (uint16_t i = 0; i < ehdr.e_shnum; i++) {
    uint32_t noff = shdrs[i].sh_name;
    if (noff >= str_sh->sh_size)
      continue;
    const char *sname = (const char *)(str_buf.virt + noff);
    if (nv_streq(sname, ".fwimage")) {
      img_off = shdrs[i].sh_offset;
      img_sz = shdrs[i].sh_size;
    } else if (nv_streq(sname, want_sig)) {
      sig_off = shdrs[i].sh_offset;
      sig_sz = shdrs[i].sh_size;
    }
    if (nv_streq(sname, ".fwsignature_gb10x") ||
        nv_streq(sname, ".fwsignature_gb20x")) {
      has_blackwell_sig = 1;
    }
  }
  if (!ver || !*ver)
    g_is_r570 = (has_blackwell_sig || nv_arch_is_hopper_plus(g_nv_hw.arch)) ? 1 : 0;
  nv_dma_free(&str_buf);
  nv_dma_free(&sh_buf);

  if (!img_sz || !sig_sz) {
    uart_puts("[NV] FAIL: ELF missing .fwimage or ");
    uart_puts(want_sig);
    uart_puts("\n");
    fw_file_close(&f);
    return NV_ERR_INVAL;
  }

  /* Read .fwsignature_ad10x into a 256 B-aligned DMA buffer. */
  uint32_t sig_alloc = ((uint32_t)sig_sz + NV_DMA_256B_MASK) & ~NV_DMA_256B_MASK;
  if (nv_dma_alloc(&g_sig_buf, sig_alloc) < 0) {
    fw_file_close(&f);
    return NV_ERR_NOMEM;
  }
  if (fw_file_pread(&f, g_sig_buf.virt, (int)sig_sz, (int64_t)sig_off) !=
      (int)sig_sz) {
    fw_file_close(&f);
    return NV_ERR_IO;
  }
  g_sig_buf.size = sig_alloc;

  /* Stream .fwimage page by page into individual 4 KiB frames + radix3 lvl2/1/0. */
  uint32_t npages = (uint32_t)((img_sz + (uint64_t)NV_PAGE_MASK) / (uint64_t)NV_PAGE_SIZE);
  if (npages > RADIX3_MAX_LEAF_PAGES) {
    fw_file_close(&f);
    return NV_ERR_INVAL;
  }

  uint32_t lvl2_sz = (((npages * NV_PTE_SIZE) + NV_PAGE_MASK) & ~NV_PAGE_MASK);
  if (nv_dma_alloc(&g_rx3_lvl0, NV_PAGE_SIZE) < 0 ||
      nv_dma_alloc(&g_rx3_lvl1, NV_PAGE_SIZE) < 0 ||
      nv_dma_alloc(&g_rx3_lvl2, lvl2_sz) < 0) {
    fw_file_close(&f);
    return NV_ERR_NOMEM;
  }

  g_fw_page_tbl_pages = (npages * NV_PTE_SIZE + NV_PAGE_MASK) / NV_PAGE_SIZE;
  uint64_t pa_tbl_phys = frame_alloc_contig((int)g_fw_page_tbl_pages);
  if (!pa_tbl_phys) {
    fw_file_close(&f);
    return NV_ERR_NOMEM;
  }
  g_fw_page_phys = (uint64_t *)phys_to_virt(pa_tbl_phys);
  g_fw_page_cnt = 0;

  *(uint64_t *)g_rx3_lvl0.virt = g_rx3_lvl1.phys;
  uint64_t *lvl1_ptes = (uint64_t *)g_rx3_lvl1.virt;
  uint32_t lvl2_pages = lvl2_sz / NV_PAGE_SIZE;
  for (uint32_t i = 0; i < lvl2_pages; i++)
    lvl1_ptes[i] = g_rx3_lvl2.phys + ((uint64_t)i << NV_PAGE_SHIFT);

  uint64_t *lvl2_ptes = (uint64_t *)g_rx3_lvl2.virt;
  for (uint32_t i = 0; i < npages; i++) {
    uint64_t pa = frame_alloc();
    if (!pa) {
      fw_file_close(&f);
      return NV_ERR_NOMEM;
    }
    g_fw_page_phys[g_fw_page_cnt++] = pa;
    uint8_t *dst = (uint8_t *)phys_to_virt(pa);
    uint64_t foff = img_off + ((uint64_t)i << NV_PAGE_SHIFT);
    uint64_t rem = img_sz - ((uint64_t)i << NV_PAGE_SHIFT);
    uint32_t want = (rem > (uint64_t)NV_PAGE_SIZE) ? NV_PAGE_SIZE : (uint32_t)rem;
    if (want < NV_PAGE_SIZE)
      memset(dst, 0, NV_PAGE_SIZE);
    if (fw_file_pread(&f, dst, (int)want, (int64_t)foff) != (int)want) {
      fw_file_close(&f);
      return NV_ERR_IO;
    }
    lvl2_ptes[i] = pa;
  }

  fw_file_close(&f);
  *fw_size_out = img_sz;
  return 0;
}

struct nv_fmc_auth {
  uint8_t  hash[NV_FSP_COT_HASH_SIZE_BYTES];
  uint32_t hash_len;
  uint8_t  pkey[NV_GSP_FMC_MAX_PKEY_BYTES];
  uint32_t pkey_len;
  uint8_t  sig[NV_GSP_FMC_MAX_SIG_BYTES];
  uint32_t sig_len;
};

/*
 * Parse a Hopper/Blackwell ELF32 GSP-FMC firmware bundle (fmc-<ver>.bin),
 * validate section bounds and any non-zero sh_info CRC32 checksums, verify
 * auth section lengths against the active FSP COT version, and copy the
 * "image" section into contiguous DMA memory (`g_fmc_fw_buf`).
 */
static int load_fmc_elf32(const struct nv_dma_buf *raw, struct nv_fmc_auth *auth) {
  if (!raw || !raw->virt || raw->size < sizeof(struct elf32_ehdr_nv) || !auth)
    return NV_ERR_INVAL;
  memset(auth, 0, sizeof(*auth));

  struct elf32_ehdr_nv ehdr;
  memcpy(&ehdr, raw->virt, sizeof(ehdr));
  if (ehdr.e_ident[NV_ELF_EI_MAG0] != NV_ELF_MAG0 ||
      ehdr.e_ident[NV_ELF_EI_MAG1] != NV_ELF_MAG1 ||
      ehdr.e_ident[NV_ELF_EI_MAG2] != NV_ELF_MAG2 ||
      ehdr.e_ident[NV_ELF_EI_MAG3] != NV_ELF_MAG3 ||
      ehdr.e_ident[NV_ELF_EI_CLASS] != NV_ELF_CLASS_32 ||
      ehdr.e_shentsize != sizeof(struct elf32_shdr_nv) ||
      ehdr.e_shnum < 2U || ehdr.e_shstrndx >= ehdr.e_shnum) {
    uart_puts("[NV] FAIL: invalid FMC ELF32 header\n");
    return NV_ERR_INVAL;
  }

  uint64_t sh_end = (uint64_t)ehdr.e_shoff +
                    (uint64_t)ehdr.e_shnum * (uint64_t)ehdr.e_shentsize;
  if (sh_end > (uint64_t)raw->size) {
    uart_puts("[NV] FAIL: FMC ELF32 section table out of bounds\n");
    return NV_ERR_INVAL;
  }

  struct elf32_shdr_nv str_sh;
  memcpy(&str_sh,
         raw->virt + ehdr.e_shoff + (uint32_t)ehdr.e_shstrndx * ehdr.e_shentsize,
         sizeof(str_sh));
  if (str_sh.sh_type != NV_ELF_SHT_STRTAB ||
      (uint64_t)str_sh.sh_offset + (uint64_t)str_sh.sh_size > (uint64_t)raw->size) {
    uart_puts("[NV] FAIL: FMC ELF32 string table invalid\n");
    return NV_ERR_INVAL;
  }

  const uint8_t *img_ptr = 0;
  uint32_t img_len = 0;
  const uint8_t *hash_ptr = 0;
  const uint8_t *pkey_ptr = 0;
  const uint8_t *sig_ptr = 0;

  for (uint16_t i = 1U; i < ehdr.e_shnum; i++) {
    struct elf32_shdr_nv sh;
    memcpy(&sh, raw->virt + ehdr.e_shoff + (uint32_t)i * ehdr.e_shentsize,
           sizeof(sh));
    if ((uint64_t)sh.sh_offset < sh_end ||
        (uint64_t)sh.sh_offset + (uint64_t)sh.sh_size > (uint64_t)raw->size) {
      uart_puts("[NV] FAIL: FMC ELF32 section bounds invalid\n");
      return NV_ERR_INVAL;
    }
    if (sh.sh_info != 0U) {
      uint32_t crc = nv_crc32_le(raw->virt + sh.sh_offset, sh.sh_size);
      if (crc != sh.sh_info) {
        uart_puts("[NV] FAIL: FMC ELF32 CRC32 mismatch\n");
        return NV_ERR_INVAL;
      }
    }
    if (i == ehdr.e_shstrndx || sh.sh_type != NV_ELF_SHT_PROGBITS)
      continue;
    if (sh.sh_name >= str_sh.sh_size)
      continue;

    const char *sname = (const char *)(raw->virt + str_sh.sh_offset + sh.sh_name);
    if (nv_streq(sname, "image")) {
      img_ptr = raw->virt + sh.sh_offset;
      img_len = sh.sh_size;
    } else if (nv_streq(sname, "hash")) {
      hash_ptr = raw->virt + sh.sh_offset;
      auth->hash_len = sh.sh_size;
    } else if (nv_streq(sname, "publickey")) {
      pkey_ptr = raw->virt + sh.sh_offset;
      auth->pkey_len = sh.sh_size;
    } else if (nv_streq(sname, "signature")) {
      sig_ptr = raw->virt + sh.sh_offset;
      auth->sig_len = sh.sh_size;
    }
  }

  if (!img_ptr || !img_len || !hash_ptr || !pkey_ptr || !sig_ptr) {
    uart_puts("[NV] FAIL: FMC ELF32 missing image/hash/publickey/signature\n");
    return NV_ERR_INVAL;
  }
  if (!nv_fsp_verify_fmc_sizes(auth->hash_len, auth->pkey_len, auth->sig_len) ||
      auth->hash_len > sizeof(auth->hash) ||
      auth->pkey_len > sizeof(auth->pkey) ||
      auth->sig_len > sizeof(auth->sig)) {
    uart_puts("[NV] FAIL: FMC auth section size mismatch\n");
    return NV_ERR_INVAL;
  }

  if (nv_dma_alloc(&g_fmc_fw_buf, img_len) < 0)
    return NV_ERR_NOMEM;
  memcpy(g_fmc_fw_buf.virt, img_ptr, img_len);
  memcpy(auth->hash, hash_ptr, auth->hash_len);
  memcpy(auth->pkey, pkey_ptr, auth->pkey_len);
  memcpy(auth->sig, sig_ptr, auth->sig_len);
  return 0;
}

/*
 * Poll GSP Falcon MAILBOX0 and HWCFG2.RISCV_BR_PRIV_LOCKDOWN after FSP COT
 * launch until GSP-FMC finishes verifying WPR2 and unlocks BAR0 access
 * (mirrors upstream gh100_gsp_lockdown_released).
 */
static int wait_gsp_lockdown_released(uint64_t fmc_args_phys) {
  uint32_t mbox0 = 0;
  int released = 0;
  for (uint32_t t = 0; t <= NV_GSP_FMC_LOCKDOWN_TIMEOUT_MS; t++) {
    mbox0 = nv_rd32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_MAILBOX0);
    if (mbox0 != 0U &&
        (mbox0 & NV_GSP_PRI_LOCKDOWN_MASK) == NV_GSP_PRI_LOCKDOWN_VAL) {
      nv_mdelay(NV_GSP_FMC_POLL_STEP_MS);
      continue;
    }
    if (mbox0 != 0U) {
      uint32_t mbox1 = nv_rd32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_MAILBOX1);
      uint64_t mb = ((uint64_t)mbox1 << NV_HI32_SHIFT) | (uint64_t)mbox0;
      if (mb != fmc_args_phys) {
        released = 1;
        break;
      }
    }
    uint32_t hwcfg2 = nv_rd32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_HWCFG2);
    if ((hwcfg2 & NV_PFALCON_HWCFG2_RISCV_BR_LOCKDOWN) == 0U) {
      released = 1;
      break;
    }
    nv_mdelay(NV_GSP_FMC_POLL_STEP_MS);
  }

  if (!released) {
    uart_puts("[NV] FAIL: GSP-FMC boot timed out mbox0=0x");
    uart_print_hex(mbox0);
    uart_puts(" hwcfg2=0x");
    uart_print_hex(nv_rd32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_HWCFG2));
    uart_puts("\n");
    return NV_ERR_TIMEDOUT;
  }
  if (mbox0 != 0U) {
    uart_puts("[NV] FAIL: GSP-FMC boot failed mbox0=0x");
    uart_print_hex(mbox0);
    uart_puts(" mbox1=0x");
    uart_print_hex(nv_rd32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_MAILBOX1));
    uart_puts("\n");
    return NV_ERR_IO;
  }

  uart_puts("[NV] GSP-FMC lockdown released\n");
  return 0;
}

/*
 * Load and execute an HS-signed booter binary (booter_load / booter_unload) on SEC2.
 *
 * Selects the production signature matching the GPU's FPF rollback fuse
 * (ga100_flcn_fw_signature), patches it into DMEM at patch_loc, configures SEC2
 * FBIF for contextless physical coherent sysmem DMA, uploads secure IMEM and
 * DMEM, and launches HS execution with mbox0_in/mbox1_in (GspFwWprMeta PA).
 */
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

  uint32_t fuse_ver = meta[NVFW_HS_META_FUSE_VER_IDX];
  uint32_t engine_id = meta[NVFW_HS_META_ENGINE_ID_IDX];
  uint32_t ucode_id = meta[NVFW_HS_META_UCODE_ID_IDX];

  struct nv_dma_buf fw_img;
  uint32_t alloc_sz = (hdr->data_size + NV_DMA_256B_MASK) & ~NV_DMA_256B_MASK;
  if (nv_dma_alloc(&fw_img, alloc_sz) < 0)
    return NV_ERR_NOMEM;
  memcpy(fw_img.virt, blob->virt + hdr->data_offset, hdr->data_size);

  /* Select production signature index from hardware FPF fuse version (ga100_flcn_fw_signature). */
  uint32_t reg_fuse = 0;
  if (engine_id & NV_FLCN_ENGINE_ID_PMU)
    reg_fuse = nv_rd32(NV_FUSE_OPT_FPF_PMU_UCODE1_VER +
                       (ucode_id - 1U) * NV_FUSE_UCODE_VER_STRIDE);
  else if (engine_id & NV_FLCN_ENGINE_ID_SEC2)
    reg_fuse = nv_rd32(NV_FUSE_OPT_FPF_SEC2_UCODE1_VER +
                       (ucode_id - 1U) * NV_FUSE_UCODE_VER_STRIDE);
  else if (engine_id & NV_FLCN_ENGINE_ID_GSP)
    reg_fuse = nv_rd32(NV_FUSE_OPT_FPF_GSP_UCODE1_VER +
                       (ucode_id - 1U) * NV_FUSE_UCODE_VER_STRIDE);

  int idx = (int)cnt - 1;
  if (reg_fuse) {
    uint32_t rver = (uint32_t)fls32_gsp(reg_fuse);
    if (fuse_ver < rver) {
      nv_dma_free(&fw_img);
      return NV_ERR_INVAL;
    }
    idx = (int)(fuse_ver - rver);
  }
  if (idx < 0 || (uint32_t)idx >= cnt) {
    nv_dma_free(&fw_img);
    return NV_ERR_INVAL;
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
    /* Allow physical coherent sysmem DMA without a Falcon context block. */
    nv_mask32(NV_FLCN_SEC2_BASE + NV_PFALCON_FBIF_CTL,
              NV_PFALCON_FBIF_CTL_ALLOW_PHYS_NO_CTX,
              NV_PFALCON_FBIF_CTL_ALLOW_PHYS_NO_CTX);
    nv_wr32(NV_FLCN_SEC2_BASE + NV_PFALCON_FALCON_DMACTL, 0);
    nv_mask32(NV_FLCN_SEC2_BASE + NV_PFALCON_FBIF_TRANSCFG0,
              NV_PFALCON_FBIF_TRANSCFG_PHYS_MASK,
              NV_PFALCON_FBIF_TRANSCFG_COH_SYSMEM_PHYS);
    rc = nv_falcon_dma_write(NV_FLCN_SEC2_BASE, fw_img.virt, fw_img.phys,
                             imem_off, NV_FLCN_MEM_IMEM, 0, imem_sz, 1);
  }
  if (rc == 0) {
    rc = nv_falcon_dma_write(NV_FLCN_SEC2_BASE, fw_img.virt, fw_img.phys,
                             dmem_off, NV_FLCN_MEM_DMEM, 0, dmem_sz, 0);
  }
  if (rc == 0) {
    uint32_t m0 = 0, m1 = 0;
    rc = nv_falcon_boot_hs(NV_FLCN_SEC2_BASE, NV_FLCN_ADDR2_OFFSET, dmem_sign,
                           (uint16_t)engine_id, (uint8_t)ucode_id, boot_addr,
                           mbox0_in, mbox1_in, &m0, &m1, NV_SEC2_BOOTER_TIMEOUT_MS);
  }

  nv_dma_free(&fw_img);
  return rc;
}

/*
 * GSP sequencer CORE_RESUME step: reset GSP back to RISC-V mode, hand
 * g_libos_buf.phys to the RISC-V bootrom via GSP FALCON_MAILBOX0/1 (lo/hi 32),
 * kick SEC2 to complete stage-3 handoff (signaled by BSI_SECURE_SCRATCH_14
 * bit 26), verify SEC2 MAILBOX0 == 0, and restore FALCON_OS app version.
 */
int nv_gsp_seq_core_resume(void) {
  int rc = nv_falcon_reset_and_enable(NV_FLCN_GSP_BASE, 0);
  if (rc < 0)
    return rc;
  nv_mask32(NV_FLCN_GSP_BASE + NV_PRISCV_RISCV_BCR_CTRL,
            NV_PRISCV_BCR_CTRL_CORE_SELECT_RISCV,
            NV_PRISCV_BCR_CTRL_CORE_SELECT_RISCV);

  /* Pass 64-bit PA of LIBOS_MEMORY_REGION_INIT_ARGUMENTS in GSP MAILBOX0/1. */
  nv_wr32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_MAILBOX0,
          (uint32_t)(g_libos_buf.phys & NV_LO32_MASK));
  nv_wr32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_MAILBOX1,
          (uint32_t)(g_libos_buf.phys >> NV_HI32_SHIFT));

  /* Start SEC2 via CPUCTL_ALIAS when ALIAS_EN is set, otherwise direct CPUCTL. */
  if (nv_rd32(NV_FLCN_SEC2_BASE + NV_PFALCON_FALCON_CPUCTL) &
      NV_PFALCON_FALCON_CPUCTL_ALIAS_EN)
    nv_wr32(NV_FLCN_SEC2_BASE + NV_PFALCON_FALCON_CPUCTL_ALIAS,
            NV_PFALCON_FALCON_CPUCTL_STARTCPU);
  else
    nv_wr32(NV_FLCN_SEC2_BASE + NV_PFALCON_FALCON_CPUCTL,
            NV_PFALCON_FALCON_CPUCTL_STARTCPU);

  int ready = 0;
  for (int i = 0; i < NV_GSP_HANDOFF_POLL_TRIES; i++) {
    if (nv_rd32(NV_PGC6_BSI_SECURE_SCRATCH_14) & NV_PGC6_BSI_SCRATCH14_STAGE3_HANDOFF) {
      ready = 1;
      break;
    }
    nv_udelay(NV_GSP_HANDOFF_POLL_DELAY_US);
  }
  if (!ready)
    return NV_ERR_TIMEDOUT;

  uint32_t mbox0 = nv_rd32(NV_FLCN_SEC2_BASE + NV_PFALCON_FALCON_MAILBOX0);
  if (mbox0)
    return NV_ERR_IO;

  nv_wr32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_OS, g_boot_app_version);
  return nv_gsp_riscv_active() ? 0 : NV_ERR_IO;
}

/*
 * Enqueue pre-boot GSP_SET_SYSTEM_INFO (sequence=0, no reply wait).
 * On r570 (928-byte GspSystemInfo), pcieConfigRegLinkCap informs GSP-RM of the
 * link's max PCIe generation/width for Gen4 upshift, and clPdbProperties marks
 * PCIe config accessible, ASPM L0s/L1 disabled, and chipset I/O coherent.
 */
static int send_set_system_info(void) {
  uint64_t bdf = ((uint64_t)g_nv_hw.bus << NV_PCI_BDF_BUS_SHIFT) |
                 ((uint64_t)g_nv_hw.slot << NV_PCI_BDF_SLOT_SHIFT) |
                 g_nv_hw.func;
  int err = 0;

  if (g_is_r570) {
    struct gsp_system_info_r570 *info = (struct gsp_system_info_r570 *)
        nv_gsp_rpc_get(NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO, sizeof(*info));
    if (!info)
      return NV_ERR_NOMEM;
    info->gpuPhysAddr = g_nv_hw.bar0_phys;
    info->gpuPhysFbAddr = g_nv_hw.bar1_phys;
    info->gpuPhysInstAddr = g_nv_hw.bar2_phys;
    info->nvDomainBusDeviceFunc = bdf;
    info->maxUserVa = NV_HOST_MAX_USER_VA;
    info->pciConfigMirrorBase = nv_pci_cfg_mirror_base();
    info->pciConfigMirrorSize = nv_pci_cfg_mirror_size();
    info->PCIDeviceID =
        ((uint32_t)g_nv_hw.device_id << NV_PCI_DEVID_SHIFT) | g_nv_hw.vendor_id;
    info->PCISubDeviceID = nv_pci_read_cfg32(NV_PCI_CFG_SUBSYS_ID_OFF);
    info->PCIRevisionID = g_nv_hw.revision;
    info->pcieConfigRegLinkCap = nv_pci_pcie_link_cap();
    info->clPdbProperties = NV_CL_PDB_PCIE_CONFIG_ACCESSIBLE |
                            NV_CL_PDB_ASPM_L0S_DISABLED |
                            NV_CL_PDB_ASPM_L1_DISABLED |
                            NV_CL_PDB_CHIPSET_IO_COHERENT;
    info->bIsPrimary = 0;
    info->bPreserveVideoMemoryAllocations = 0;
    info->b64bBar0Supported = 0;
    info->hostPageSize = (uint64_t)NV_PAGE_SIZE;
    (void)nv_gsp_rpc_push_reply(info, GSP_RPC_PUSH_BOOTSTRAP, 0, 0, &err);
  } else {
    struct gsp_system_info_r535 *info = (struct gsp_system_info_r535 *)
        nv_gsp_rpc_get(NV_VGPU_MSG_FUNCTION_GSP_SET_SYSTEM_INFO, sizeof(*info));
    if (!info)
      return NV_ERR_NOMEM;
    info->gpuPhysAddr = g_nv_hw.bar0_phys;
    info->gpuPhysFbAddr = g_nv_hw.bar1_phys;
    info->gpuPhysInstAddr = g_nv_hw.bar2_phys;
    info->nvDomainBusDeviceFunc = bdf;
    info->maxUserVa = NV_HOST_MAX_USER_VA;
    info->pciConfigMirrorBase = NV_PCI_CFG_MIRROR_BASE;
    info->pciConfigMirrorSize = NV_PCI_CFG_MIRROR_SIZE;
    (void)nv_gsp_rpc_push_reply(info, GSP_RPC_PUSH_BOOTSTRAP, 0, 0, &err);
  }
  return err;
}

/*
 * Enqueue pre-boot SET_REGISTRY DWORD table consumed by GSP-RM during init:
 *   - RMPcieLinkSpeed: enables Gen2/Gen3/Gen4 link transitions and locks speed
 *     control at load (bit 31) so GSP-RM allows upshifting out of Gen1.
 *   - RmBootGspRmWithBoostClocks: requests active boost clocks during init
 *     instead of pinning the GPU in idle P8 clocks.
 *   - RMRusdPollingInterval: sets RUSD telemetry refresh cadence (100 ms).
 */
static int send_set_registry(void) {
  uint32_t max_spd = nv_pci_pcie_link_cap() & PCI_EXP_LNKCAP_MLS_MASK;
  uint32_t pcie_speed_val = (max_spd >= PCIE_SPEED_GEN5)
                                ? NV_REG_PCIE_LINK_SPEED_GEN5_LOCK
                                : NV_REG_PCIE_LINK_SPEED_GEN4_LOCK;
  const struct {
    const char *key;
    uint32_t val;
  } kvs[] = {
      {"RMSecBusResetEnable", 1U},
      {"RMForcePcieConfigSave", 1U},
      {"RMDevidCheckIgnore", 1U},
      {"RMPcieLinkSpeed", pcie_speed_val},
      {"RmBootGspRmWithBoostClocks", 1U},
      {"RMRusdPollingInterval", NV_RUSD_POLL_INTERVAL_MS},
  };
  constexpr uint32_t KV_COUNT = (uint32_t)(sizeof(kvs) / sizeof(kvs[0]));

  uint32_t str_len = 0;
  for (uint32_t i = 0; i < KV_COUNT; i++)
    str_len += nv_strlen(kvs[i].key) + 1U;
  uint32_t tbl_sz = (uint32_t)sizeof(struct packed_registry_table) +
                    KV_COUNT * (uint32_t)sizeof(struct packed_registry_entry) +
                    str_len;

  struct packed_registry_table *tbl = (struct packed_registry_table *)
      nv_gsp_rpc_get(NV_VGPU_MSG_FUNCTION_SET_REGISTRY, tbl_sz);
  if (!tbl)
    return NV_ERR_NOMEM;

  tbl->size = tbl_sz;
  tbl->numEntries = KV_COUNT;
  uint32_t str_off = (uint32_t)sizeof(struct packed_registry_table) +
                     KV_COUNT * (uint32_t)sizeof(struct packed_registry_entry);
  for (uint32_t i = 0; i < KV_COUNT; i++) {
    uint32_t klen = nv_strlen(kvs[i].key) + 1U;
    tbl->entries[i].nameOffset = str_off;
    tbl->entries[i].type = NV_REG_ENTRY_TYPE_DWORD;
    tbl->entries[i].data = kvs[i].val;
    tbl->entries[i].length = NV_REG_DWORD_SIZE;
    memcpy((uint8_t *)tbl + str_off, kvs[i].key, klen);
    str_off += klen;
  }

  int err = 0;
  (void)nv_gsp_rpc_push_reply(tbl, GSP_RPC_PUSH_BOOTSTRAP, 0, 0, &err);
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
    if (!r->reserved && !r->bProtected && r->limit >= r->base) {
      uint64_t sz = (r->limit - r->base) + 1ULL;
      /* Ensure every usable region stays strictly below WPR2 / non-WPR heap
       * (important on 48 GiB RTX 6000 Ada with ECC or multi-region layouts). */
      if (heap_addr != 0ULL && r->base >= heap_addr)
        continue;
      if (heap_addr != 0ULL && sz > heap_addr - r->base)
        sz = heap_addr - r->base;
      if (sz == 0ULL)
        continue;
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
    if (r->limit >= r->base && (heap_addr == 0ULL || r->base < heap_addr)) {
      best_base = r->base;
      best_size = (r->limit - r->base) + 1ULL;
      if (heap_addr != 0ULL && best_size > heap_addr - best_base)
        best_size = heap_addr - best_base;
      if (best_size > 0ULL && g_nv_hw.fb_region_nr == 0U) {
        g_nv_hw.fb_regions[0].base = best_base;
        g_nv_hw.fb_regions[0].size = best_size;
        g_nv_hw.fb_region_nr = 1U;
      }
    }
  }

  /* Ensure usable range stays strictly below WPR2 / non-WPR heap! */
  if (heap_addr != 0ULL && best_base < heap_addr && best_size > heap_addr - best_base)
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
    return NV_ERR_NOMEM;

  int err = 0;
  uint32_t expect = g_is_r570 ? (uint32_t)sizeof(struct gsp_static_info_r570)
                              : (uint32_t)sizeof(struct gsp_static_info_r535);
  void *rep = nv_gsp_rpc_push_reply(req, GSP_RPC_WAIT_REPLY, expect, 0, &err);
  if (!rep)
    return err ? err : NV_ERR_IO;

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
    uart_print_hex(nv_rd32(NV_VFN_BAR2_BLOCK));
    uart_puts("\n");
    g_nv_hw.fbp_count = popcount32((uint32_t)s->fbp_mask) +
                        popcount32((uint32_t)(s->fbp_mask >> NV_HI32_SHIFT));
    nv_strcpy(g_nv_hw.gpu_name, s->gpuNameString, sizeof(g_nv_hw.gpu_name));
    /* On Hopper/Blackwell, ACR assigns WPR2/nonWprHeap offsets and reports them here. */
    if (heap_addr == 0ULL && s->fwWprLayoutOffset.nonWprHeapOffset != 0ULL) {
      heap_addr = s->fwWprLayoutOffset.nonWprHeapOffset;
      g_nv_hw.fw_heap_base = heap_addr;
      g_nv_hw.fw_heap_size =
          (g_nv_hw.vram_total > heap_addr) ? (g_nv_hw.vram_total - heap_addr) : 0ULL;
      uart_puts("[NV] ACR WPR layout: nonwpr=");
      uart_print_hex(s->fwWprLayoutOffset.nonWprHeapOffset);
      uart_puts(" frts=");
      uart_print_hex(s->fwWprLayoutOffset.frtsOffset);
      uart_puts("\n");
    }
    record_fb_regions(&s->fbRegionInfoParams, heap_addr);
    nv_gsp_rpc_done(rep);

    /* Query GPC + TPC masks via internal RM controls on r570. */
    struct { uint32_t gpcMask; } gpc_p = {0};
    if (nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                       NV2080_CTRL_CMD_GPU_GET_FERMI_GPC_INFO, &gpc_p,
                       sizeof(gpc_p)) == 0) {
      for (uint32_t g = 0; g < GSP_MAX_GPCS; g++) {
        if (gpc_p.gpcMask & (1U << g)) {
          g_nv_hw.gpc_count++;
          struct { uint32_t gpcId, tpcMask; } tpc_p = {g, 0};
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
    uart_print_hex(nv_rd32(NV_VFN_BAR2_BLOCK));
    uart_puts("\n");
    g_nv_hw.fbp_count = popcount32(s->fbp_mask);
    nv_strcpy(g_nv_hw.gpu_name, s->gpuNameString, sizeof(g_nv_hw.gpu_name));
    record_fb_regions(&s->fbRegionInfoParams, heap_addr);
    for (uint32_t g = 0; g < GSP_MAX_GPCS; g++) {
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
      uint32_t nonstall_vecs[NV_INTR_KERNEL_TABLE_MAX];
      uint32_t ns_nr = 0;
      uint32_t gsp_stall = NV_INTR_VECTOR_INVALID;
      uint32_t len = kt->tableLen < NV_INTR_KERNEL_TABLE_MAX
                         ? kt->tableLen
                         : NV_INTR_KERNEL_TABLE_MAX;
      for (uint32_t i = 0; i < len; i++) {
        uint16_t eidx = kt->table[i].engineIdx;
        if (eidx == MC_ENGINE_IDX_GSP) {
          gsp_stall = kt->table[i].vectorStall;
          nv_intr_register_gsp(gsp_stall);
        }
        if (kt->table[i].vectorNonStall != NV_INTR_VECTOR_INVALID &&
            ns_nr < NV_INTR_KERNEL_TABLE_MAX) {
          nonstall_vecs[ns_nr++] = kt->table[i].vectorNonStall;
        }
      }
      uint32_t ns_max = 0;
      for (uint32_t i = 0; i < ns_nr; i++) {
        if (nonstall_vecs[i] > ns_max)
          ns_max = nonstall_vecs[i];
      }
      nv_intr_register_nonstall_vecs(nonstall_vecs, ns_nr);
      nv_intr_enable_nonstall();
      uart_puts("[NV] INTR tableLen=");
      print_int((int)kt->tableLen);
      uart_puts(" gsp_stall=");
      print_int((int)gsp_stall);
      uart_puts(" nonstall=");
      print_int((int)ns_nr);
      uart_puts(" ns_max=");
      print_int((int)ns_max);
      uart_puts(" leaves=");
      print_int((int)nv_vfn_leaf_count());
      uart_puts("\n");
      /* Clear latched GSP SWGEN0 interrupt so subsequent msgq notifications fire. */
      nv_wr32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_IRQSCLR,
              NV_PFALCON_FALCON_IRQSCLR_SWGEN0);
    }
    nv_dma_free(&ktbl_buf);
  }

  return 0;
}

/*
 * ---- GSP-RM User Shared Data (NV00DE / RUSD) live telemetry ----
 *
 * GSP-RM periodically DMA-writes clock, P-state, utilization, power, thermal,
 * and PCIe telemetry into a host-allocated 4 KiB page (g_rusd_buf). Each record
 * begins with a 64-bit seqlock timestamp `ts`:
 *   - 0 or ~0ULL: record not yet populated
 *   - >= RUSD_SEQ_START with bit 0 set: GSP writer in progress (torn read)
 * Readers flush cache lines covering the shared page (for non-snooped DMA),
 * read `ts`, copy the record, and verify `ts` is valid and unchanged.
 */

static constexpr uint64_t NV00DE_RUSD_POLL_CLOCK   = 0x01ULL;
static constexpr uint64_t NV00DE_RUSD_POLL_PERF    = 0x02ULL;
static constexpr uint64_t NV00DE_RUSD_POLL_MEMORY  = 0x04ULL;
static constexpr uint64_t NV00DE_RUSD_POLL_POWER   = 0x08ULL;
static constexpr uint64_t NV00DE_RUSD_POLL_THERMAL = 0x10ULL;
static constexpr uint64_t NV00DE_RUSD_POLL_PCI     = 0x20ULL;
static constexpr uint64_t NV00DE_RUSD_POLL_ALL     =
    NV00DE_RUSD_POLL_CLOCK | NV00DE_RUSD_POLL_PERF | NV00DE_RUSD_POLL_MEMORY |
    NV00DE_RUSD_POLL_POWER | NV00DE_RUSD_POLL_THERMAL | NV00DE_RUSD_POLL_PCI;

static constexpr uint64_t RUSD_SEQ_START           = 0xFF00000000000000ULL;
static constexpr uint64_t RUSD_TS_UNSET_ALL_ONES   = ~0ULL;
static constexpr uint64_t RUSD_TS_WRITER_ACTIVE    = 1ULL;
static constexpr int      RUSD_SEQLOCK_MAX_RETRIES = 10;

static constexpr uint32_t RUSD_CLK_DOMAIN_COUNT    = 4U;
static constexpr uint32_t RUSD_CLK_IDX_GRAPHICS    = 0U;
static constexpr uint32_t RUSD_CLK_IDX_MEMORY      = 1U;
static constexpr uint32_t RUSD_CLK_IDX_VIDEO       = 2U;
static constexpr uint32_t RUSD_CLK_IDX_SM          = 3U;
static constexpr uint32_t RUSD_ENG_UTIL_COUNT      = 4U;
static constexpr uint32_t RUSD_ECC_UNIT_COUNT      = 3U;
static constexpr uint32_t RUSD_TEMP_SENSOR_COUNT   = 2U;
static constexpr uint32_t RUSD_TEMP_IDX_GPU        = 0U;
static constexpr int      RUSD_TEMP_FIXED_FRAC_BITS = 8; /* 24.8 signed deg C */
static constexpr uint32_t RUSD_ROW_REMAP_HIST_LEN  = 5U;
static constexpr uint32_t RUSD_PCIE_DATA_WORDS     = 9U;
static constexpr uint32_t RUSD_PCIE_DATA_IDX_GEN   = 0U;

static constexpr uint32_t RUSD_OFF_CLK_PUBLIC_INFOS = 72U;
static constexpr uint32_t RUSD_OFF_PERF_CUR_PSTATE  = 264U;
static constexpr uint32_t RUSD_OFF_AVG_POWER_USAGE  = 368U;

static constexpr int      RUSD_BOOST_WAIT_POLLS     = 150; /* 150 * 2 ms = 300 ms */
static constexpr uint64_t RUSD_BOOST_WAIT_STEP_MS   = 2ULL;
static constexpr uint32_t RUSD_CLK_CLFLUSH_BYTES    = 32U;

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
  uint32_t targetClkMHz[RUSD_CLK_DOMAIN_COUNT]; /* 0=GRAPHICS, 1=MEMORY, 2=VIDEO, 3=SM */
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
  } engUtil[RUSD_ENG_UTIL_COUNT];
};

struct nv_rusd_mem_ecc {
  volatile uint64_t ts;
  struct {
    uint64_t correctedVolatile;
    uint64_t correctedAggregate;
    uint64_t uncorrectedVolatile;
    uint64_t uncorrectedAggregate;
  } count[RUSD_ECC_UNIT_COUNT];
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
  uint32_t hist[RUSD_ROW_REMAP_HIST_LEN];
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
  uint32_t data[RUSD_PCIE_DATA_WORDS];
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
  struct nv_rusd_temperature temperatures[RUSD_TEMP_SENSOR_COUNT] __attribute__((aligned(8)));
  struct nv_rusd_mem_row_remap memRowRemap __attribute__((aligned(8)));
  struct nv_rusd_avg_power avgPowerUsage __attribute__((aligned(8)));
  struct nv_rusd_inst_power instPowerUsage __attribute__((aligned(8)));
  struct nv_rusd_pcie_data pciBusData __attribute__((aligned(8)));
};

_Static_assert(sizeof(struct nv_rusd_shared_data) <= NV_PAGE_SIZE, "RUSD size");
_Static_assert(__builtin_offsetof(struct nv_rusd_shared_data,
                                  clkPublicDomainInfos) == RUSD_OFF_CLK_PUBLIC_INFOS,
               "RUSD clkPublicDomainInfos offset");
_Static_assert(__builtin_offsetof(struct nv_rusd_shared_data,
                                  perfCurrentPstate) == RUSD_OFF_PERF_CUR_PSTATE,
               "RUSD perfCurrentPstate offset");
_Static_assert(__builtin_offsetof(struct nv_rusd_shared_data,
                                  avgPowerUsage) == RUSD_OFF_AVG_POWER_USAGE,
               "RUSD avgPowerUsage offset");

static struct nv_dma_buf g_rusd_buf;
static int g_rusd_active;

static int rusd_ts_valid(uint64_t ts) {
  if (ts == 0ULL || ts == RUSD_TS_UNSET_ALL_ONES)
    return 0;
  if (ts >= RUSD_SEQ_START && (ts & RUSD_TS_WRITER_ACTIVE))
    return 0;
  return 1;
}

static int rusd_read_field(const void *src, void *dst, uint32_t len) {
  const volatile uint64_t *ts_ptr = (const volatile uint64_t *)src;
  for (int attempt = 0; attempt < RUSD_SEQLOCK_MAX_RETRIES; attempt++) {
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
    return NV_ERR_NODEV;
  if (nv_dma_alloc(&g_rusd_buf, NV_PAGE_SIZE) < 0)
    return NV_ERR_NOMEM;
  nv_clflush_range(g_rusd_buf.virt, NV_PAGE_SIZE);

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
      NV00DE_RUSD_POLL_ALL,
      NV_RUSD_POLL_INTERVAL_MS,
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
    return NV_ERR_INVAL;
  memset(out, 0, sizeof(*out));
  if (!g_rusd_active || !g_rusd_buf.virt)
    return NV_ERR_NODEV;

  nv_clflush_range(g_rusd_buf.virt, sizeof(struct nv_rusd_shared_data));
  const struct nv_rusd_shared_data *sd =
      (const struct nv_rusd_shared_data *)g_rusd_buf.virt;

  struct nv_rusd_clk_public_infos clk;
  if (rusd_read_field(&sd->clkPublicDomainInfos, &clk, sizeof(clk))) {
    out->valid = 1;
    out->gpc_mhz = clk.targetClkMHz[RUSD_CLK_IDX_GRAPHICS];
    out->mclk_mhz = clk.targetClkMHz[RUSD_CLK_IDX_MEMORY];
    out->video_mhz = clk.targetClkMHz[RUSD_CLK_IDX_VIDEO];
    out->sm_mhz = clk.targetClkMHz[RUSD_CLK_IDX_SM];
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

  /*
   * Ada workstation cards (e.g. RTX 6000 Ada) report total board/module power
   * in instModulePower/averageModulePower while leaving the legacy GPU-only
   * fields at zero, so prefer module power before falling back to GPU power.
   */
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
  if (rusd_read_field(&sd->temperatures[RUSD_TEMP_IDX_GPU], &temp, sizeof(temp)))
    out->temp_c = temp.temperature >> RUSD_TEMP_FIXED_FRAC_BITS;

  uint16_t lnk_sta = nv_pci_pcie_link_sta();
  if (lnk_sta) {
    out->pcie_gen = (uint32_t)(lnk_sta & PCI_EXP_LNKSTA_CLS_MASK);
    out->pcie_width =
        (uint32_t)((lnk_sta >> PCI_EXP_LNKSTA_NLW_SHIFT) & PCI_EXP_LNKSTA_NLW_MASK);
  }

  return out->valid ? 0 : NV_ERR_AGAIN;
}

/*
 * Assert AC power state and apply (or clear) a P0 performance boost via GSP-RM.
 * Tries BOOST_SET_3X first with boostDuration=3599 s (OpenRM strictly requires
 * `< 3600`), then retries with INFINITE, falling back to BOOST_SET_2X and the
 * legacy PERF_BOOST control if older firmware rejects 3X.
 */
static int nv_perf_boost_apply(int enable, uint32_t *used_cmd_out, int *ac_rc_out) {
  struct { uint32_t powerState; } pwr = { NV2080_CTRL_PERF_POWER_SOURCE_AC };
  int ac_rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                             NV2080_CTRL_CMD_PERF_SET_POWERSTATE, &pwr,
                             sizeof(pwr));
  if (ac_rc_out)
    *ac_rc_out = ac_rc;

  uint32_t used_cmd = 0;
  int rc = NV_ERR_INVAL;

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
  if (rc < 0 && rc != NV_ERR_AGAIN)
    return;

  uint32_t bus_gen = 0;
  if (g_rusd_active && g_rusd_buf.virt) {
    const struct nv_rusd_shared_data *sd =
        (const struct nv_rusd_shared_data *)g_rusd_buf.virt;
    struct nv_rusd_pcie_data pd;
    if (rusd_read_field(&sd->pciBusData, &pd, sizeof(pd)))
      bus_gen = pd.data[RUSD_PCIE_DATA_IDX_GEN];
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
  print_int((int)(ci.power_limit_mw / NV_MW_PER_WATT));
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

  /*
   * During 3D workload telemetry (tags starting with '3'), re-arm P0 perf boost
   * if the GPU has dropped out of P0 (e.g. boost window expired). Lockless
   * relaxed CAS rate-limits re-arming to once per 15 s without introducing a
   * logging lock that could contend or deadlock across concurrent callers.
   */
  if (tag && tag[0] == NV_CLK_TAG_3D_PREFIX && ci.valid &&
      ci.pstate != NV2080_CTRL_PERF_PSTATES_P0 &&
      g_nv_hw.internal_client && g_nv_hw.internal_subdevice) {
    extern uint64_t timer_get_us(void);
    static uint64_t g_last_rearm_us;
    uint64_t now = timer_get_us();
    uint64_t prev = __atomic_load_n(&g_last_rearm_us, __ATOMIC_RELAXED);
    if (now >= prev + NV_BOOST_REARM_MIN_INTERVAL_US &&
        __atomic_compare_exchange_n(&g_last_rearm_us, &prev, now, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
      uint32_t cmd = 0;
      (void)nv_perf_boost_apply(1, &cmd, 0);
    }
  }
}

int nv_perf_boost(int enable) {
  if (!g_nv_hw.internal_client || !g_nv_hw.internal_subdevice)
    return NV_ERR_NODEV;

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
    for (int t = 0; t < RUSD_BOOST_WAIT_POLLS; t++) {
      nv_mdelay(RUSD_BOOST_WAIT_STEP_MS);
      nv_clflush_range((const void *)&sd->clkPublicDomainInfos,
                       RUSD_CLK_CLFLUSH_BYTES);
      uint64_t ts1 = sd->clkPublicDomainInfos.ts;
      if (rusd_ts_valid(ts1) && ts1 != ts0)
        break;
    }
    nv_gsp_log_clocks(enable ? "boost" : "clear");
  }
  return rc;
}

int nv_gsp_init(struct nv_vbios_info *vbios) {
  static const char *const ada_vers[] = {"570.144", "535.113.01", ""};
  static const char *const fsp_vers[] = {"570.144", ""};
  constexpr int ADA_VER_COUNT = (int)(sizeof(ada_vers) / sizeof(ada_vers[0]));
  constexpr int FSP_VER_COUNT = (int)(sizeof(fsp_vers) / sizeof(fsp_vers[0]));
  constexpr int FW_VER_IDX_R570 = 0;

  const int is_fsp_boot = nv_arch_is_hopper_plus(g_nv_hw.arch);
  const char *chosen_ver = 0;
  struct nv_fmc_auth fmc_auth;
  memset(&fmc_auth, 0, sizeof(fmc_auth));
  __atomic_store_n(&g_gsp_unloaded, 0, __ATOMIC_RELEASE);

  if (!ext2v_mounted() && !ext2v_root_mount()) {
    uart_puts("[NV] FAIL: neither /EXT nor root ext4 mounted, cannot load GSP firmware\n");
    return NV_ERR_NODEV;
  }

  int rc = 0;
  if (is_fsp_boot) {
    /*
     * Mirror OpenRM _kgspBootGspRm: fail fast if WPR2 is still locked up from
     * an unclean prior shutdown rather than sending an FSP COT command into a
     * non-idle GPU.
     */
    uint32_t wpr2_hi = nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI);
    if (wpr2_hi != 0U) {
      uart_puts("[NV] FAIL: WPR2 already up (0x");
      uart_print_hex(wpr2_hi);
      uart_puts(") — GPU needs clean nv_gsp_unload() or SBR\n");
      return NV_ERR_IO;
    }

    /*
     * Hopper/Blackwell: wait for the FSP internal root-of-trust ROM to finish
     * secure boot, then load fmc-<ver>.bin (ELF32 image + SHA-384/ECDSA auth).
     */
    rc = nv_fsp_wait_secure_boot();
    if (rc < 0)
      return rc;

    struct nv_dma_buf fmc_raw;
    memset(&fmc_raw, 0, sizeof(fmc_raw));
    for (int i = 0; i < FSP_VER_COUNT; i++) {
      if (load_fw_dma_file("fmc", fsp_vers[i], &fmc_raw) == 0) {
        chosen_ver = fsp_vers[i];
        g_is_r570 = 1;
        break;
      }
    }
    if (!chosen_ver) {
      uart_puts("[NV] FAIL: missing fmc firmware under /EXT/fw/ or /usr/lib/firmware/nvidia/");
      uart_puts(nv_fw_chip_dir());
      uart_puts("/gsp/\n");
      return NV_ERR_NOENT;
    }
    rc = load_fmc_elf32(&fmc_raw, &fmc_auth);
    nv_dma_free(&fmc_raw);
    if (rc < 0)
      return rc;
  } else {
    for (int i = 0; i < ADA_VER_COUNT; i++) {
      if (load_fw_dma_file("booter_load", ada_vers[i], &g_booter_load_buf) == 0) {
        chosen_ver = ada_vers[i];
        g_is_r570 = (i == FW_VER_IDX_R570);
        break;
      }
    }
    if (!chosen_ver) {
      uart_puts("[NV] FAIL: missing booter_load firmware under /EXT/fw/ or /usr/lib/firmware/nvidia/");
      uart_puts(nv_fw_chip_dir());
      uart_puts("/gsp/\n");
      return NV_ERR_NOENT;
    }
  }
  nv_strcpy(g_nv_hw.fw_ver, *chosen_ver ? chosen_ver : "custom",
            sizeof(g_nv_hw.fw_ver));

  struct nv_dma_buf bl_raw;
  if (!is_fsp_boot &&
      load_fw_dma_file("booter_unload", chosen_ver, &g_booter_unload_buf) < 0) {
    uart_puts("[NV] FAIL: missing booter_unload firmware\n");
    return NV_ERR_NOENT;
  }
  if (load_fw_dma_file("bootloader", chosen_ver, &bl_raw) < 0) {
    uart_puts("[NV] FAIL: missing bootloader firmware\n");
    return NV_ERR_NOENT;
  }

  uint64_t elf_fw_size = 0;
  rc = load_gsp_elf_radix3(chosen_ver, &elf_fw_size);
  if (rc < 0) {
    nv_dma_free(&bl_raw);
    return rc;
  }

  const struct nvfw_bin_hdr *bl_hdr = (const struct nvfw_bin_hdr *)bl_raw.virt;
  const struct rm_riscv_ucode_desc *bl_desc =
      (const struct rm_riscv_ucode_desc *)(bl_raw.virt + bl_hdr->header_offset);
  if (nv_dma_alloc(&g_boot_fw_buf, bl_hdr->data_size) < 0) {
    nv_dma_free(&bl_raw);
    return NV_ERR_NOMEM;
  }
  memcpy(g_boot_fw_buf.virt, bl_raw.virt + bl_hdr->data_offset, bl_hdr->data_size);
  uint32_t bl_code_off = bl_desc->monitorCodeOffset;
  uint32_t bl_data_off = bl_desc->monitorDataOffset;
  uint32_t bl_manifest_off = bl_desc->manifestOffset;
  g_boot_app_version = bl_desc->appVersion;
  nv_dma_free(&bl_raw);

  /*
   * Shared RPC ring buffer layout:
   *   [0 .. pte_sz)               self-describing 64-bit PTE array (covers PTEs + cmdq + statq)
   *   [pte_sz .. pte_sz + q_sz)   host->GSP command queue (256 KiB)
   *   [pte_sz + q_sz .. end)      GSP->host status/message queue (256 KiB)
   */
  uint32_t q_sz = GSP_RPC_QUEUE_SIZE;
  uint32_t pte_nr = (q_sz + q_sz) >> NV_PAGE_SHIFT;
  pte_nr += (pte_nr * NV_PTE_SIZE + NV_PAGE_MASK) / NV_PAGE_SIZE;
  uint32_t pte_sz = (pte_nr * NV_PTE_SIZE + NV_PAGE_MASK) & ~NV_PAGE_MASK;
  if (nv_dma_alloc(&g_shm_buf, pte_sz + q_sz + q_sz) < 0)
    return NV_ERR_NOMEM;

  uint64_t *shm_ptes = (uint64_t *)g_shm_buf.virt;
  for (uint32_t i = 0; i < pte_nr; i++)
    shm_ptes[i] = g_shm_buf.phys + ((uint64_t)i << NV_PAGE_SHIFT);

  nv_gsp_rpc_init(&g_shm_buf, pte_sz, pte_sz + q_sz, q_sz);

  /* LibOS init args + LOGINIT/LOGINTR/LOGRM (64 KiB each) + RMARGS + WprMeta. */
  if (nv_dma_alloc(&g_libos_buf, NV_PAGE_SIZE) < 0 ||
      nv_dma_alloc(&g_loginit_buf, GSP_LIBOS_LOG_BUF_SIZE) < 0 ||
      nv_dma_alloc(&g_logintr_buf, GSP_LIBOS_LOG_BUF_SIZE) < 0 ||
      nv_dma_alloc(&g_logrm_buf, GSP_LIBOS_LOG_BUF_SIZE) < 0 ||
      nv_dma_alloc(&g_rmargs_buf, NV_PAGE_SIZE) < 0 ||
      nv_dma_alloc(&g_wpr_meta_buf, NV_PAGE_SIZE) < 0)
    return NV_ERR_NOMEM;

  /* Each LibOS log buffer starts with an 8 B `put` counter followed by its PTEs. */
  create_pte_array((uint64_t *)(g_loginit_buf.virt + LIBOS_LOG_PTE_ARRAY_OFF),
                   g_loginit_buf.phys, GSP_LIBOS_LOG_BUF_SIZE);
  create_pte_array((uint64_t *)(g_logintr_buf.virt + LIBOS_LOG_PTE_ARRAY_OFF),
                   g_logintr_buf.phys, GSP_LIBOS_LOG_BUF_SIZE);
  create_pte_array((uint64_t *)(g_logrm_buf.virt + LIBOS_LOG_PTE_ARRAY_OFF),
                   g_logrm_buf.phys, GSP_LIBOS_LOG_BUF_SIZE);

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
  largs[0].size = (uint64_t)GSP_LIBOS_LOG_BUF_SIZE;
  largs[0].kind = LIBOS_MEM_REGION_CONTIGUOUS;
  largs[0].loc = LIBOS_MEM_REGION_LOC_SYSMEM;

  largs[1].id8 = libos_id8("LOGINTR");
  largs[1].pa = g_logintr_buf.phys;
  largs[1].size = (uint64_t)GSP_LIBOS_LOG_BUF_SIZE;
  largs[1].kind = LIBOS_MEM_REGION_CONTIGUOUS;
  largs[1].loc = LIBOS_MEM_REGION_LOC_SYSMEM;

  largs[2].id8 = libos_id8("LOGRM");
  largs[2].pa = g_logrm_buf.phys;
  largs[2].size = (uint64_t)GSP_LIBOS_LOG_BUF_SIZE;
  largs[2].kind = LIBOS_MEM_REGION_CONTIGUOUS;
  largs[2].loc = LIBOS_MEM_REGION_LOC_SYSMEM;

  largs[3].id8 = libos_id8("RMARGS");
  largs[3].pa = g_rmargs_buf.phys;
  largs[3].size = (uint64_t)NV_PAGE_SIZE;
  largs[3].kind = LIBOS_MEM_REGION_CONTIGUOUS;
  largs[3].loc = LIBOS_MEM_REGION_LOC_SYSMEM;

  uint64_t fb_size = g_nv_hw.vram_total;
  uint64_t fb_gb = (fb_size + NV_GIB_BYTES - 1ULL) >> NV_GIB_SHIFT;
  uint64_t os_carveout =
      g_is_r570 ? NV_GSP_HEAP_OS_CARVEOUT_R570 : NV_GSP_HEAP_OS_CARVEOUT_R535;
  uint64_t base_overhead =
      is_fsp_boot ? NV_GSP_HEAP_BASE_OVERHEAD_GH100 : NV_GSP_HEAP_BASE_OVERHEAD;
  uint64_t min_heap = g_is_r570 ? NV_GSP_HEAP_MIN_R570 : NV_GSP_HEAP_MIN_R535;
  uint64_t per_gb =
      ((NV_GSP_HEAP_PER_GB_VRAM * fb_gb) + NV_ALIGN_1M_MASK) & ~NV_ALIGN_1M_MASK;
  uint64_t cli_alloc =
      NV_GSP_HEAP_CLIENT_ALLOC_UNIT * NV_GSP_HEAP_CLIENT_ALLOC_COUNT;
  uint64_t heap_want = os_carveout + base_overhead + per_gb + cli_alloc;
  if (heap_want < min_heap)
    heap_want = min_heap;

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

  uint64_t nonwpr_addr = 0ULL;

  if (is_fsp_boot) {
    /*
     * Hopper/Blackwell (offset_set_by_acr = true): host supplies only region
     * sizes in GspFwWprMeta; FSP + GSP-FMC/ACR dynamically place WPR2, FRTS,
     * and nonWprHeap near the top of VRAM and return final offsets in
     * GspStaticConfigInfo.fwWprLayoutOffset.
     */
    uint64_t nonwpr_size = (g_nv_hw.arch == NV_ARCH_BLACKWELL)
                               ? NV_GSP_NON_WPR_HEAP_SIZE_GB20X
                               : NV_GSP_NON_WPR_HEAP_SIZE_GH100;
    uint32_t pmu_rsvd_size =
        nv_arch_is_blackwell(g_nv_hw.arch) ? NV_GSP_PMU_RSVD_SIZE_BLACKWELL : 0U;

    meta->nonWprHeapSize = nonwpr_size;
    meta->gspFwHeapSize = heap_want;
    meta->frtsSize = NV_GSP_FRTS_SIZE;
    meta->vgaWorkspaceSize = NV_VGA_WORKSPACE_FALLBACK_SIZE;
    meta->pmuReservedSize = pmu_rsvd_size;

    if (nv_dma_alloc(&g_fmc_args_buf, (uint32_t)sizeof(struct gsp_fmc_boot_params)) < 0)
      return NV_ERR_NOMEM;
    struct gsp_fmc_boot_params *fmc_args =
        (struct gsp_fmc_boot_params *)g_fmc_args_buf.virt;
    fmc_args->bootGspRmParams.target = GSP_DMA_TARGET_COHERENT_SYSTEM;
    fmc_args->bootGspRmParams.gspRmDescSize = (uint32_t)sizeof(struct gsp_wpr_meta);
    fmc_args->bootGspRmParams.gspRmDescOffset = g_wpr_meta_buf.phys;
    fmc_args->bootGspRmParams.bIsGspRmBoot = 1U;
    fmc_args->gspRmParams.target = GSP_DMA_TARGET_NONCOHERENT_SYSTEM;
    fmc_args->gspRmParams.bootArgsOffset = g_libos_buf.phys;

    /* Queue pre-boot GSP-RM bootstrap RPCs into cmdq before starting GSP-FMC. */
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
    nv_clflush_range(g_fmc_fw_buf.virt, g_fmc_fw_buf.size);
    nv_clflush_range(g_fmc_args_buf.virt, g_fmc_args_buf.size);
    nv_clflush_range(g_rx3_lvl0.virt, g_rx3_lvl0.size);
    nv_clflush_range(g_rx3_lvl1.virt, g_rx3_lvl1.size);
    nv_clflush_range(g_rx3_lvl2.virt, g_rx3_lvl2.size);
    for (uint32_t pi = 0; pi < g_fw_page_cnt; pi++)
      nv_clflush_range(phys_to_virt(g_fw_page_phys[pi]), NV_PAGE_SIZE);

    uint32_t rsvd_size = (uint32_t)nonwpr_size;
    if (pmu_rsvd_size)
      rsvd_size = (rsvd_size + pmu_rsvd_size + NV_GSP_FSP_RSVD_ALIGN_MASK) &
                  ~NV_GSP_FSP_RSVD_ALIGN_MASK;

    rc = nv_fsp_boot_gsp_fmc(g_fmc_args_buf.phys, rsvd_size, g_fmc_fw_buf.phys,
                             fmc_auth.hash, fmc_auth.hash_len, fmc_auth.pkey,
                             fmc_auth.pkey_len, fmc_auth.sig, fmc_auth.sig_len);
    if (rc < 0)
      return rc;

    rc = wait_gsp_lockdown_released(g_fmc_args_buf.phys);
    if (rc < 0)
      return rc;
    g_nv_hw.ready = 1;
  } else {
    /*
     * Ada (AD102): calculate top-of-VRAM WPR2 + GSP firmware heap layout
     * (packed top-down):
     *   [0 .. nonwpr_addr)       usable VRAM for host/GPU allocations
     *   [nonwpr_addr .. wpr2)    nonWprHeap (1 MiB)
     *   [wpr2_addr .. wpr2_end)  WPR2 (hardware-protected region):
     *       gsp_wpr_meta (1 MiB-aligned base)
     *       gspFwHeap    (1 MiB-aligned; >= 170 MiB r570 / 84 MiB r535)
     *       gspFw ELF    (64 KiB-aligned .fwimage copied by booter_load)
     *       bootBin      (4 KiB-aligned RISC-V bootloader)
     *       FRTS         (1 MiB, 128 KiB-aligned; populated by FWSEC-FRTS)
     *   [vga_base .. fb_size)    VGA workspace (from NV_PDISP_VGA_WORKSPACE_BASE)
     */
    uint64_t vga_base = fb_size - NV_VGA_WORKSPACE_DEFAULT_SIZE;
    uint32_t vga_reg = nv_rd32(NV_PDISP_VGA_WORKSPACE_BASE);
    if (vga_reg & NV_PDISP_VGA_WORKSPACE_STATUS_VALID) {
      uint64_t va = (uint64_t)(vga_reg & NV_PDISP_VGA_WORKSPACE_ADDR_MASK)
                    << NV_PDISP_VGA_WORKSPACE_ADDR_SHIFT;
      vga_base = (va < vga_base) ? (fb_size - NV_VGA_WORKSPACE_FALLBACK_SIZE) : va;
    }
    uint64_t vga_size = fb_size - vga_base;

    uint64_t frts_size = NV_GSP_FRTS_SIZE;
    uint64_t frts_addr = (vga_base & ~NV_ALIGN_128K_MASK) - frts_size;
    uint64_t boot_addr = (frts_addr - g_boot_fw_buf.size) & ~NV_ALIGN_4K_MASK;
    uint64_t elf_addr = (boot_addr - elf_fw_size) & ~NV_ALIGN_64K_MASK;

    uint64_t heap_addr = (elf_addr - heap_want) & ~NV_ALIGN_1M_MASK;
    uint64_t heap_size = (elf_addr - heap_addr) & ~NV_ALIGN_1M_MASK;
    uint64_t wpr2_addr =
        (heap_addr - sizeof(struct gsp_wpr_meta)) & ~NV_ALIGN_1M_MASK;
    uint64_t nonwpr_size = NV_GSP_NON_WPR_HEAP_SIZE;
    nonwpr_addr = wpr2_addr - nonwpr_size;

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
    meta->gspFwWprEnd = vga_base & ~NV_ALIGN_128K_MASK;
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

    /* Stage M1: run FWSEC-FRTS on GSP Falcon to populate FRTS and establish WPR2. */
    rc = nv_fwsec_run_frts(vbios, frts_addr, (uint32_t)frts_size);
    if (rc < 0)
      return rc;

    /*
     * Stage M2 prep: reset GSP into RISC-V mode (BCR_CTRL) and pass the 64-bit PA
     * of g_libos_buf (LOGINIT/LOGINTR/LOGRM/RMARGS descriptors) in GSP MAILBOX0/1
     * before SEC2 booter_load unhalts the GSP RISC-V core.
     */
    rc = nv_falcon_reset_and_enable(NV_FLCN_GSP_BASE, 0);
    if (rc < 0)
      return rc;
    nv_mask32(NV_FLCN_GSP_BASE + NV_PRISCV_RISCV_BCR_CTRL,
              NV_PRISCV_BCR_CTRL_CORE_SELECT_RISCV,
              NV_PRISCV_BCR_CTRL_CORE_SELECT_RISCV);
    nv_wr32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_MAILBOX0,
            (uint32_t)(g_libos_buf.phys & NV_LO32_MASK));
    nv_wr32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_MAILBOX1,
            (uint32_t)(g_libos_buf.phys >> NV_HI32_SHIFT));
    g_nv_hw.ready = 1;

    /* Queue pre-boot GSP-RM bootstrap RPCs into cmdq before starting SEC2 booter. */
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
      nv_clflush_range(phys_to_virt(g_fw_page_phys[pi]), NV_PAGE_SIZE);

    /*
     * Stage M2: execute HS-signed booter_load on SEC2 with GspFwWprMeta PA in
     * SEC2 MAILBOX0/1. SEC2 verifies .fwsignature_ad10x, copies the radix3 ELF
     * and bootloader into WPR2, locks WPR2, and starts GSP RISC-V execution.
     */
    rc = run_booter_on_sec2(&g_booter_load_buf,
                            (uint32_t)(g_wpr_meta_buf.phys & NV_LO32_MASK),
                            (uint32_t)(g_wpr_meta_buf.phys >> NV_HI32_SHIFT));
    if (rc < 0) {
      uart_puts("[NV] FAIL: SEC2 booter_load failed\n");
      return rc;
    }
  }

  nv_wr32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_OS, g_boot_app_version);
  if (!nv_gsp_riscv_active()) {
    uart_puts("[NV] FAIL: GSP RISC-V not active after boot\n");
    return NV_ERR_IO;
  }

  uart_puts("[NV] GSP RISC-V booted, awaiting GSP_INIT_DONE...\n");
  rc = nv_gsp_poll_msg(NV_VGPU_MSG_EVENT_GSP_INIT_DONE, GSP_INIT_DONE_TIMEOUT_MS);
  if (rc < 0) {
    uart_puts("[NV] FAIL: timeout/error waiting for GSP_INIT_DONE\n");
    nv_gsp_rpc_dump_queues();
    if (g_shm_buf.virt && g_shm_buf.size >= GSP_SHM_DIAG_MIN_SIZE) {
      constexpr int DUMP_COLS = 4;
      constexpr int DUMP_PTE_COUNT = 4;
      constexpr int DUMP_TX_QWORDS = 4;
      constexpr int DUMP_CMDQ_QWORDS = 16;
      constexpr int DUMP_MSGQ_QWORDS = 8;

      const volatile uint64_t *ptes = (const volatile uint64_t *)g_shm_buf.virt;
      const volatile uint64_t *cmd_tx64 =
          (const volatile uint64_t *)(g_shm_buf.virt + GSP_SHM_CMDQ_TX_HDR_OFF);
      const volatile uint64_t *cmdq0 =
          (const volatile uint64_t *)(g_shm_buf.virt + GSP_SHM_CMDQ_MSG0_OFF);
      const volatile uint64_t *msgq0 =
          (const volatile uint64_t *)(g_shm_buf.virt + GSP_SHM_MSGQ_MSG0_OFF);
      const volatile uint32_t *cmdq0_32 =
          (const volatile uint32_t *)(g_shm_buf.virt + GSP_SHM_CMDQ_MSG0_OFF);
      uint32_t rpc_len = cmdq0_32[GSP_MSG_RPC_LEN_DWORD_IDX];
      uint32_t msg_len = GSP_MSG_HDR_BYTES + rpc_len;
      uint32_t qwords_chk = (msg_len + NV_QWORD_MASK) / NV_QWORD_BYTES;
      if (qwords_chk > GSP_MSG_DIAG_MAX_QWORDS)
        qwords_chk = GSP_MSG_DIAG_MAX_QWORDS;
      uint64_t xsum = 0;
      for (uint32_t qi = 0; qi < qwords_chk; qi++)
        xsum ^= cmdq0[qi];
      uint32_t xsum32 = (uint32_t)(xsum >> NV_HI32_SHIFT) ^
                        (uint32_t)(xsum & NV_LO32_MASK);

      uart_puts("[NV] SHM pa=");
      uart_print_hex(g_shm_buf.phys);
      uart_puts(" ptes=");
      for (int i = 0; i < DUMP_PTE_COUNT; i++) {
        uart_puts(i ? "," : "");
        uart_print_hex(ptes[i]);
      }
      uart_puts("\n[NV] cmd_tx:");
      for (int i = 0; i < DUMP_TX_QWORDS; i++) {
        uart_puts(" ");
        uart_print_hex(cmd_tx64[i]);
      }
      uart_puts("\n[NV] cmdq0 csum32=");
      uart_print_hex(xsum32);
      uart_puts(" msg_len=");
      print_int((int)msg_len);
      uart_puts("\n");
      for (int w = 0; w < DUMP_CMDQ_QWORDS; w += DUMP_COLS) {
        uart_puts("[NV] cmdq0 +");
        print_int(w);
        uart_puts(":");
        for (int k = 0; k < DUMP_COLS; k++) {
          uart_puts(" ");
          uart_print_hex(cmdq0[w + k]);
        }
        uart_puts("\n");
      }
      for (int w = 0; w < DUMP_MSGQ_QWORDS; w += DUMP_COLS) {
        uart_puts("[NV] msgq0 +");
        print_int(w);
        uart_puts(":");
        for (int k = 0; k < DUMP_COLS; k++) {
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
  nv_dma_free(&g_fmc_fw_buf);
  nv_dma_free(&g_fmc_args_buf);

  /* Initialize GSP-RM User Shared Data telemetry, request Gen4 PCIe, then boost. */
  (void)init_rusd_telemetry();
  {
    uint32_t lcap = nv_pci_pcie_link_cap();
    uint16_t sta_pre = nv_pci_pcie_link_sta();
    uint32_t max_spd = lcap & PCI_EXP_LNKCAP_MLS_MASK;
    int spd_rc = 0;
    if (max_spd > PCIE_SPEED_GEN1 && max_spd <= PCIE_SPEED_GEN5 &&
        (uint32_t)(sta_pre & PCI_EXP_LNKSTA_CLS_MASK) < max_spd) {
      struct { uint32_t busSpeed; } sp = { max_spd };
      spd_rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                              NV2080_CTRL_CMD_BUS_SET_PCIE_SPEED, &sp, sizeof(sp));
      /* If a Gen5 GPU sits in a Gen4 slot and was still below Gen4, step down to Gen4. */
      if (spd_rc < 0 && max_spd == PCIE_SPEED_GEN5 &&
          (uint32_t)(nv_pci_pcie_link_sta() & PCI_EXP_LNKSTA_CLS_MASK) < PCIE_SPEED_GEN4) {
        sp.busSpeed = PCIE_SPEED_GEN4;
        spd_rc = nv_gsp_rm_ctrl(g_nv_hw.internal_client, g_nv_hw.internal_subdevice,
                                NV2080_CTRL_CMD_BUS_SET_PCIE_SPEED, &sp, sizeof(sp));
      }
    }
    uint16_t sta_post = nv_pci_pcie_link_sta();
    uart_puts("[NV] PCIe link cap=0x");
    uart_print_hex(lcap);
    uart_puts(" sta=0x");
    uart_print_hex(sta_pre);
    uart_puts("->0x");
    uart_print_hex(sta_post);
    uart_puts(" (Gen");
    print_int((int)(sta_post & PCI_EXP_LNKSTA_CLS_MASK));
    uart_puts("x");
    print_int((int)((sta_post >> PCI_EXP_LNKSTA_NLW_SHIFT) & PCI_EXP_LNKSTA_NLW_MASK));
    uart_puts(") spd_rc=");
    print_int(spd_rc);
    uart_puts("\n");
  }
  (void)nv_perf_boost(1);

  uart_puts("[NV] GSP-RM READY: ");
  uart_puts(g_nv_hw.gpu_name);
  uart_puts(" usable_fb=");
  print_int((int)(g_nv_hw.vram_usable_size >> NV_MIB_SHIFT));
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
  } logs[] = {
      {"LOGINIT", &g_loginit_buf, GSP_DUMP_LOGINIT_MAX_QWORDS},
      {"LOGINTR", &g_logintr_buf, GSP_DUMP_LOG_TAIL_QWORDS},
      {"LOGRM", &g_logrm_buf, GSP_DUMP_LOG_TAIL_QWORDS},
  };
  constexpr int LOG_COUNT = (int)(sizeof(logs) / sizeof(logs[0]));
  constexpr uint64_t DUMP_COLS = 4ULL;

  /* Qword 0 of each LibOS log buffer is the monotonic put index; qwords 1..cap hold entries. */
  for (int l = 0; l < LOG_COUNT; l++) {
    if (!logs[l].buf->virt || logs[l].buf->size < GSP_LOG_BUF_MIN_BYTES)
      continue;
    const volatile uint64_t *hdr64 =
        (const volatile uint64_t *)logs[l].buf->virt;
    uint64_t put = hdr64[0];
    uint64_t cap = (logs[l].buf->size / NV_QWORD_BYTES) - 1U;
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
    for (uint64_t off = 0; off < n; off += DUMP_COLS) {
      uint64_t seq_idx = start_seq + off + 1ULL;
      uart_puts("[NV] ");
      uart_puts(logs[l].name);
      uart_puts(" +");
      print_int((int)seq_idx);
      uart_puts(":");
      for (uint64_t k = 0; k < DUMP_COLS && (off + k) < n; k++) {
        uint64_t slot = ((start_seq + off + k) % cap) + 1ULL;
        uart_puts(" ");
        uart_print_hex(hdr64[slot]);
      }
      uart_puts("\n");
    }
  }
}

/*
 * Cleanly unload GSP-RM and quiesce PCIe/VFN before VM poweroff or reset.
 *
 * Mirrors upstream Linux nouveau r535_gsp_fini() + gh100_gsp_fini() (Blackwell/
 * Hopper) and tu102_gsp_fini() (Ada), plus OpenRM kgspUnloadRm_IMPL():
 *   1. Send NV_VGPU_MSG_FUNCTION_UNLOADING_GUEST_DRIVER (fn=47, normal unload).
 *   2. Wait for LIBOS_INTERRUPT_PROCESSOR_SUSPENDED in GSP MAILBOX0 (0x80000000).
 *   3. On Hopper/Blackwell: wait for GSP RISC-V CPUCTL.HALTED == 1 so ACR and
 *      GSP-FMC finish teardown and clear WPR2 (no SEC2 booter_unload needed).
 *      On Ada: reset GSP Falcon and execute SEC2 booter_unload(0xFF, 0xFF) if
 *      WPR2_ADDR_HI is still non-zero.
 *   4. Unarm VFN, disable PCI MSI, and clear PCI Bus Master via nv_pci_quiesce().
 *
 * Idempotent and safe to call even when no NVIDIA GPU is attached.
 */
int nv_gsp_unload(void) {
  if (!g_nv_hw.gsp_ready && !g_nv_hw.ready)
    return 0;
  if (__atomic_exchange_n(&g_gsp_unloaded, 1, __ATOMIC_ACQ_REL) != 0)
    return 0;

  const int is_hopper_plus = nv_arch_is_hopper_plus(g_nv_hw.arch);
  int rpc_rc = 0;
  uint32_t mbox0 = 0;
  int halted = 0;

  if (g_nv_hw.gsp_ready) {
    struct rpc_unloading_guest_driver *rpc =
        (struct rpc_unloading_guest_driver *)nv_gsp_rpc_get(
            NV_VGPU_MSG_FUNCTION_UNLOADING_GUEST_DRIVER, sizeof(*rpc));
    if (rpc) {
      rpc->bInPMTransition = 0;
      rpc->bGc6Entering = 0;
      rpc->newLevel = NV2080_CTRL_GPU_SET_POWER_STATE_GPU_LEVEL_0;
      void *rep = nv_gsp_rpc_push_reply(rpc, GSP_RPC_WAIT_REPLY, 0, 0, &rpc_rc);
      if (rep)
        nv_gsp_rpc_done(rep);
    } else {
      rpc_rc = NV_ERR_NOMEM;
    }

    for (int t = 0; t < NV_GSP_UNLOAD_SUSPEND_TIMEOUT_MS; t++) {
      mbox0 = nv_rd32(NV_FLCN_GSP_BASE + NV_PFALCON_FALCON_MAILBOX0);
      if (mbox0 == NV_GSP_LIBOS_PROCESSOR_SUSPENDED)
        break;
      nv_mdelay(1ULL);
    }

    if (is_hopper_plus) {
      for (int t = 0; t < NV_GSP_UNLOAD_HALT_TIMEOUT_MS; t++) {
        if (nv_gsp_riscv_halted()) {
          halted = 1;
          break;
        }
        nv_mdelay(1ULL);
      }
    } else {
      (void)nv_falcon_reset_and_enable(NV_FLCN_GSP_BASE, 0);
      if (nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI) != 0U && g_booter_unload_buf.virt) {
        (void)run_booter_on_sec2(&g_booter_unload_buf,
                                 NV_BOOTER_UNLOAD_MBOX_NORMAL,
                                 NV_BOOTER_UNLOAD_MBOX_NORMAL);
      }
      halted = 1;
    }
  }

  uint32_t wpr2_hi = nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI);
  nv_pci_quiesce();
  g_nv_hw.gsp_ready = 0;
  g_nv_hw.ready = 0;

  uart_puts("[NV] GSP-RM UNLOADED (rpc_rc=");
  print_int(rpc_rc);
  uart_puts(" mbox0=");
  uart_print_hex(mbox0);
  uart_puts(" halted=");
  print_int(halted);
  uart_puts(" wpr2_hi=");
  uart_print_hex(wpr2_hi);
  uart_puts(")\n");

  if (rpc_rc < 0)
    return rpc_rc;
  if (is_hopper_plus && !halted)
    return NV_ERR_TIMEDOUT;
  return (wpr2_hi == 0U) ? 0 : NV_ERR_IO;
}

int nv_init(void) {
  int rc = nv_pci_probe_and_init();
  if (rc < 0)
    return rc;

  /* Hopper/Blackwell boot GSP-FMC via FSP Chain-of-Trust without VBIOS FWSEC. */
  if (nv_arch_is_hopper_plus(g_nv_hw.arch))
    return nv_gsp_init(0);

  struct nv_vbios_info vbios;
  rc = nv_vbios_init(&vbios);
  if (rc < 0)
    return rc;

  rc = nv_gsp_init(&vbios);
  nv_vbios_fini(&vbios);
  return rc;
}

#endif /* __x86_64__ */
