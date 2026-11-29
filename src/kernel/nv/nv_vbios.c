#ifdef __x86_64__

#include "nv_priv.h"
#include "nv_internal.h"
#include "frame.h"
#include "kmem.h"

/* Negative errno values returned by VBIOS extraction and FWSEC helpers. */
static constexpr int NV_ERR_IO    = -5;
static constexpr int NV_ERR_NOMEM = -12;
static constexpr int NV_ERR_NODEV = -19;
static constexpr int NV_ERR_INVAL = -22;

/* Common byte-lane and word-alignment constants. */
static constexpr uint32_t BYTE_SHIFT_1     = 8U;
static constexpr uint32_t BYTE_SHIFT_2     = 16U;
static constexpr uint32_t BYTE_SHIFT_3     = 24U;
static constexpr uint32_t DWORD_BYTES      = 4U;
static constexpr uint32_t DWORD_ALIGN_MASK = 3U;
static constexpr uint32_t MASK_U8          = 0xFFU;
static constexpr uint32_t MASK_U16         = 0xFFFFU;
static constexpr int      U32_BITS         = 32;

/* PROM BAR0 window, ROM shadow control, and IFR (Init From ROM) headers. */
static constexpr uint32_t NV_PBUS_PCI_ROM_SHADOW        = 0x088050U;
static constexpr uint32_t NV_PBUS_PCI_ROM_SHADOW_ENABLE = 0x00000001U;
static constexpr uint32_t NV_PROM_BASE                  = 0x300000U;
static constexpr uint32_t NV_PROM_WINDOW_SIZE           = 0x100000U;
static constexpr uint32_t NV_VBIOS_MAX_SIZE             = 0x100000U;
static constexpr uint32_t NV_IFR_NVGI_SIG               = 0x4947564EU; /* "NVGI" */
static constexpr uint32_t NV_IFR_RFRD_SIG               = 0x44524652U; /* "RFRD" */
static constexpr uint32_t NV_IFR_NVGI_HDR1_OFF          = 4U;
static constexpr uint32_t NV_IFR_NVGI_HDR2_OFF          = 8U;
static constexpr uint32_t NV_IFR_NVGI_VER_SHIFT         = 8U;
static constexpr uint8_t  NV_IFR_NVGI_VER_1             = 1U;
static constexpr uint8_t  NV_IFR_NVGI_VER_2             = 2U;
static constexpr uint8_t  NV_IFR_NVGI_VER_3             = 3U;
static constexpr uint32_t NV_IFR_NVGI_V12_SIZE_SHIFT    = 16U;
static constexpr uint32_t NV_IFR_NVGI_V12_SIZE_MASK     = 0x7FFFU;
static constexpr uint32_t NV_IFR_NVGI_V12_ROM_PTR_OFF   = 4U;
static constexpr uint32_t NV_IFR_NVGI_V3_SIZE_MASK      = 0x000FFFFFU;
static constexpr uint32_t NV_IFR_RFRD_DIR_BIAS          = 4096U;
static constexpr uint32_t NV_IFR_RFRD_ROM_OFF           = 8U;

/* PRAMIN VBIOS fallback registers (display fuse status and VGA workspace). */
static constexpr uint32_t NV_DISP_FUSE_STATUS_REG      = 0x820C04U;
static constexpr uint32_t NV_DISP_FUSE_DISABLED_BIT    = 0x00000001U;
static constexpr uint32_t NV_PDISP_VGA_WORKSPACE_BASE  = 0x625F04U;
static constexpr uint32_t NV_VGA_WS_VALID_BIT          = 0x00000008U;
static constexpr uint32_t NV_VGA_WS_TARGET_MASK        = 0x00000003U;
static constexpr uint32_t NV_VGA_WS_TARGET_VRAM        = 0x00000001U;
static constexpr uint32_t NV_VGA_WS_ADDR_MASK          = 0xFFFFFF00U;
static constexpr uint32_t NV_VGA_WS_ADDR_SHIFT         = 8U;
static constexpr uint32_t NV_BAR0_WIN_SHIFT            = 16U;
static constexpr uint64_t NV_PRAMIN_VBIOS_FALLBACK_OFF = 0xF0000ULL;

/* PCI Expansion ROM, PCIR, and NVIDIA NPDE multi-image header layout. */
static constexpr int      PCI_ROM_MAX_IMAGES      = 16;
static constexpr uint32_t PCI_ROM_SECTOR_SIZE     = 0x200U;
static constexpr uint32_t PCI_ROM_HDR_CHUNK       = 0x1000U;
static constexpr uint16_t PCI_ROM_SIG_STD         = 0xAA55U;
static constexpr uint16_t PCI_ROM_SIG_NBSI        = 0xBB77U;
static constexpr uint16_t PCI_ROM_SIG_NV          = 0x4E56U;
static constexpr uint32_t PCI_ROM_PCIR_PTR_OFF    = 0x18U;
static constexpr uint32_t PCI_PCIR_MIN_SIZE       = 0x18U;
static constexpr uint32_t PCI_PCIR_SIG_PCIR       = 0x52494350U; /* "PCIR" */
static constexpr uint32_t PCI_PCIR_SIG_RGIS       = 0x53494752U; /* "RGIS" */
static constexpr uint32_t PCI_PCIR_SIG_NPDS       = 0x5344504EU; /* "NPDS" */
static constexpr uint32_t PCI_PCIR_LEN_OFF        = 0x0AU;
static constexpr uint32_t PCI_PCIR_IMG_LEN_OFF    = 0x10U;
static constexpr uint32_t PCI_PCIR_CODE_TYPE_OFF  = 0x14U;
static constexpr uint32_t PCI_PCIR_INDICATOR_OFF  = 0x15U;
static constexpr uint8_t  PCI_PCIR_IND_LAST_IMAGE = 0x80U;
static constexpr uint8_t  PCI_ROM_TYPE_NBSI       = 0x70U;
static constexpr uint8_t  PCI_ROM_TYPE_NV_EXT     = 0xE0U;
static constexpr uint32_t PCI_NPDE_ALIGN_MASK     = 0x0FU;
static constexpr uint32_t PCI_NPDE_MIN_SIZE       = 0x10U;
static constexpr uint32_t PCI_NPDE_SIG            = 0x4544504EU; /* "NPDE" */
static constexpr uint32_t PCI_NPDE_IMG_LEN_OFF    = 0x08U;
static constexpr uint32_t PCI_NPDE_INDICATOR_OFF  = 0x0AU;

