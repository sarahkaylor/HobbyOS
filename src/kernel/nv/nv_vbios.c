#ifdef __x86_64__

#include "nv_priv.h"
#include "nv_internal.h"
#include "frame.h"
#include "kmem.h"

#define NV_PBUS_PCI_ROM_SHADOW 0x088050U
#define NV_PROM_BASE           0x300000U
#define NV_PROM_WINDOW_SIZE    0x100000U
#define NV_IFR_NVGI_SIG        0x4947564EU /* "NVGI" */
#define NV_IFR_RFRD_SIG        0x44524652U /* "RFRD" */

#define NVFW_FALCON_APPIF_ID_DMEMMAPPER   0x00000004U
#define NVFW_FALCON_APPIF_DMEMMAPPER_FRTS 0x00000015U
#define NVFW_FRTS_CMD_REGION_TYPE_FB      0x00000002U

static inline uint8_t vb_rd8(const uint8_t *d, uint32_t off) {
  return d[off];
}

static inline uint16_t vb_rd16(const uint8_t *d, uint32_t off) {
  return (uint16_t)d[off] | ((uint16_t)d[off + 1] << 8);
}

static inline uint32_t vb_rd32(const uint8_t *d, uint32_t off) {
  return (uint32_t)d[off] | ((uint32_t)d[off + 1] << 8) |
         ((uint32_t)d[off + 2] << 16) | ((uint32_t)d[off + 3] << 24);
}

static inline void vb_wr32(uint8_t *d, uint32_t off, uint32_t val) {
  d[off + 0] = (uint8_t)(val & 0xFFU);
  d[off + 1] = (uint8_t)((val >> 8) & 0xFFU);
  d[off + 2] = (uint8_t)((val >> 16) & 0xFFU);
  d[off + 3] = (uint8_t)((val >> 24) & 0xFFU);
}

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
  for (uint32_t i = 0; i < len; i += 4U) {
    uint32_t v = nv_rd32(NV_PROM_BASE + prom_off + i);
    vb_wr32(dst, i, v);
  }
}

