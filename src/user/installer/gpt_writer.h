#ifndef HOBBYOS_GPT_WRITER_H
#define HOBBYOS_GPT_WRITER_H

#include <stddef.h>
#include <stdint.h>

#define GPT_SECTOR_SIZE   512u
#define GPT_P1_START_LBA  2048ULL
#define GPT_NUM_ENTRIES   128u
#define GPT_ENTRY_SIZE    128u
#define GPT_ARRAY_SECTORS 32u

typedef int (*gpt_read_fn)(void *ctx, uint64_t lba, void *buf, uint32_t nsec);
typedef int (*gpt_write_fn)(void *ctx, uint64_t lba, const void *buf, uint32_t nsec);

typedef struct gpt_blk_io {
  void *ctx;
  gpt_read_fn read;
  gpt_write_fn write;
  uint64_t disk_sectors;
} gpt_blk_io_t;

typedef struct gpt_layout {
  uint64_t disk_sectors;
  uint64_t first_usable;
  uint64_t last_usable;
  uint64_t p1_start;   /* ESP (FAT16) */
  uint64_t p1_count;
  uint64_t p2_start;   /* Root (ext4) */
  uint64_t p2_count;
  uint64_t p3_start;   /* Optional Linux Swap, 0 if unused */
  uint64_t p3_count;
  uint8_t  disk_guid[16];
  uint8_t  p1_guid[16];
  uint8_t  p2_guid[16];
  uint8_t  p3_guid[16];
} gpt_layout_t;

/* Compute 1 MiB-aligned GPT partition layout.
 * esp_mb: 32..1024; root_mb: 0 = fill remaining; swap_mb: 0 if no swap part.
 * Returns 0 on success, -1 on error (fills err_buf if non-NULL). */
int gpt_compute_layout(uint64_t disk_sectors,
                       uint32_t esp_mb,
                       uint32_t root_mb,
                       uint32_t swap_mb,
                       int use_swap_partition,
                       gpt_layout_t *out,
                       char *err_buf,
                       size_t err_sz);

/* Write Protective MBR (LBA 0), Primary GPT (LBA 1..33), and Backup GPT
 * (last 33 LBAs) using byte-wise encoding and IEEE 802.3 CRC32.
 * Returns 0 on success, -1 on I/O or validation error. */
int gpt_write_table(const gpt_blk_io_t *io,
                    const gpt_layout_t *layout,
                    char *err_buf,
                    size_t err_sz);

/* Format a 16-byte on-disk LE GUID into canonical UUID string
 * ("xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", needs >= 37 bytes). */
void gpt_format_guid(const uint8_t guid[16], char *out, size_t out_sz);

#endif /* HOBBYOS_GPT_WRITER_H */
