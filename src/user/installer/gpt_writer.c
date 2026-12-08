#include "gpt_writer.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

/* Byte-wise little-endian writers */
static void wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr64(uint8_t *p, uint64_t v) {
  wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
  wr32(p + 4, (uint32_t)(v >> 32));
}

/* Standard IEEE 802.3 CRC32 (matches src/kernel/part.c). */
static uint32_t gpt_crc32(uint32_t crc, const uint8_t *buf, size_t len) {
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

static void set_err(char *err_buf, size_t err_sz, const char *msg) {
  if (err_buf && err_sz > 0 && msg) {
    snprintf(err_buf, err_sz, "%s", msg);
  }
}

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

/* Linux Swap: 0657FD6D-A4AB-43C4-84E5-0933C84B4F4F */
static const uint8_t GUID_LINUX_SWAP[16] = {
  0x6D, 0xFD, 0x57, 0x06, 0xAB, 0xA4, 0xC4, 0x43,
  0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F
};

/* Generate a deterministic-or-time-seeded RFC 4122 v4 GUID in LE layout. */
static void make_v4_guid(uint8_t out[16], uint64_t salt, uint32_t tag) {
  uint64_t s = (uint64_t)time(NULL) * 0x9E3779B97F4A7C15ULL;
  s ^= salt * 0xBF58476D1CE4E5B9ULL;
  s ^= (uint64_t)tag * 0x94D049BB133111EBULL;
  for (int i = 0; i < 16; i++) {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    uint64_t x = s * 0x2545F4914F6CDD1DULL;
    out[i] = (uint8_t)(x >> 56);
  }
  /* Version 4 in LE bytes (time_hi_and_version byte 7) & variant 10xx (byte 8). */
  out[7] = (uint8_t)((out[7] & 0x0Fu) | 0x40u);
  out[8] = (uint8_t)((out[8] & 0x3Fu) | 0x80u);
}

static void encode_utf16le_name(uint8_t *dst72, const char *ascii) {
  memset(dst72, 0, 72);
  for (size_t i = 0; i < 36 && ascii[i]; i++) {
    dst72[i * 2] = (uint8_t)ascii[i];
    dst72[i * 2 + 1] = 0;
  }
}

void gpt_format_guid(const uint8_t guid[16], char *out, size_t out_sz) {
  if (!out || out_sz == 0) return;
  uint32_t p1 = (uint32_t)guid[0] | ((uint32_t)guid[1] << 8) |
                ((uint32_t)guid[2] << 16) | ((uint32_t)guid[3] << 24);
  uint16_t p2 = (uint16_t)guid[4] | ((uint16_t)guid[5] << 8);
  uint16_t p3 = (uint16_t)guid[6] | ((uint16_t)guid[7] << 8);
  snprintf(out, out_sz,
           "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           p1, p2, p3, guid[8], guid[9],
           guid[10], guid[11], guid[12], guid[13], guid[14], guid[15]);
}

int gpt_compute_layout(uint64_t disk_sectors,
                       uint32_t esp_mb,
                       uint32_t root_mb,
                       uint32_t swap_mb,
                       int use_swap_partition,
                       gpt_layout_t *out,
                       char *err_buf,
                       size_t err_sz) {
  if (!out) {
    set_err(err_buf, err_sz, "NULL layout output");
    return -1;
  }
  memset(out, 0, sizeof(*out));

  if (esp_mb < 32u || esp_mb > 1024u) {
    set_err(err_buf, err_sz, "ESP size must be between 32 and 1024 MiB");
    return -1;
  }
  if (disk_sectors < GPT_P1_START_LBA + 65536ULL + 34ULL) {
    set_err(err_buf, err_sz, "Disk is too small for GPT + ESP + root");
    return -1;
  }

  uint64_t first_usable = 34ULL;
  uint64_t last_usable = disk_sectors - 34ULL; /* backup entries at -33..-2, hdr at -1 */

  uint64_t p1_start = GPT_P1_START_LBA;
  uint64_t p1_count = (uint64_t)esp_mb * 2048ULL;
  uint64_t p2_start = p1_start + p1_count;

  if (p2_start >= last_usable) {
    set_err(err_buf, err_sz, "Disk too small for requested ESP size");
    return -1;
  }

  uint64_t p3_start = 0;
  uint64_t p3_count = 0;
  uint64_t p2_count = 0;
  uint64_t min_root_sectors = 16384ULL; /* 8 MiB hard floor for ext4 */

  if (use_swap_partition && swap_mb > 0) {
    p3_count = (uint64_t)swap_mb * 2048ULL;
    if (root_mb > 0) {
      p2_count = (uint64_t)root_mb * 2048ULL;
      p3_start = p2_start + p2_count;
    } else {
      uint64_t avail_end = last_usable + 1ULL;
      if (avail_end <= p2_start + p3_count + min_root_sectors) {
        set_err(err_buf, err_sz, "Disk too small for ESP + root + swap partition");
        return -1;
      }
      /* Prefer 1 MiB (2048-sector) alignment for swap start if enough slack. */
      uint64_t raw_p3 = avail_end - p3_count;
      uint64_t aligned_1m = (raw_p3 / 2048ULL) * 2048ULL;
      uint64_t aligned_4k = (raw_p3 / 8ULL) * 8ULL;
      if (aligned_1m >= p2_start + min_root_sectors) {
        p3_start = aligned_1m;
      } else {
        p3_start = aligned_4k;
      }
      p2_count = ((p3_start - p2_start) / 8ULL) * 8ULL;
    }
    if (p3_start + p3_count - 1ULL > last_usable) {
      set_err(err_buf, err_sz, "Requested root + swap partition exceeds disk size");
      return -1;
    }
  } else {
    if (root_mb > 0) {
      p2_count = (uint64_t)root_mb * 2048ULL;
      if (p2_start + p2_count - 1ULL > last_usable) {
        set_err(err_buf, err_sz, "Requested root partition exceeds disk size");
        return -1;
      }
    } else {
      uint64_t avail_end = ((last_usable + 1ULL) / 8ULL) * 8ULL;
      if (avail_end <= p2_start + min_root_sectors) {
        set_err(err_buf, err_sz, "Insufficient space for root partition");
        return -1;
      }
      p2_count = avail_end - p2_start;
    }
  }

  if (p2_count < min_root_sectors) {
    set_err(err_buf, err_sz, "Root partition is below minimum 8 MiB size");
    return -1;
  }

  out->disk_sectors = disk_sectors;
  out->first_usable = first_usable;
  out->last_usable = last_usable;
  out->p1_start = p1_start;
  out->p1_count = p1_count;
  out->p2_start = p2_start;
  out->p2_count = p2_count;
  out->p3_start = p3_start;
  out->p3_count = p3_count;

  make_v4_guid(out->disk_guid, disk_sectors, 0x4449534Bu);
  make_v4_guid(out->p1_guid, p1_start ^ p1_count, 0x45535031u);
  make_v4_guid(out->p2_guid, p2_start ^ p2_count, 0x524F4F54u);
  if (p3_count > 0) {
    make_v4_guid(out->p3_guid, p3_start ^ p3_count, 0x53574150u);
  }
  return 0;
}

static void build_gpt_header(uint8_t *hdr,
                             uint64_t my_lba,
                             uint64_t alt_lba,
                             uint64_t first_usable,
                             uint64_t last_usable,
                             const uint8_t disk_guid[16],
                             uint64_t entry_lba,
                             uint32_t array_crc) {
  memset(hdr, 0, GPT_SECTOR_SIZE);
  memcpy(hdr, "EFI PART", 8);
  wr32(hdr + 8, 0x00010000u);      /* revision 1.0 */
  wr32(hdr + 12, 92u);             /* header size */
  wr32(hdr + 16, 0u);              /* CRC32 placeholder */
  wr32(hdr + 20, 0u);              /* reserved */
  wr64(hdr + 24, my_lba);
  wr64(hdr + 32, alt_lba);
  wr64(hdr + 40, first_usable);
  wr64(hdr + 48, last_usable);
  memcpy(hdr + 56, disk_guid, 16);
  wr64(hdr + 72, entry_lba);
  wr32(hdr + 80, GPT_NUM_ENTRIES);
  wr32(hdr + 84, GPT_ENTRY_SIZE);
  wr32(hdr + 88, array_crc);
  uint32_t crc = gpt_crc32(0u, hdr, 92u);
  wr32(hdr + 16, crc);
}

int gpt_write_table(const gpt_blk_io_t *io,
                    const gpt_layout_t *layout,
                    char *err_buf,
                    size_t err_sz) {
  if (!io || !io->write || !layout || layout->disk_sectors < 2048ULL) {
    set_err(err_buf, err_sz, "Invalid GPT writer arguments");
    return -1;
  }

  /* 1. Protective MBR (LBA 0) */
  uint8_t mbr[GPT_SECTOR_SIZE];
  memset(mbr, 0, sizeof(mbr));
  uint64_t pmbr_len = layout->disk_sectors - 1ULL;
  uint32_t pmbr_len32 = (pmbr_len > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)pmbr_len;
  uint8_t *pe = mbr + 446;
  pe[0] = 0x00;
  pe[1] = 0x00; pe[2] = 0x02; pe[3] = 0x00; /* CHS start */
  pe[4] = 0xEE;                             /* GPT Protective MBR */
  pe[5] = 0xFF; pe[6] = 0xFF; pe[7] = 0xFF; /* CHS end */
  wr32(pe + 8, 1u);
  wr32(pe + 12, pmbr_len32);
  mbr[510] = 0x55;
  mbr[511] = 0xAA;

  /* 2. Partition Entry Array (32 sectors = 16384 bytes) */
  uint8_t entries[GPT_ARRAY_SECTORS * GPT_SECTOR_SIZE];
  memset(entries, 0, sizeof(entries));

  /* Entry 0: EFI System Partition */
  uint8_t *e0 = entries;
  memcpy(e0 + 0, GUID_ESP, 16);
  memcpy(e0 + 16, layout->p1_guid, 16);
  wr64(e0 + 32, layout->p1_start);
  wr64(e0 + 40, layout->p1_start + layout->p1_count - 1ULL);
  wr64(e0 + 48, 0ULL);
  encode_utf16le_name(e0 + 56, "EFI System Partition");

  /* Entry 1: HobbyOS Root (Linux Filesystem Data) */
  uint8_t *e1 = entries + GPT_ENTRY_SIZE;
  memcpy(e1 + 0, GUID_LINUX_FS, 16);
  memcpy(e1 + 16, layout->p2_guid, 16);
  wr64(e1 + 32, layout->p2_start);
  wr64(e1 + 40, layout->p2_start + layout->p2_count - 1ULL);
  wr64(e1 + 48, 0ULL);
  encode_utf16le_name(e1 + 56, "HobbyOS Root");

  /* Optional Entry 2: Linux Swap */
  if (layout->p3_count > 0) {
    uint8_t *e2 = entries + 2u * GPT_ENTRY_SIZE;
    memcpy(e2 + 0, GUID_LINUX_SWAP, 16);
    memcpy(e2 + 16, layout->p3_guid, 16);
    wr64(e2 + 32, layout->p3_start);
    wr64(e2 + 40, layout->p3_start + layout->p3_count - 1ULL);
    wr64(e2 + 48, 0ULL);
    encode_utf16le_name(e2 + 56, "HobbyOS Swap");
  }

  uint32_t array_crc = gpt_crc32(0u, entries, sizeof(entries));

  /* 3. Primary and Backup GPT Headers */
  uint64_t alt_lba = layout->disk_sectors - 1ULL;
  uint64_t alt_entries_lba = layout->disk_sectors - 1ULL - GPT_ARRAY_SECTORS;

  uint8_t pri_hdr[GPT_SECTOR_SIZE];
  build_gpt_header(pri_hdr, 1ULL, alt_lba,
                   layout->first_usable, layout->last_usable,
                   layout->disk_guid, 2ULL, array_crc);

  uint8_t bak_hdr[GPT_SECTOR_SIZE];
  build_gpt_header(bak_hdr, alt_lba, 1ULL,
                   layout->first_usable, layout->last_usable,
                   layout->disk_guid, alt_entries_lba, array_crc);

  /* Write Primary MBR + Header + Entries */
  if (io->write(io->ctx, 0ULL, mbr, 1u) != 0) {
    set_err(err_buf, err_sz, "Failed writing Protective MBR");
    return -1;
  }
  if (io->write(io->ctx, 1ULL, pri_hdr, 1u) != 0) {
    set_err(err_buf, err_sz, "Failed writing Primary GPT header");
    return -1;
  }
  if (io->write(io->ctx, 2ULL, entries, GPT_ARRAY_SECTORS) != 0) {
    set_err(err_buf, err_sz, "Failed writing Primary GPT entries");
    return -1;
  }

  /* Write Backup Entries + Backup Header */
  if (io->write(io->ctx, alt_entries_lba, entries, GPT_ARRAY_SECTORS) != 0) {
    set_err(err_buf, err_sz, "Failed writing Backup GPT entries");
    return -1;
  }
  if (io->write(io->ctx, alt_lba, bak_hdr, 1u) != 0) {
    set_err(err_buf, err_sz, "Failed writing Backup GPT header");
    return -1;
  }

  /* Clear first 16 sectors of each partition to wipe stale filesystem headers. */
  uint8_t zeros[16u * GPT_SECTOR_SIZE];
  memset(zeros, 0, sizeof(zeros));
  (void)io->write(io->ctx, layout->p1_start, zeros, 16u);
  (void)io->write(io->ctx, layout->p2_start, zeros, 16u);
  if (layout->p3_count > 0) {
    (void)io->write(io->ctx, layout->p3_start, zeros, 16u);
  }

  return 0;
}