/* VBIOS BIT (BIOS Information Table) and PMU Falcon lookup table layout. */
static constexpr uint32_t VBIOS_BIT_MAGIC_LEN      = 6U;
static constexpr uint8_t  VBIOS_BIT_MAGIC[VBIOS_BIT_MAGIC_LEN] = {
    0xFFU, 0xB8U, 'B', 'I', 'T', 0x00U
};
static constexpr uint32_t VBIOS_BIT_MIN_SCAN_TAIL  = 16U;
static constexpr uint32_t VBIOS_BIT_TOKEN_SIZE_OFF = 9U;
static constexpr uint32_t VBIOS_BIT_TOKEN_CNT_OFF  = 10U;
static constexpr uint32_t VBIOS_BIT_TOKENS_OFF     = 12U;
static constexpr uint32_t VBIOS_BIT_TOKEN_MIN_LEN  = 6U;
static constexpr uint8_t  VBIOS_BIT_TOKEN_PMU      = 'p';
static constexpr uint32_t VBIOS_BIT_TOKEN_VER_OFF  = 1U;
static constexpr uint32_t VBIOS_BIT_TOKEN_LEN_OFF  = 2U;
static constexpr uint32_t VBIOS_BIT_TOKEN_PTR_OFF  = 4U;
static constexpr uint8_t  VBIOS_BIT_PMU_VER        = 2U;
static constexpr uint16_t VBIOS_BIT_PMU_MIN_LEN    = 4U;
static constexpr uint32_t VBIOS_PMU_HDR_MIN_SIZE   = 4U;
static constexpr uint32_t VBIOS_PMU_HDR_LEN_OFF    = 1U;
static constexpr uint32_t VBIOS_PMU_REC_LEN_OFF    = 2U;
static constexpr uint32_t VBIOS_PMU_REC_CNT_OFF    = 3U;
static constexpr uint32_t VBIOS_PMU_REC_MIN_SIZE   = 6U;
static constexpr uint8_t  VBIOS_PMU_APP_FWSEC      = 0x85U;
static constexpr uint32_t VBIOS_PMU_REC_PTR_OFF    = 2U;

/* FWSEC-FRTS descriptor, PKC signature, DMEMMAPPER, and Falcon execution constants. */
static constexpr uint32_t NVFW_FALCON_APPIF_ID_DMEMMAPPER   = 0x00000004U;
static constexpr uint32_t NVFW_FALCON_APPIF_DMEMMAPPER_FRTS = 0x00000015U;
static constexpr uint32_t NVFW_FRTS_CMD_REGION_TYPE_FB      = 0x00000002U;
static constexpr uint8_t  NVFW_APPIF_VER_1                  = 1U;
static constexpr uint32_t NVFW_FRTS_READ_VBIOS_VER          = 1U;
static constexpr uint32_t NVFW_FRTS_READ_VBIOS_FLAGS        = 2U;
static constexpr uint32_t NVFW_FRTS_REGION_VER              = 1U;
static constexpr uint32_t NVFW_FRTS_PAGE_SHIFT              = 12U;

static constexpr uint16_t NV_FWSEC_ENGINE_ID_GSP_BIT     = 0x0400U;
static constexpr uint32_t NV_FUSE_OPT_FPF_GSP_UCODE_BASE = 0x8241C0U;
static constexpr uint32_t NV_FLCN_DESC_HDR_VALID_BIT     = 1U;
static constexpr uint32_t NV_FLCN_DESC_HDR_VER_SHIFT     = 8U;
static constexpr uint32_t NV_FLCN_DESC_HDR_SIZE_SHIFT    = 16U;
static constexpr uint32_t NV_FLCN_DESC_VER_V3            = 3U;
static constexpr uint32_t NV_FLCN_DMA_ALIGN_MASK         = 255U;
static constexpr uint32_t NV_FWSEC_DESC_V3_HDR_SIZE      = 0x2CU;
static constexpr uint32_t NV_FWSEC_PKC_SIG_DWORDS        = 96U;
static constexpr uint32_t NV_FWSEC_PKC_SIG_BYTES         = NV_FWSEC_PKC_SIG_DWORDS * DWORD_BYTES;

static constexpr uint32_t NV_FLCN_DMACTL_OFF             = 0x10CU;
static constexpr uint32_t NV_FLCN_FBIF_TRANSCFG0_OFF     = 0x600U;
static constexpr uint32_t NV_FLCN_FBIF_TRANSCFG_MASK     = 0x00010007U;
static constexpr uint32_t NV_FLCN_FBIF_TRANSCFG_PHYS_SYS = 0x00000005U;
static constexpr uint32_t NV_FLCN_FBIF_CTL_OFF           = 0x624U;
static constexpr uint32_t NV_FLCN_FBIF_CTL_ALLOW_PHYS    = 0x00000080U;
static constexpr uint32_t NV_FLCN_GSP_ADDR2_OFF          = 0x1000U;
static constexpr uint32_t NV_FWSEC_FRTS_TIMEOUT_MS       = 2000U;