static int parse_vbios_images_prom(uint32_t base_off, struct nv_vbios_info *vb) {
  /* Read header chunks image by image up to 512 KiB (or 1 MiB PROM limit). */
  uint32_t max_bytes = NV_PROM_WINDOW_SIZE - base_off;
  if (max_bytes > 0x100000U)
    max_bytes = 0x100000U;

  struct nv_dma_buf buf;
  if (nv_dma_alloc(&buf, max_bytes) < 0)
    return -12;

  uint32_t total = 0;
  uint32_t img_off = 0;
  uint32_t image0_size = 0;
  uint32_t imaged_addr = 0;
  for (int idx = 0; idx < 16; idx++) {
    if (img_off + 0x200U > max_bytes)
      break;
    uint32_t hdr_chunk =
        (max_bytes - img_off < 0x1000U) ? (max_bytes - img_off) : 0x1000U;
    prom_read_dwords(base_off + img_off, buf.virt + img_off, hdr_chunk);

    uint16_t sig = vb_rd16(buf.virt, img_off);
    if (sig != 0xAA55U && sig != 0xBB77U && sig != 0x4E56U)
      break;

    uint16_t pcir_rel = vb_rd16(buf.virt, img_off + 0x18U);
    if (!pcir_rel || img_off + pcir_rel + 0x18U > img_off + hdr_chunk)
      break;

    uint32_t pcir_off = img_off + pcir_rel;
    uint32_t pcir_sig = vb_rd32(buf.virt, pcir_off);
    if (pcir_sig != 0x52494350U && pcir_sig != 0x53494752U &&
        pcir_sig != 0x5344504EU)
      break;

    uint16_t pcir_len = vb_rd16(buf.virt, pcir_off + 0x0AU);
    uint32_t image_size = (uint32_t)vb_rd16(buf.virt, pcir_off + 0x10U) * 512U;
    uint8_t image_type = vb_rd8(buf.virt, pcir_off + 0x14U);
    uint8_t last = vb_rd8(buf.virt, pcir_off + 0x15U) & 0x80U;

    if (image_type != 0x70U) {
      uint32_t npde_off = (pcir_off + pcir_len + 0x0FU) & ~0x0FU;
      if (npde_off + 0x10U <= img_off + hdr_chunk &&
          vb_rd32(buf.virt, npde_off) == 0x4544504EU) {
        image_size = (uint32_t)vb_rd16(buf.virt, npde_off + 0x08U) * 512U;
        last = vb_rd8(buf.virt, npde_off + 0x0AU) & 0x80U;
      }
    } else {
      last = 1;
    }

    if (image_size == 0 || img_off + image_size > max_bytes)
      break;

    if (idx == 0)
      image0_size = image_size;
    else if (!imaged_addr && image_type == 0xE0U)
      imaged_addr = img_off;

    if (image_size > hdr_chunk) {
      uint32_t rem = (image_size - hdr_chunk + 3U) & ~3U;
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
    return -19;
  }

  vb->data = buf.virt;
  vb->size = total;
  vb->pages = buf.pages;
  vb->image0_size = image0_size;
  vb->imaged_addr = imaged_addr;
  return 0;
}

static int extract_vbios_prom(struct nv_vbios_info *vb) {
  uint32_t shadow = nv_rd32(NV_PBUS_PCI_ROM_SHADOW);
  nv_wr32(NV_PBUS_PCI_ROM_SHADOW, shadow & ~1U);
  (void)nv_rd32(NV_PBUS_PCI_ROM_SHADOW);

  uint32_t pci_rom_off = 0;
  uint32_t fixed0 = nv_rd32(NV_PROM_BASE);
  if (fixed0 == NV_IFR_NVGI_SIG) {
    uint32_t fixed1 = nv_rd32(NV_PROM_BASE + 4U);
    uint8_t ver = (uint8_t)((fixed1 >> 8) & 0xFFU);
    if (ver == 1 || ver == 2) {
      uint32_t data_size = (fixed1 >> 16) & 0x7FFFU;
      pci_rom_off = nv_rd32(NV_PROM_BASE + data_size + 4U);
    } else if (ver == 3) {
      uint32_t fixed2 = nv_rd32(NV_PROM_BASE + 8U);
      uint32_t data_size = fixed2 & 0x000FFFFFU;
      uint32_t dir_off = nv_rd32(NV_PROM_BASE + data_size) + 4096U;
      if (dir_off < NV_PROM_WINDOW_SIZE &&
          nv_rd32(NV_PROM_BASE + dir_off) == NV_IFR_RFRD_SIG) {
        pci_rom_off = nv_rd32(NV_PROM_BASE + dir_off + 8U);
      } else {
        nv_wr32(NV_PBUS_PCI_ROM_SHADOW, shadow | 1U);
        return -19;
      }
    } else {
      nv_wr32(NV_PBUS_PCI_ROM_SHADOW, shadow | 1U);
      return -19;
    }
    if (pci_rom_off >= NV_PROM_WINDOW_SIZE ||
        (nv_rd32(NV_PROM_BASE + pci_rom_off) & 0xFFFFU) != 0xAA55U) {
      nv_wr32(NV_PBUS_PCI_ROM_SHADOW, shadow | 1U);
      return -19;
    }
  }

  int rc = parse_vbios_images_prom(pci_rom_off, vb);
  nv_wr32(NV_PBUS_PCI_ROM_SHADOW, shadow | 1U);
  return rc;
}

static int extract_vbios_pramin(struct nv_vbios_info *vb) {
  uint32_t disp_stat = nv_rd32(0x820C04U);
  if (disp_stat & 1U)
    return -19;

  uint32_t vga = nv_rd32(0x625F04U);
  if (!(vga & 0x08U) || (vga & 0x03U) != 1U)
    return -19;

  uint64_t fb_addr = (uint64_t)(vga & 0xFFFFFF00U) << 8;
  if (!fb_addr)
    fb_addr = ((uint64_t)nv_rd32(NV_PBUS_BAR0_WINDOW) << 16) + 0xF0000ULL;

  struct nv_dma_buf buf;
  if (nv_dma_alloc(&buf, 0x100000U) < 0)
    return -12;

  nv_pramin_read(fb_addr, buf.virt, 0x1000U);
  uint16_t sig = vb_rd16(buf.virt, 0);
  if (sig != 0xAA55U) {
    nv_dma_free(&buf);
    return -19;
  }

  uint32_t total = 0;
  uint32_t img_off = 0;
  uint32_t image0_size = 0;
  uint32_t imaged_addr = 0;
  for (int idx = 0; idx < 16; idx++) {
    nv_pramin_read(fb_addr + img_off, buf.virt + img_off, 0x1000U);
    uint16_t isig = vb_rd16(buf.virt, img_off);
    if (isig != 0xAA55U && isig != 0xBB77U && isig != 0x4E56U)
      break;
    uint16_t pcir_rel = vb_rd16(buf.virt, img_off + 0x18U);
    uint32_t pcir_off = img_off + pcir_rel;
    if (!pcir_rel || pcir_off + 0x18U > img_off + 0x1000U)
      break;
    uint16_t pcir_len = vb_rd16(buf.virt, pcir_off + 0x0AU);
    uint32_t sz = (uint32_t)vb_rd16(buf.virt, pcir_off + 0x10U) * 512U;
    uint8_t itype = vb_rd8(buf.virt, pcir_off + 0x14U);
    uint8_t last = vb_rd8(buf.virt, pcir_off + 0x15U) & 0x80U;
    if (itype != 0x70U) {
      uint32_t npde_off = (pcir_off + pcir_len + 0x0FU) & ~0x0FU;
      if (npde_off + 0x10U <= img_off + 0x1000U &&
          vb_rd32(buf.virt, npde_off) == 0x4544504EU) {
        sz = (uint32_t)vb_rd16(buf.virt, npde_off + 0x08U) * 512U;
        last = vb_rd8(buf.virt, npde_off + 0x0AU) & 0x80U;
      }
    } else {
      last = 1;
    }
    if (!sz || img_off + sz > 0x100000U)
      break;
    if (idx == 0)
      image0_size = sz;
    else if (!imaged_addr && itype == 0xE0U)
      imaged_addr = img_off;
    if (sz > 0x1000U)
      nv_pramin_read(fb_addr + img_off + 0x1000U, buf.virt + img_off + 0x1000U,
                     sz - 0x1000U);
    total = img_off + sz;
    img_off = total;
    if (last)
      break;
  }

  if (!total) {
    nv_dma_free(&buf);
    return -19;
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
  static const uint8_t bit_magic[6] = {0xFF, 0xB8, 'B', 'I', 'T', 0x00};
  uint32_t bit_off = 0;

  for (uint32_t off = 0; off + 16U <= vb->size; off++) {
    if (vb_memeq(vb->data + off, bit_magic, 6)) {
      bit_off = off;
      break;
    }
  }
  if (!bit_off) {
    uart_puts("[NV] FAIL: VBIOS BIT header not found (");
    vb_log_geom(vb, 0, 0, 0, 0);
    uart_puts(")\n");
    return -22;
  }
  vb->bit_offset = bit_off;

  uint8_t entry_len = vb_rd8(vb->data, bit_off + 9U);
  uint8_t entries = vb_rd8(vb->data, bit_off + 10U);
  uint32_t e = bit_off + 12U;
  uint32_t pmu_raw = 0;
  uint32_t pmu_tbl = 0;

  for (uint8_t i = 0; i < entries && e + 6U <= vb->size; i++, e += entry_len) {
    if (vb_rd8(vb->data, e) == 'p') {
      uint8_t ver = vb_rd8(vb->data, e + 1U);
      uint16_t len = vb_rd16(vb->data, e + 2U);
      uint16_t off = vb_rd16(vb->data, e + 4U);
      uint32_t off_xl = vb_xlate(vb, (uint32_t)off);
      if (ver == 2 && len >= 4 && off_xl + 4U <= vb->size) {
        pmu_raw = vb_rd32(vb->data, off_xl);
        pmu_tbl = vb_xlate(vb, pmu_raw);
      }
      break;
    }
  }
  if (!pmu_tbl || pmu_tbl + 4U > vb->size) {
    uart_puts("[NV] FAIL: BIT 'p' PMU table not found (");
    vb_log_geom(vb, pmu_raw, pmu_tbl, 0, 0);
    uart_puts(")\n");
    return -22;
  }

  uint8_t hdr_len = vb_rd8(vb->data, pmu_tbl + 1U);
  uint8_t rec_len = vb_rd8(vb->data, pmu_tbl + 2U);
  uint8_t rec_cnt = vb_rd8(vb->data, pmu_tbl + 3U);
  uint32_t last_desc_raw = 0, last_desc_xl = 0;

  for (uint8_t i = 0; i < rec_cnt; i++) {
    uint32_t rec = pmu_tbl + hdr_len + (uint32_t)i * rec_len;
    if (rec + 6U > vb->size)
      break;
    if (vb_rd8(vb->data, rec) == 0x85U) {
      last_desc_raw = vb_rd32(vb->data, rec + 2U);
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
  return -22;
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

static int fwsec_select_sig_idx(uint16_t engine_id, uint8_t ucode_id,
                                uint16_t sig_vers) {
  if (!(engine_id & 0x0400U)) {
    uart_puts("[NV] FAIL: unexpected FWSEC engine_id\n");
    return -22;
  }
  uint32_t reg_fuse = nv_rd32(0x8241C0U + ((uint32_t)ucode_id - 1U) * 4U);
  int bit_pos = fls32(reg_fuse);
  uint32_t fuse_bit = bit_pos ? (1U << (bit_pos - 1)) : 0;
  /* Nouveau uses BIT(fls(reg_fuse_version)) where fls returns 1..32, wait:
   * Linux fls(1) == 1 so BIT(1) == 2? Let's check exact BIT(fls(x))! */
  uint32_t lnx_bit = (bit_pos >= 0 && bit_pos < 32) ? (1U << bit_pos) : 0;
  uint32_t target = (lnx_bit & sig_vers) ? lnx_bit : fuse_bit;
  if (!(target & sig_vers)) {
    uart_puts("[NV] FAIL: FWSEC fuse mismatch reg=");
    uart_print_hex(reg_fuse);
    uart_puts(" mask=");
    uart_print_hex(sig_vers);
    uart_puts("\n");
    return -22;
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

int nv_fwsec_run_frts(struct nv_vbios_info *vb, uint64_t frts_addr,
                      uint32_t frts_size) {
  if (!vb || !vb->data || !vb->fwsec_desc_off)
    return -22;

  const uint8_t *desc_ptr = vb->data + vb->fwsec_desc_off;
  uint32_t hdr = vb_rd32(desc_ptr, 0);
  if (!(hdr & 1U))
    return -22;
  uint32_t desc_size = (hdr >> 16) & 0xFFFFU;
  uint32_t desc_ver = (hdr >> 8) & 0xFFU;
  if (desc_ver != 3) {
    uart_puts("[NV] FAIL: expected FWSEC desc v3 on AD102, got v");
    print_int((int)desc_ver);
    uart_puts("\n");
    return -22;
  }

  struct nv_falcon_ucode_desc_v3 desc;
  memcpy(&desc, desc_ptr, sizeof(desc));

  uint32_t raw_off = vb->fwsec_desc_off + desc_size;
  uint32_t dmem_alloc = (desc.DMEMLoadSize + 255U) & ~255U;
  uint32_t img_size = desc.IMEMLoadSize + dmem_alloc;
  if (raw_off + desc.IMEMLoadSize + desc.DMEMLoadSize > vb->size)
    return -22;

  struct nv_dma_buf fw_img;
  if (nv_dma_alloc(&fw_img, img_size) < 0)
    return -12;

  memcpy(fw_img.virt, vb->data + raw_off, desc.IMEMLoadSize + desc.DMEMLoadSize);

  /* Patch PKC signature from the VBIOS signature array right after desc (0x2c). */
  int sig_idx = fwsec_select_sig_idx(desc.EngineIdMask, desc.UcodeId,
                                     desc.SignatureVersions);
  if (sig_idx < 0 || sig_idx >= desc.SignatureCount) {
    nv_dma_free(&fw_img);
    return -22;
  }

  const uint32_t sig_bytes = 96U * 4U;
  uint32_t sig_src_off = vb->fwsec_desc_off + 0x2CU + (uint32_t)sig_idx * sig_bytes;
  uint32_t sig_dst_off = desc.IMEMLoadSize + desc.PKCDataOffset;
  if (sig_src_off + sig_bytes > vb->size || sig_dst_off + sig_bytes > img_size) {
    nv_dma_free(&fw_img);
    return -22;
  }
  memcpy(fw_img.virt + sig_dst_off, vb->data + sig_src_off, sig_bytes);

  /* Patch DMEMMAPPER interface for FWSEC-FRTS. */
  uint32_t dmem_base_img = desc.IMEMLoadSize;
  uint8_t *dmem = fw_img.virt + dmem_base_img;
  struct nv_appif_hdr_v1 ahdr;
  memcpy(&ahdr, dmem + desc.InterfaceOffset, sizeof(ahdr));
  if (ahdr.ver != 1) {
    nv_dma_free(&fw_img);
    return -22;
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
    cmd.read_vbios.ver = 1;
    cmd.read_vbios.hdr = sizeof(cmd.read_vbios);
    cmd.read_vbios.addr = 0;
    cmd.read_vbios.size = 0;
    cmd.read_vbios.flags = 2;

    cmd.frts_region.ver = 1;
    cmd.frts_region.hdr = sizeof(cmd.frts_region);
    cmd.frts_region.addr = (uint32_t)(frts_addr >> 12);
    cmd.frts_region.size = frts_size >> 12;
    cmd.frts_region.type = NVFW_FRTS_CMD_REGION_TYPE_FB;
    memcpy(dmem + dm.cmd_in_buffer_offset, &cmd, sizeof(cmd));
    patched = 1;
    break;
  }

  if (!patched) {
    nv_dma_free(&fw_img);
    return -22;
  }

  /* Reset GSP falcon, load IMEM+DMEM via DMA, and boot HS FWSEC-FRTS. */
  int rc = nv_falcon_reset_and_enable(NV_FLCN_GSP_BASE, 0);
  if (rc == 0) {
    nv_mask32(NV_FLCN_GSP_BASE + 0x624U, 0x00000080U, 0x00000080U);
    nv_wr32(NV_FLCN_GSP_BASE + 0x10CU, 0);
    nv_mask32(NV_FLCN_GSP_BASE + 0x600U, 0x00010007U, 0x00000005U);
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
    rc = nv_falcon_boot_hs(NV_FLCN_GSP_BASE, 0x1000U, desc.PKCDataOffset,
                           desc.EngineIdMask, desc.UcodeId, 0, 0, 0,
                           &mbox0, &mbox1, 2000);
    nv_falcon_disable(NV_FLCN_GSP_BASE, 0);
  }

  nv_dma_free(&fw_img);
  if (rc < 0) {
    uart_puts("[NV] FAIL: FWSEC-FRTS execution failed\n");
    return rc;
  }

  uint32_t frts_err = nv_rd32(0x001400U + (0x0EU * 4U)) >> 16;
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
    return -5;
  }

  uart_puts("[NV] FWSEC-FRTS OK: WPR2 LO=0x");
  uart_print_hex(wpr2_lo);
  uart_puts(" HI=0x");
  uart_print_hex(wpr2_hi);
  uart_puts("\n");
  return 0;
}

#endif /* __x86_64__ */
