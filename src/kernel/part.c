#include "part.h"

/* Byte-wise little-endian readers: safe for ARM64 Device memory & alignment. */
static uint16_t p_rd16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t p_rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t p_rd64(const uint8_t *p) {
  return (uint64_t)p_rd32(p) | ((uint64_t)p_rd32(p + 4) << 32);
}

static void p_zero(void *dst, size_t n) {
  volatile uint8_t *p = (volatile uint8_t *)dst;
  for (size_t i = 0; i < n; i++) p[i] = 0;
}

static void p_copy(uint8_t *dst, const uint8_t *src, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = src[i];
}

static int p_eq(const uint8_t *a, const uint8_t *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (a[i] != b[i]) return 0;
  }
  return 1;
}

static int p_is_zero(const uint8_t *p, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (p[i] != 0) return 0;
  }
  return 1;
}

/* Standard IEEE 802.3 CRC32 (tableless bit-by-bit: zero .bss/.rodata cost). */
static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
  crc = ~crc;
  for (size_t i = 0; i < len; i++) {
    crc ^= (uint32_t)buf[i];
    for (int b = 0; b < 8; b++) {
      uint32_t mask = -(crc & 1u);
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  return ~crc;
}

/* GPT GUIDs in on-disk little-endian wire layout */
/* EFI System Partition: C12A7328-F81F-11D2-BA4B-00A0C93EC93B */
static const uint8_t GUID_ESP[16] = {
  0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
  0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
};

/* Linux Filesystem Data: 0FC63DAF-8483-4772-8E79-3D69D8477DE4 */
static const uint8_t GUID_LINUX_FS[16] = {
  0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47,
  0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4
};

/* Microsoft Basic Data: EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 */
static const uint8_t GUID_BASIC_DATA[16] = {
  0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
  0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7
};

/* Linux Swap: 0657FD6D-A4AB-43C4-84E5-0933C84B4F4F */
static const uint8_t GUID_LINUX_SWAP[16] = {
  0x6D, 0xFD, 0x57, 0x06, 0xAB, 0xA4, 0xC4, 0x43,
  0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F
};

int part_is_fat16_bpb(const uint8_t *sec) {
  if (!sec) return 0;
  if (sec[510] != 0x55 || sec[511] != 0xAA) return 0;
  /* Standard x86 boot jump (EB xx 90 or E9 xx xx) */
  if (!((sec[0] == 0xEB && sec[2] == 0x90) || sec[0] == 0xE9)) return 0;
  uint16_t bps = p_rd16(sec + 11);
  if (bps != 512) return 0;
  uint8_t spc = sec[13];
  if (spc == 0 || (spc & (spc - 1)) != 0) return 0;
  uint16_t rsvd = p_rd16(sec + 14);
  if (rsvd == 0) return 0;
  uint8_t nfats = sec[16];
  if (nfats == 0 || nfats > 4) return 0;
  uint16_t root_ent = p_rd16(sec + 17);
  if (root_ent == 0) return 0; /* FAT32 has 0 root entries; FAT16 > 0 */
  uint16_t spf = p_rd16(sec + 22);
  if (spf == 0) return 0;
  uint32_t ts16 = p_rd16(sec + 19);
  uint32_t ts32 = p_rd32(sec + 32);
  uint32_t total = ts16 ? ts16 : ts32;
  uint32_t root_secs = ((uint32_t)root_ent * 32u + 511u) / 512u;
  uint32_t min_secs = (uint32_t)rsvd + (uint32_t)nfats * (uint32_t)spf +
                      root_secs + (uint32_t)spc;
  if (total < min_secs) return 0;
  return 1;
}

int part_is_ext2_sb(const uint8_t *sb) {
  if (!sb) return 0;
  if (p_rd16(sb + 56) != 0xEF53u) return 0;
  uint32_t log_bs = p_rd32(sb + 24);
  if (log_bs > 2u) return 0; /* 1, 2, or 4 KiB blocks */
  return 1;
}

int part_is_ext4_sb(const uint8_t *sb) {
  if (!part_is_ext2_sb(sb)) return 0;
  uint32_t incompat = p_rd32(sb + 96);
  uint32_t ro_compat = p_rd32(sb + 100);
  uint32_t ext4_incompat = 0x0040u /* EXTENTS */ | 0x0080u /* 64BIT */ |
                           0x0200u /* FLEX_BG */ | 0x2000u /* CSUM_SEED */;
  uint32_t ext4_ro = 0x0008u /* HUGE_FILE */ | 0x0010u /* GDT_CSUM */ |
                     0x0020u /* DIR_NLINK */ | 0x0040u /* EXTRA_ISIZE */ |
                     0x0400u /* METADATA_CSUM */;
  return ((incompat & ext4_incompat) != 0 || (ro_compat & ext4_ro) != 0) ? 1 : 0;
}

static void probe_part_fs(part_read_fn read_fn, void *ctx,
                          struct part_entry *pe) {
  if (!pe || !pe->valid || pe->lba_count < 4) return;
  uint8_t buf[1024];
  if (read_fn(ctx, pe->lba_start, buf, 1) == 0) {
    if (part_is_fat16_bpb(buf))
      pe->has_fat16_bpb = 1;
  }
  if (read_fn(ctx, pe->lba_start + 2, buf, 2) == 0) {
    if (part_is_ext2_sb(buf)) {
      pe->has_ext2_sb = 1;
      if (part_is_ext4_sb(buf))
        pe->has_ext4_sb = 1;
    }
  }
}

static int parse_gpt(part_read_fn read_fn, void *ctx, uint64_t disk_sectors,
                     struct part_table *out) {
  uint8_t hdr[PART_SECTOR_SIZE];
  if (read_fn(ctx, 1, hdr, 1) != 0) return -1;

  static const uint8_t EFI_SIG[8] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
  if (!p_eq(hdr, EFI_SIG, 8)) return -1;

  uint32_t hdr_sz = p_rd32(hdr + 12);
  if (hdr_sz < 92 || hdr_sz > PART_SECTOR_SIZE) return -1;

  uint32_t hdr_crc_want = p_rd32(hdr + 16);
  uint8_t hdr_chk[PART_SECTOR_SIZE];
  p_copy(hdr_chk, hdr, hdr_sz);
  hdr_chk[16] = hdr_chk[17] = hdr_chk[18] = hdr_chk[19] = 0;
  if (crc32_update(0, hdr_chk, hdr_sz) != hdr_crc_want) return -1;

  uint64_t part_lba = p_rd64(hdr + 72);
  uint32_t num_entries = p_rd32(hdr + 80);
  uint32_t ent_sz = p_rd32(hdr + 84);
  uint32_t array_crc_want = p_rd32(hdr + 88);

  if (part_lba < 2 || num_entries == 0 || num_entries > 1024) return -1;
  if (ent_sz < 128 || ent_sz > PART_SECTOR_SIZE || (ent_sz & 7u) != 0)
    return -1;
  if (PART_SECTOR_SIZE % ent_sz != 0) return -1;

  uint32_t per_sec = PART_SECTOR_SIZE / ent_sz;
  uint32_t nsecs = (num_entries + per_sec - 1) / per_sec;
  if (disk_sectors > 0 && part_lba + nsecs > disk_sectors) return -1;

  /* Verify partition array CRC32 and extract entries in one streaming pass. */
  out->scheme = PART_SCHEME_GPT;
  uint32_t array_crc = 0;
  uint32_t remaining = num_entries;
  for (uint32_t s = 0; s < nsecs; s++) {
    uint8_t sec[PART_SECTOR_SIZE];
    if (read_fn(ctx, part_lba + s, sec, 1) != 0) return -1;
    uint32_t in_this = remaining < per_sec ? remaining : per_sec;
    array_crc = crc32_update(array_crc, sec, (size_t)in_this * ent_sz);

    for (uint32_t k = 0; k < in_this; k++) {
      const uint8_t *e = sec + k * ent_sz;
      if (p_is_zero(e, 16)) continue;
      uint64_t first_lba = p_rd64(e + 32);
      uint64_t last_lba = p_rd64(e + 40);
      if (first_lba == 0 || last_lba < first_lba) continue;
      if (disk_sectors > 0 && last_lba >= disk_sectors) continue;
      if (out->count >= PART_MAX_ENTRIES) continue;

      struct part_entry *pe = &out->entries[out->count];
      p_zero(pe, sizeof *pe);
      pe->valid = 1;
      pe->index = s * per_sec + k + 1;
      pe->lba_start = first_lba;
      pe->lba_count = last_lba - first_lba + 1;
      p_copy(pe->type_guid, e, 16);

      if (p_eq(pe->type_guid, GUID_ESP, 16)) {
        pe->kind = PART_KIND_ESP;
      } else if (p_eq(pe->type_guid, GUID_LINUX_FS, 16)) {
        pe->kind = PART_KIND_LINUX_EXT2;
      } else if (p_eq(pe->type_guid, GUID_BASIC_DATA, 16)) {
        pe->kind = PART_KIND_FAT16;
      } else if (p_eq(pe->type_guid, GUID_LINUX_SWAP, 16)) {
        pe->kind = PART_KIND_SWAP;
      }
      out->count++;
    }
    remaining -= in_this;
  }

  if (array_crc != array_crc_want) {
    out->scheme = PART_SCHEME_NONE;
    out->count = 0;
    return -1;
  }

  for (int i = 0; i < out->count; i++) {
    struct part_entry *pe = &out->entries[i];
    if (pe->kind == PART_KIND_SWAP) {
      if (out->swap_idx < 0) out->swap_idx = i;
      continue;
    }
    probe_part_fs(read_fn, ctx, pe);
    if (pe->kind == PART_KIND_ESP && pe->has_fat16_bpb && out->esp_idx < 0)
      out->esp_idx = i;
    if (pe->kind == PART_KIND_LINUX_EXT2 && pe->has_ext2_sb &&
        out->root_ext2_idx < 0)
      out->root_ext2_idx = i;
  }
  return 0;
}

static int mbr_is_fat_type(uint8_t t) {
  return t == PART_MBR_FAT16_LT32 || t == PART_MBR_FAT16 ||
         t == PART_MBR_FAT16_LBA || t == PART_MBR_FAT32_CHS ||
         t == PART_MBR_FAT32_LBA;
}

int part_probe(part_read_fn read_fn, void *ctx, uint64_t disk_sectors,
               struct part_table *out) {
  if (!read_fn || !out) return -1;
  p_zero(out, sizeof *out);
  out->disk_sectors = disk_sectors;
  out->esp_idx = -1;
  out->root_ext2_idx = -1;
  out->swap_idx = -1;

  uint8_t sec0[PART_SECTOR_SIZE];
  if (read_fn(ctx, 0, sec0, 1) != 0) return -1;

  if (sec0[510] != 0x55 || sec0[511] != 0xAA) {
    return 0; /* unformatted / no signature */
  }

  /* Check for GPT protective MBR (type 0xEE in any of the 4 slots). */
  int has_pmbr = 0;
  for (int i = 0; i < 4; i++) {
    const uint8_t *e = sec0 + 446 + i * 16;
    if (e[4] == PART_MBR_GPT_PMBR && p_rd32(e + 8) == 1u) {
      has_pmbr = 1;
      break;
    }
  }
  if (has_pmbr) {
    if (parse_gpt(read_fn, ctx, disk_sectors, out) == 0) {
      return 0;
    }
    /* Corrupt GPT: fall through cleanly as SCHEME_NONE */
    p_zero(out, sizeof *out);
    out->disk_sectors = disk_sectors;
    out->esp_idx = -1;
    out->root_ext2_idx = -1;
    out->swap_idx = -1;
    return 0;
  }

  /* Check if sector 0 is a raw FAT16 BPB (unpartitioned legacy disk.img).
   * Note: mkfs.fat sets boot code + BPB, not a partition table; checking BPB
   * before MBR avoids misinterpreting boot text at 0x1BE as an MBR entry. */
  if (part_is_fat16_bpb(sec0)) {
    out->scheme = PART_SCHEME_NONE;
    out->raw_fat16 = 1;
    return 0;
  }

  /* Parse primary MBR partition table (4 entries at offset 446). */
  int valid_mbr = 0;
  for (int i = 0; i < 4; i++) {
    const uint8_t *e = sec0 + 446 + i * 16;
    uint8_t boot = e[0];
    uint8_t type = e[4];
    uint32_t lba_start = p_rd32(e + 8);
    uint32_t lba_count = p_rd32(e + 12);
    if (type == 0 || lba_start == 0 || lba_count == 0) continue;
    if (boot != 0x00 && boot != 0x80) continue;
    if (disk_sectors > 0 &&
        ((uint64_t)lba_start + (uint64_t)lba_count > disk_sectors))
      continue;
    if (out->count >= PART_MAX_ENTRIES) break;

    valid_mbr = 1;
    struct part_entry *pe = &out->entries[out->count];
    p_zero(pe, sizeof *pe);
    pe->valid = 1;
    pe->index = (uint32_t)(i + 1);
    pe->lba_start = lba_start;
    pe->lba_count = lba_count;
    pe->mbr_type = type;

    if (type == PART_MBR_ESP) {
      pe->kind = PART_KIND_ESP;
    } else if (type == PART_MBR_LINUX) {
      pe->kind = PART_KIND_LINUX_EXT2;
    } else if (type == PART_MBR_LINUX_SWAP) {
      pe->kind = PART_KIND_SWAP;
    } else if (mbr_is_fat_type(type)) {
      pe->kind = PART_KIND_FAT16;
    }
    if (pe->kind == PART_KIND_SWAP) {
      if (out->swap_idx < 0) out->swap_idx = out->count;
    } else {
      probe_part_fs(read_fn, ctx, pe);
      if ((pe->kind == PART_KIND_ESP || pe->kind == PART_KIND_FAT16) &&
          pe->has_fat16_bpb && out->esp_idx < 0) {
        out->esp_idx = out->count;
      }
      if (pe->kind == PART_KIND_LINUX_EXT2 && pe->has_ext2_sb &&
          out->root_ext2_idx < 0) {
        out->root_ext2_idx = out->count;
      }
    }
    out->count++;
  }

  if (valid_mbr) {
    out->scheme = PART_SCHEME_MBR;
  }
  return 0;
}

int part_find_root_ext2(const struct part_table *pt) {
  if (!pt) return -1;
  if (pt->root_ext2_idx >= 0 && pt->root_ext2_idx < pt->count)
    return pt->root_ext2_idx;
  if (pt->scheme == PART_SCHEME_NONE)
    return -1;
  for (int i = 0; i < pt->count; i++) {
    if (pt->entries[i].valid &&
        pt->entries[i].kind == PART_KIND_LINUX_EXT2 &&
        pt->entries[i].lba_count >= 4) {
      return i;
    }
  }
  return -1;
}