static constexpr uint32_t NV_PBUS_SW_SCRATCH_BASE        = 0x001400U;
static constexpr uint32_t NV_PBUS_SW_SCRATCH_FRTS_IDX    = 0x0EU;
static constexpr uint32_t NV_FRTS_ERR_SHIFT              = 16U;

static inline uint8_t vb_rd8(const uint8_t *d, uint32_t off) {
  return d[off];
}

static inline uint16_t vb_rd16(const uint8_t *d, uint32_t off) {
  return (uint16_t)d[off] | ((uint16_t)d[off + 1] << BYTE_SHIFT_1);
}

static inline uint32_t vb_rd32(const uint8_t *d, uint32_t off) {
  return (uint32_t)d[off] |
         ((uint32_t)d[off + 1] << BYTE_SHIFT_1) |
         ((uint32_t)d[off + 2] << BYTE_SHIFT_2) |
         ((uint32_t)d[off + 3] << BYTE_SHIFT_3);
}

static inline void vb_wr32(uint8_t *d, uint32_t off, uint32_t val) {
  d[off + 0] = (uint8_t)(val & MASK_U8);
  d[off + 1] = (uint8_t)((val >> BYTE_SHIFT_1) & MASK_U8);
  d[off + 2] = (uint8_t)((val >> BYTE_SHIFT_2) & MASK_U8);
  d[off + 3] = (uint8_t)((val >> BYTE_SHIFT_3) & MASK_U8);
}

/*
 * FWSEC v3 ucode descriptor embedded in the VBIOS PMU table (0x2C bytes).
 * Immediately followed in VBIOS by `SignatureCount` 384-byte RSA-3K PKC
 * signatures; the raw IMEM+DMEM image starts at `fwsec_desc_off + desc_size`
 * (where `desc_size` is carried in Hdr[31:16]).
 */
struct nv_falcon_ucode_desc_v3 {
  uint32_t Hdr;
  uint32_t StoredSize;
  uint32_t PKCDataOffset;
  uint32_t InterfaceOffset;
  uint32_t IMEMPhysBase;
  uint32_t IMEMLoadSize;
  uint32_t IMEMVirtBase;
  uint32_t DMEMPhysBase;
  uint32_t DMEMLoadSize;
  uint16_t EngineIdMask;
  uint8_t  UcodeId;
  uint8_t  SignatureCount;
  uint16_t SignatureVersions;
  uint16_t Reserved;
} __attribute__((packed));

/* Application Interface (APPIF) table header and entries inside FWSEC DMEM. */
struct nv_appif_hdr_v1 {
  uint8_t ver;
  uint8_t hdr;
  uint8_t len;
  uint8_t cnt;
} __attribute__((packed));

struct nv_appif_v1 {
  uint32_t id;
  uint32_t dmem_base;
} __attribute__((packed));

/* DMEMMAPPER v3 control block patched in DMEM to request the FRTS command. */
struct nv_dmemmapper_v3 {
  uint32_t signature;
  uint16_t version;
  uint16_t size;
  uint32_t cmd_in_buffer_offset;
  uint32_t cmd_in_buffer_size;
  uint32_t cmd_out_buffer_offset;
  uint32_t cmd_out_buffer_size;
  uint32_t nvf_img_data_buffer_offset;
  uint32_t nvf_img_data_buffer_size;
  uint32_t printf_buffer_hdr;
  uint32_t ucode_build_time_stamp;
  uint32_t ucode_signature;
  uint32_t init_cmd;
  uint32_t ucode_feature;
  uint32_t ucode_cmd_mask0;
  uint32_t ucode_cmd_mask1;
  uint32_t multi_tgt_tbl;
} __attribute__((packed));

/* FRTS command payload written at `dm.cmd_in_buffer_offset` to set up WPR2. */
struct nv_fwsec_frts_cmd {
  struct {
    uint32_t ver;
    uint32_t hdr;
    uint64_t addr;
    uint32_t size;
    uint32_t flags;
  } __attribute__((packed)) read_vbios;
  struct {
    uint32_t ver;
    uint32_t hdr;
    uint32_t addr;
    uint32_t size;
    uint32_t type;
  } __attribute__((packed)) frts_region;
} __attribute__((packed));

static void prom_read_dwords(uint32_t prom_off, uint8_t *dst, uint32_t len) {
  for (uint32_t i = 0; i < len; i += DWORD_BYTES) {
    uint32_t v = nv_rd32(NV_PROM_BASE + prom_off + i);
    vb_wr32(dst, i, v);
  }
}

static int parse_vbios_images_prom(uint32_t base_off, struct nv_vbios_info *vb) {
  uint32_t max_bytes = NV_PROM_WINDOW_SIZE - base_off;
  if (max_bytes > NV_VBIOS_MAX_SIZE)
    max_bytes = NV_VBIOS_MAX_SIZE;

  struct nv_dma_buf buf;
  if (nv_dma_alloc(&buf, max_bytes) < 0)
    return NV_ERR_NOMEM;

  uint32_t total = 0;
  uint32_t img_off = 0;
  uint32_t image0_size = 0;
  uint32_t imaged_addr = 0;
  for (int idx = 0; idx < PCI_ROM_MAX_IMAGES; idx++) {
    if (img_off + PCI_ROM_SECTOR_SIZE > max_bytes)
      break;
    uint32_t hdr_chunk =
        (max_bytes - img_off < PCI_ROM_HDR_CHUNK) ? (max_bytes - img_off) : PCI_ROM_HDR_CHUNK;
    prom_read_dwords(base_off + img_off, buf.virt + img_off, hdr_chunk);

    uint16_t sig = vb_rd16(buf.virt, img_off);
    if (sig != PCI_ROM_SIG_STD && sig != PCI_ROM_SIG_NBSI && sig != PCI_ROM_SIG_NV)
      break;

    uint16_t pcir_rel = vb_rd16(buf.virt, img_off + PCI_ROM_PCIR_PTR_OFF);
    if (!pcir_rel || img_off + pcir_rel + PCI_PCIR_MIN_SIZE > img_off + hdr_chunk)
      break;

    uint32_t pcir_off = img_off + pcir_rel;
    uint32_t pcir_sig = vb_rd32(buf.virt, pcir_off);
    if (pcir_sig != PCI_PCIR_SIG_PCIR && pcir_sig != PCI_PCIR_SIG_RGIS &&
        pcir_sig != PCI_PCIR_SIG_NPDS)
      break;

    uint16_t pcir_len = vb_rd16(buf.virt, pcir_off + PCI_PCIR_LEN_OFF);
    uint32_t image_size =
        (uint32_t)vb_rd16(buf.virt, pcir_off + PCI_PCIR_IMG_LEN_OFF) * PCI_ROM_SECTOR_SIZE;
    uint8_t image_type = vb_rd8(buf.virt, pcir_off + PCI_PCIR_CODE_TYPE_OFF);
    uint8_t last = vb_rd8(buf.virt, pcir_off + PCI_PCIR_INDICATOR_OFF) & PCI_PCIR_IND_LAST_IMAGE;

    /* Non-NBSI images may carry an aligned NVIDIA NPDE extension overriding size/last. */
    if (image_type != PCI_ROM_TYPE_NBSI) {
      uint32_t npde_off = (pcir_off + pcir_len + PCI_NPDE_ALIGN_MASK) & ~PCI_NPDE_ALIGN_MASK;
      if (npde_off + PCI_NPDE_MIN_SIZE <= img_off + hdr_chunk &&
          vb_rd32(buf.virt, npde_off) == PCI_NPDE_SIG) {
        image_size =
            (uint32_t)vb_rd16(buf.virt, npde_off + PCI_NPDE_IMG_LEN_OFF) * PCI_ROM_SECTOR_SIZE;
        last = vb_rd8(buf.virt, npde_off + PCI_NPDE_INDICATOR_OFF) & PCI_PCIR_IND_LAST_IMAGE;
      }
    } else {
      last = 1;
    }

    if (image_size == 0 || img_off + image_size > max_bytes)
      break;

    if (idx == 0)
      image0_size = image_size;
    else if (!imaged_addr && image_type == PCI_ROM_TYPE_NV_EXT)
      imaged_addr = img_off;

    if (image_size > hdr_chunk) {
      uint32_t rem = (image_size - hdr_chunk + DWORD_ALIGN_MASK) & ~DWORD_ALIGN_MASK;
      prom_read_dwords(base_off + img_off + hdr_chunk,
                       buf.virt + img_off + hdr_chunk, rem);
    }

    total = img_off + image_size;
    img_off = total;
    if (last)
      break;
  }

  if (total == 0) {
    nv_dma_free(&buf);
    return NV_ERR_NODEV;
  }

  vb->data = buf.virt;
  vb->size = total;
  vb->pages = buf.pages;
  vb->image0_size = image0_size;
  vb->imaged_addr = imaged_addr;
  return 0;
}

static int extract_vbios_prom(struct nv_vbios_info *vb) {
  /* Temporarily disable PCI ROM shadowing so BAR0 PROM reads hit SPI flash directly. */
  uint32_t shadow = nv_rd32(NV_PBUS_PCI_ROM_SHADOW);
  nv_wr32(NV_PBUS_PCI_ROM_SHADOW, shadow & ~NV_PBUS_PCI_ROM_SHADOW_ENABLE);
  (void)nv_rd32(NV_PBUS_PCI_ROM_SHADOW);

  uint32_t pci_rom_off = 0;
  uint32_t fixed0 = nv_rd32(NV_PROM_BASE);
  if (fixed0 == NV_IFR_NVGI_SIG) {
    uint32_t fixed1 = nv_rd32(NV_PROM_BASE + NV_IFR_NVGI_HDR1_OFF);
    uint8_t ver = (uint8_t)((fixed1 >> NV_IFR_NVGI_VER_SHIFT) & MASK_U8);
    if (ver == NV_IFR_NVGI_VER_1 || ver == NV_IFR_NVGI_VER_2) {
      uint32_t data_size = (fixed1 >> NV_IFR_NVGI_V12_SIZE_SHIFT) & NV_IFR_NVGI_V12_SIZE_MASK;
      pci_rom_off = nv_rd32(NV_PROM_BASE + data_size + NV_IFR_NVGI_V12_ROM_PTR_OFF);
    } else if (ver == NV_IFR_NVGI_VER_3) {
      uint32_t fixed2 = nv_rd32(NV_PROM_BASE + NV_IFR_NVGI_HDR2_OFF);
      uint32_t data_size = fixed2 & NV_IFR_NVGI_V3_SIZE_MASK;
      uint32_t dir_off = nv_rd32(NV_PROM_BASE + data_size) + NV_IFR_RFRD_DIR_BIAS;
      if (dir_off < NV_PROM_WINDOW_SIZE &&
          nv_rd32(NV_PROM_BASE + dir_off) == NV_IFR_RFRD_SIG) {
        pci_rom_off = nv_rd32(NV_PROM_BASE + dir_off + NV_IFR_RFRD_ROM_OFF);
      } else {
        nv_wr32(NV_PBUS_PCI_ROM_SHADOW, shadow | NV_PBUS_PCI_ROM_SHADOW_ENABLE);
        return NV_ERR_NODEV;
      }
    } else {
      nv_wr32(NV_PBUS_PCI_ROM_SHADOW, shadow | NV_PBUS_PCI_ROM_SHADOW_ENABLE);
      return NV_ERR_NODEV;
    }
    if (pci_rom_off >= NV_PROM_WINDOW_SIZE ||
        (nv_rd32(NV_PROM_BASE + pci_rom_off) & MASK_U16) != PCI_ROM_SIG_STD) {
      nv_wr32(NV_PBUS_PCI_ROM_SHADOW, shadow | NV_PBUS_PCI_ROM_SHADOW_ENABLE);
      return NV_ERR_NODEV;
    }
  }

  int rc = parse_vbios_images_prom(pci_rom_off, vb);
  nv_wr32(NV_PBUS_PCI_ROM_SHADOW, shadow | NV_PBUS_PCI_ROM_SHADOW_ENABLE);
  return rc;
}

static int extract_vbios_pramin(struct nv_vbios_info *vb) {
  uint32_t disp_stat = nv_rd32(NV_DISP_FUSE_STATUS_REG);
  if (disp_stat & NV_DISP_FUSE_DISABLED_BIT)
    return NV_ERR_NODEV;

  uint32_t vga = nv_rd32(NV_PDISP_VGA_WORKSPACE_BASE);
  if (!(vga & NV_VGA_WS_VALID_BIT) || (vga & NV_VGA_WS_TARGET_MASK) != NV_VGA_WS_TARGET_VRAM)
    return NV_ERR_NODEV;

  uint64_t fb_addr = (uint64_t)(vga & NV_VGA_WS_ADDR_MASK) << NV_VGA_WS_ADDR_SHIFT;
  if (!fb_addr)
    fb_addr = ((uint64_t)nv_rd32(NV_PBUS_BAR0_WINDOW) << NV_BAR0_WIN_SHIFT) +
              NV_PRAMIN_VBIOS_FALLBACK_OFF;

  struct nv_dma_buf buf;
  if (nv_dma_alloc(&buf, NV_VBIOS_MAX_SIZE) < 0)
    return NV_ERR_NOMEM;

  nv_pramin_read(fb_addr, buf.virt, PCI_ROM_HDR_CHUNK);
  uint16_t sig = vb_rd16(buf.virt, 0);
  if (sig != PCI_ROM_SIG_STD) {
    nv_dma_free(&buf);
    return NV_ERR_NODEV;
  }

  uint32_t total = 0;
  uint32_t img_off = 0;
  uint32_t image0_size = 0;
  uint32_t imaged_addr = 0;
  for (int idx = 0; idx < PCI_ROM_MAX_IMAGES; idx++) {
    nv_pramin_read(fb_addr + img_off, buf.virt + img_off, PCI_ROM_HDR_CHUNK);
    uint16_t isig = vb_rd16(buf.virt, img_off);
    if (isig != PCI_ROM_SIG_STD && isig != PCI_ROM_SIG_NBSI && isig != PCI_ROM_SIG_NV)
      break;
    uint16_t pcir_rel = vb_rd16(buf.virt, img_off + PCI_ROM_PCIR_PTR_OFF);
    uint32_t pcir_off = img_off + pcir_rel;
    if (!pcir_rel || pcir_off + PCI_PCIR_MIN_SIZE > img_off + PCI_ROM_HDR_CHUNK)
      break;
    uint16_t pcir_len = vb_rd16(buf.virt, pcir_off + PCI_PCIR_LEN_OFF);
    uint32_t sz =
        (uint32_t)vb_rd16(buf.virt, pcir_off + PCI_PCIR_IMG_LEN_OFF) * PCI_ROM_SECTOR_SIZE;
    uint8_t itype = vb_rd8(buf.virt, pcir_off + PCI_PCIR_CODE_TYPE_OFF);
    uint8_t last = vb_rd8(buf.virt, pcir_off + PCI_PCIR_INDICATOR_OFF) & PCI_PCIR_IND_LAST_IMAGE;
    if (itype != PCI_ROM_TYPE_NBSI) {
      uint32_t npde_off = (pcir_off + pcir_len + PCI_NPDE_ALIGN_MASK) & ~PCI_NPDE_ALIGN_MASK;
      if (npde_off + PCI_NPDE_MIN_SIZE <= img_off + PCI_ROM_HDR_CHUNK &&
          vb_rd32(buf.virt, npde_off) == PCI_NPDE_SIG) {
        sz = (uint32_t)vb_rd16(buf.virt, npde_off + PCI_NPDE_IMG_LEN_OFF) * PCI_ROM_SECTOR_SIZE;
        last = vb_rd8(buf.virt, npde_off + PCI_NPDE_INDICATOR_OFF) & PCI_PCIR_IND_LAST_IMAGE;
      }
    } else {
      last = 1;
    }
    if (!sz || img_off + sz > NV_VBIOS_MAX_SIZE)
      break;
    if (idx == 0)
      image0_size = sz;
    else if (!imaged_addr && itype == PCI_ROM_TYPE_NV_EXT)
      imaged_addr = img_off;
    if (sz > PCI_ROM_HDR_CHUNK)
      nv_pramin_read(fb_addr + img_off + PCI_ROM_HDR_CHUNK,
                     buf.virt + img_off + PCI_ROM_HDR_CHUNK,
                     sz - PCI_ROM_HDR_CHUNK);
    total = img_off + sz;
    img_off = total;
    if (last)
      break;
  }

  if (!total) {
    nv_dma_free(&buf);
    return NV_ERR_NODEV;
  }

  vb->data = buf.virt;
  vb->size = total;
  vb->pages = buf.pages;
  vb->image0_size = image0_size;
  vb->imaged_addr = imaged_addr;
  return 0;
}

static int vb_memeq(const uint8_t *a, const uint8_t *b, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    if (a[i] != b[i])
      return 0;
  }
  return 1;
}

/*
 * Translate a logical VBIOS offset into the concatenated multi-image PROM
 * buffer. BIT/PMU tables assume the NVIDIA extended Falcon image (code type
 * 0xE0) sits immediately after Image 0, ignoring any intervening UEFI/GOP
 * expansion ROM images. Offsets >= image0_size therefore map to imaged_addr.
 */
static uint32_t vb_xlate(const struct nv_vbios_info *vb, uint32_t addr) {
  if (vb->imaged_addr && addr >= vb->image0_size) {
    addr -= vb->image0_size;
    addr += vb->imaged_addr;
  }
  return addr;
}

static void vb_log_geom(const struct nv_vbios_info *vb, uint32_t pmu_raw,
                        uint32_t pmu_xl, uint32_t desc_raw, uint32_t desc_xl) {
  uart_puts("size=");
  print_int((int)vb->size);
  uart_puts(" img0=0x");
  uart_print_hex(vb->image0_size);
  uart_puts(" imgd=0x");
  uart_print_hex(vb->imaged_addr);
  uart_puts(" BIT=0x");
  uart_print_hex(vb->bit_offset);
  uart_puts(" pmu=0x");
  uart_print_hex(pmu_raw);
  uart_puts("->0x");
  uart_print_hex(pmu_xl);
  uart_puts(" desc=0x");
  uart_print_hex(desc_raw);
  uart_puts("->0x");
  uart_print_hex(desc_xl);
}

static int find_bit_and_fwsec(struct nv_vbios_info *vb) {
  uint32_t bit_off = 0;

  for (uint32_t off = 0; off + VBIOS_BIT_MIN_SCAN_TAIL <= vb->size; off++) {
    if (vb_memeq(vb->data + off, VBIOS_BIT_MAGIC, VBIOS_BIT_MAGIC_LEN)) {
      bit_off = off;
      break;
    }
  }
  if (!bit_off) {
    uart_puts("[NV] FAIL: VBIOS BIT header not found (");
    vb_log_geom(vb, 0, 0, 0, 0);
    uart_puts(")\n");
    return NV_ERR_INVAL;
  }
  vb->bit_offset = bit_off;

  uint8_t entry_len = vb_rd8(vb->data, bit_off + VBIOS_BIT_TOKEN_SIZE_OFF);
  uint8_t entries = vb_rd8(vb->data, bit_off + VBIOS_BIT_TOKEN_CNT_OFF);
  uint32_t e = bit_off + VBIOS_BIT_TOKENS_OFF;
  uint32_t pmu_raw = 0;
  uint32_t pmu_tbl = 0;

  for (uint8_t i = 0; i < entries && e + VBIOS_BIT_TOKEN_MIN_LEN <= vb->size;
       i++, e += entry_len) {
    if (vb_rd8(vb->data, e) == VBIOS_BIT_TOKEN_PMU) {
      uint8_t ver = vb_rd8(vb->data, e + VBIOS_BIT_TOKEN_VER_OFF);
      uint16_t len = vb_rd16(vb->data, e + VBIOS_BIT_TOKEN_LEN_OFF);
      uint16_t off = vb_rd16(vb->data, e + VBIOS_BIT_TOKEN_PTR_OFF);
      uint32_t off_xl = vb_xlate(vb, (uint32_t)off);
      if (ver == VBIOS_BIT_PMU_VER && len >= VBIOS_BIT_PMU_MIN_LEN &&
          off_xl + DWORD_BYTES <= vb->size) {
        pmu_raw = vb_rd32(vb->data, off_xl);
        pmu_tbl = vb_xlate(vb, pmu_raw);
      }
      break;
    }
  }
  if (!pmu_tbl || pmu_tbl + VBIOS_PMU_HDR_MIN_SIZE > vb->size) {
    uart_puts("[NV] FAIL: BIT 'p' PMU table not found (");
    vb_log_geom(vb, pmu_raw, pmu_tbl, 0, 0);
    uart_puts(")\n");
    return NV_ERR_INVAL;
  }

  uint8_t hdr_len = vb_rd8(vb->data, pmu_tbl + VBIOS_PMU_HDR_LEN_OFF);
  uint8_t rec_len = vb_rd8(vb->data, pmu_tbl + VBIOS_PMU_REC_LEN_OFF);
  uint8_t rec_cnt = vb_rd8(vb->data, pmu_tbl + VBIOS_PMU_REC_CNT_OFF);
  uint32_t last_desc_raw = 0, last_desc_xl = 0;

  for (uint8_t i = 0; i < rec_cnt; i++) {
    uint32_t rec = pmu_tbl + hdr_len + (uint32_t)i * rec_len;
    if (rec + VBIOS_PMU_REC_MIN_SIZE > vb->size)
      break;
    if (vb_rd8(vb->data, rec) == VBIOS_PMU_APP_FWSEC) {
      last_desc_raw = vb_rd32(vb->data, rec + VBIOS_PMU_REC_PTR_OFF);
      last_desc_xl = vb_xlate(vb, last_desc_raw);
      if (last_desc_xl + sizeof(struct nv_falcon_ucode_desc_v3) <= vb->size) {
        vb->fwsec_desc_off = last_desc_xl;
        uart_puts("[NV] VBIOS loaded: ");
        vb_log_geom(vb, pmu_raw, pmu_tbl, last_desc_raw, last_desc_xl);
        uart_puts("\n");
        return 0;
      }
    }
  }

  uart_puts("[NV] FAIL: FWSEC PMU entry (0x85) not found in VBIOS (");
  vb_log_geom(vb, pmu_raw, pmu_tbl, last_desc_raw, last_desc_xl);
  uart_puts(")\n");
  return NV_ERR_INVAL;
}

int nv_vbios_init(struct nv_vbios_info *vb) {
  memset(vb, 0, sizeof(*vb));
  int rc = extract_vbios_prom(vb);
  if (rc < 0)
    rc = extract_vbios_pramin(vb);
  if (rc < 0) {
    uart_puts("[NV] FAIL: could not extract VBIOS from PROM or PRAMIN\n");
    return rc;
  }

  rc = find_bit_and_fwsec(vb);
  if (rc < 0) {
    nv_vbios_fini(vb);
    return rc;
  }

  return 0;
}

void nv_vbios_fini(struct nv_vbios_info *vb) {
  if (!vb || !vb->data)
    return;
  uint64_t phys = virt_to_phys(vb->data);
  for (uint32_t i = 0; i < vb->pages; i++)
    frame_free(phys + (uint64_t)i * FRAME_SIZE);
  memset(vb, 0, sizeof(*vb));
}

static int fls32(uint32_t x) {
  int r = 0;
  while (x) {
    r++;
    x >>= 1;
  }
  return r;
}

/*
 * Map the per-ucode FPF fuse version bitmask to an index in the packed VBIOS
 * PKC signature array. Checks Linux/Nouveau's BIT(fls(fuse)) convention first,
 * falling back to BIT(fls(fuse) - 1), then counts set bits below the matched
 * version in `sig_vers`.
 */
static int fwsec_select_sig_idx(uint16_t engine_id, uint8_t ucode_id,
                                uint16_t sig_vers) {
  if (!(engine_id & NV_FWSEC_ENGINE_ID_GSP_BIT)) {
    uart_puts("[NV] FAIL: unexpected FWSEC engine_id\n");
    return NV_ERR_INVAL;
  }
  uint32_t reg_fuse =
      nv_rd32(NV_FUSE_OPT_FPF_GSP_UCODE_BASE + ((uint32_t)ucode_id - 1U) * DWORD_BYTES);
  int bit_pos = fls32(reg_fuse);
  uint32_t fuse_bit = bit_pos ? (1U << (bit_pos - 1)) : 0;
  uint32_t lnx_bit = (bit_pos >= 0 && bit_pos < U32_BITS) ? (1U << bit_pos) : 0;
  uint32_t target = (lnx_bit & sig_vers) ? lnx_bit : fuse_bit;
  if (!(target & sig_vers)) {
    uart_puts("[NV] FAIL: FWSEC fuse mismatch reg=");
    uart_print_hex(reg_fuse);
    uart_puts(" mask=");
    uart_print_hex(sig_vers);
    uart_puts("\n");
    return NV_ERR_INVAL;
  }

  int idx = 0;
  uint32_t sig_mask = sig_vers;
  while (!(target & sig_mask & 1U)) {
    idx += (int)(sig_mask & 1U);
    target >>= 1;
    sig_mask >>= 1;
  }
  return idx;
}

/*
 * Parse the VBIOS FWSEC v3 descriptor, patch the fuse-matched RSA-3K PKC
 * signature and DMEMMAPPER FRTS command (targeting `frts_addr`/`frts_size`
 * in 4 KiB pages), then execute FWSEC-FRTS in Heavy-Secure mode on the GSP
 * Falcon to carve and lock WPR2 in VRAM (`NV_PFB_PRI_MMU_WPR2_ADDR_LO/HI`).
 */
int nv_fwsec_run_frts(struct nv_vbios_info *vb, uint64_t frts_addr,
                      uint32_t frts_size) {
  if (!vb || !vb->data || !vb->fwsec_desc_off)
    return NV_ERR_INVAL;

  const uint8_t *desc_ptr = vb->data + vb->fwsec_desc_off;
  uint32_t hdr = vb_rd32(desc_ptr, 0);
  if (!(hdr & NV_FLCN_DESC_HDR_VALID_BIT))
    return NV_ERR_INVAL;
  uint32_t desc_size = (hdr >> NV_FLCN_DESC_HDR_SIZE_SHIFT) & MASK_U16;
  uint32_t desc_ver = (hdr >> NV_FLCN_DESC_HDR_VER_SHIFT) & MASK_U8;
  if (desc_ver != NV_FLCN_DESC_VER_V3) {
    uart_puts("[NV] FAIL: expected FWSEC desc v3 on AD102, got v");
    print_int((int)desc_ver);
    uart_puts("\n");
    return NV_ERR_INVAL;
  }

  struct nv_falcon_ucode_desc_v3 desc;
  memcpy(&desc, desc_ptr, sizeof(desc));

  uint32_t raw_off = vb->fwsec_desc_off + desc_size;
  uint32_t dmem_alloc = (desc.DMEMLoadSize + NV_FLCN_DMA_ALIGN_MASK) & ~NV_FLCN_DMA_ALIGN_MASK;
  uint32_t img_size = desc.IMEMLoadSize + dmem_alloc;
  if (raw_off + desc.IMEMLoadSize + desc.DMEMLoadSize > vb->size)
    return NV_ERR_INVAL;

  struct nv_dma_buf fw_img;
  if (nv_dma_alloc(&fw_img, img_size) < 0)
    return NV_ERR_NOMEM;

  memcpy(fw_img.virt, vb->data + raw_off, desc.IMEMLoadSize + desc.DMEMLoadSize);

  /* Patch PKC signature from the VBIOS signature array immediately following desc (0x2C). */
  int sig_idx = fwsec_select_sig_idx(desc.EngineIdMask, desc.UcodeId,
                                     desc.SignatureVersions);
  if (sig_idx < 0 || sig_idx >= desc.SignatureCount) {
    nv_dma_free(&fw_img);
    return NV_ERR_INVAL;
  }

  uint32_t sig_src_off =
      vb->fwsec_desc_off + NV_FWSEC_DESC_V3_HDR_SIZE + (uint32_t)sig_idx * NV_FWSEC_PKC_SIG_BYTES;
  uint32_t sig_dst_off = desc.IMEMLoadSize + desc.PKCDataOffset;
  if (sig_src_off + NV_FWSEC_PKC_SIG_BYTES > vb->size ||
      sig_dst_off + NV_FWSEC_PKC_SIG_BYTES > img_size) {
    nv_dma_free(&fw_img);
    return NV_ERR_INVAL;
  }
  memcpy(fw_img.virt + sig_dst_off, vb->data + sig_src_off, NV_FWSEC_PKC_SIG_BYTES);

  /* Locate the DMEMMAPPER app interface in DMEM and populate the FRTS command buffer. */
  uint32_t dmem_base_img = desc.IMEMLoadSize;
  uint8_t *dmem = fw_img.virt + dmem_base_img;
  struct nv_appif_hdr_v1 ahdr;
  memcpy(&ahdr, dmem + desc.InterfaceOffset, sizeof(ahdr));
  if (ahdr.ver != NVFW_APPIF_VER_1) {
    nv_dma_free(&fw_img);
    return NV_ERR_INVAL;
  }

  int patched = 0;
  for (uint8_t i = 0; i < ahdr.cnt; i++) {
    uint32_t aoff = desc.InterfaceOffset + ahdr.hdr + (uint32_t)i * ahdr.len;
    struct nv_appif_v1 app;
    memcpy(&app, dmem + aoff, sizeof(app));
    if (app.id != NVFW_FALCON_APPIF_ID_DMEMMAPPER)
      continue;

    struct nv_dmemmapper_v3 dm;
    memcpy(&dm, dmem + app.dmem_base, sizeof(dm));
    dm.init_cmd = NVFW_FALCON_APPIF_DMEMMAPPER_FRTS;
    memcpy(dmem + app.dmem_base, &dm, sizeof(dm));

    struct nv_fwsec_frts_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.read_vbios.ver = NVFW_FRTS_READ_VBIOS_VER;
    cmd.read_vbios.hdr = sizeof(cmd.read_vbios);
    cmd.read_vbios.addr = 0;
    cmd.read_vbios.size = 0;
    cmd.read_vbios.flags = NVFW_FRTS_READ_VBIOS_FLAGS;

    cmd.frts_region.ver = NVFW_FRTS_REGION_VER;
    cmd.frts_region.hdr = sizeof(cmd.frts_region);
    cmd.frts_region.addr = (uint32_t)(frts_addr >> NVFW_FRTS_PAGE_SHIFT);
    cmd.frts_region.size = frts_size >> NVFW_FRTS_PAGE_SHIFT;
    cmd.frts_region.type = NVFW_FRTS_CMD_REGION_TYPE_FB;
    memcpy(dmem + dm.cmd_in_buffer_offset, &cmd, sizeof(cmd));
    patched = 1;
    break;
  }

  if (!patched) {
    nv_dma_free(&fw_img);
    return NV_ERR_INVAL;
  }

  /* Reset GSP falcon, enable physical sysmem FBIF DMA, load IMEM+DMEM, and boot HS. */
  int rc = nv_falcon_reset_and_enable(NV_FLCN_GSP_BASE, 0);
  if (rc == 0) {
    nv_mask32(NV_FLCN_GSP_BASE + NV_FLCN_FBIF_CTL_OFF,
              NV_FLCN_FBIF_CTL_ALLOW_PHYS, NV_FLCN_FBIF_CTL_ALLOW_PHYS);
    nv_wr32(NV_FLCN_GSP_BASE + NV_FLCN_DMACTL_OFF, 0);
    nv_mask32(NV_FLCN_GSP_BASE + NV_FLCN_FBIF_TRANSCFG0_OFF,
              NV_FLCN_FBIF_TRANSCFG_MASK, NV_FLCN_FBIF_TRANSCFG_PHYS_SYS);
    rc = nv_falcon_dma_write(NV_FLCN_GSP_BASE, fw_img.virt, fw_img.phys, 0,
                             NV_FLCN_MEM_IMEM, desc.IMEMPhysBase,
                             desc.IMEMLoadSize, 1);
  }
  if (rc == 0) {
    rc = nv_falcon_dma_write(NV_FLCN_GSP_BASE, fw_img.virt, fw_img.phys,
                             dmem_base_img, NV_FLCN_MEM_DMEM, desc.DMEMPhysBase,
                             dmem_alloc, 0);
  }
  if (rc == 0) {
    uint32_t mbox0 = 0, mbox1 = 0;
    rc = nv_falcon_boot_hs(NV_FLCN_GSP_BASE, NV_FLCN_GSP_ADDR2_OFF, desc.PKCDataOffset,
                           desc.EngineIdMask, desc.UcodeId, 0, 0, 0,
                           &mbox0, &mbox1, NV_FWSEC_FRTS_TIMEOUT_MS);
    nv_falcon_disable(NV_FLCN_GSP_BASE, 0);
  }

  nv_dma_free(&fw_img);
  if (rc < 0) {
    uart_puts("[NV] FAIL: FWSEC-FRTS execution failed\n");
    return rc;
  }

  uint32_t frts_err =
      nv_rd32(NV_PBUS_SW_SCRATCH_BASE + (NV_PBUS_SW_SCRATCH_FRTS_IDX * DWORD_BYTES))
      >> NV_FRTS_ERR_SHIFT;
  uint32_t wpr2_lo = nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_LO);
  uint32_t wpr2_hi = nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI);
  if (frts_err || wpr2_lo == 0U || wpr2_hi <= wpr2_lo) {
    uart_puts("[NV] FAIL: FWSEC-FRTS status=0x");
    uart_print_hex(frts_err);
    uart_puts(" WPR2 LO=0x");
    uart_print_hex(wpr2_lo);
    uart_puts(" HI=0x");
    uart_print_hex(wpr2_hi);
    uart_puts("\n");
    return NV_ERR_IO;
  }

  uart_puts("[NV] FWSEC-FRTS OK: WPR2 LO=0x");
  uart_print_hex(wpr2_lo);
  uart_puts(" HI=0x");
  uart_print_hex(wpr2_hi);
  uart_puts("\n");
  return 0;
}

#endif /* __x86_64__ */
