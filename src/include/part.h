#ifndef PART_H
#define PART_H

#include <stdint.h>
#include <stddef.h>

/*
 * part.h - Freestanding, strictly byte-wise MBR + GPT partition parser.
 *
 * Shared between the HobbyOS kernel (ARM64/x86_64) and host tests.
 * All multi-byte fields are decoded byte-by-byte to avoid unaligned loads
 * on ARM64 Device memory and keep -mgeneral-regs-only compatibility.
 */

#define PART_SECTOR_SIZE 512u
#define PART_MAX_ENTRIES 16

#define PART_SCHEME_NONE 0
#define PART_SCHEME_MBR  1
#define PART_SCHEME_GPT  2

#define PART_KIND_UNKNOWN    0
#define PART_KIND_ESP        1
#define PART_KIND_LINUX_EXT2 2
#define PART_KIND_FAT16      3
#define PART_KIND_SWAP       4

/* MBR partition type bytes */
#define PART_MBR_FAT16_LT32  0x04
#define PART_MBR_FAT16       0x06
#define PART_MBR_FAT32_CHS   0x0B
#define PART_MBR_FAT32_LBA   0x0C
#define PART_MBR_FAT16_LBA   0x0E
#define PART_MBR_LINUX_SWAP  0x82
#define PART_MBR_LINUX       0x83
#define PART_MBR_GPT_PMBR    0xEE
#define PART_MBR_ESP         0xEF

typedef int (*part_read_fn)(void *ctx, uint64_t sector, void *buf, uint32_t count);

struct part_entry {
  int valid;
  uint32_t index;       /* 1-based partition index */
  uint64_t lba_start;   /* starting 512-byte LBA */
  uint64_t lba_count;   /* sector count */
  uint8_t mbr_type;     /* MBR type byte (0 for GPT) */
  uint8_t type_guid[16];/* GPT type GUID in on-disk LE wire order */
  int kind;             /* PART_KIND_* */
  int has_fat16_bpb;    /* 1 if lba_start has a valid FAT16 BPB */
  int has_ext2_sb;      /* 1 if lba_start + 2 has ext2 magic 0xEF53 */
  int has_ext4_sb;      /* 1 if lba_start + 2 has ext4 feature flags */
};

struct part_table {
  int scheme;           /* PART_SCHEME_NONE / MBR / GPT */
  int raw_fat16;        /* 1 if sector 0 is an unpartitioned FAT16 BPB */
  uint64_t disk_sectors;
  int count;
  struct part_entry entries[PART_MAX_ENTRIES];
  int esp_idx;          /* index into entries[], or -1 */
  int root_ext2_idx;    /* index into entries[], or -1 */
  int swap_idx;         /* index into entries[] for Linux swap, or -1 */
};

/* Byte-wise check for a valid FAT16 BIOS Parameter Block in a 512B sector. */
int part_is_fat16_bpb(const uint8_t *sec);

/* Byte-wise check for an ext2/3/4 superblock magic (0xEF53) in a 1024B buffer. */
int part_is_ext2_sb(const uint8_t *sb);

/* Byte-wise check for an ext4 superblock (extents/64bit/flex_bg/csum/etc.) in a 1024B buffer. */
int part_is_ext4_sb(const uint8_t *sb);

/* Probe disk 0 (or any block device) for MBR/GPT partitions or raw FAT16.
 * `disk_sectors` may be 0 if unknown (bounds checks against it are skipped).
 * Returns 0 on success, -1 on I/O error or invalid arguments. */
int part_probe(part_read_fn read_fn, void *ctx, uint64_t disk_sectors,
               struct part_table *out);

/* Return the index of the root ext2/3/4 partition in `pt`: prefers
 * pt->root_ext2_idx (valid primary superblock), otherwise falls back to the
 * first valid PART_KIND_LINUX_EXT2 partition on a partitioned disk so boot-time
 * fsck can recover a corrupted primary superblock from backup. Returns -1 if
 * none exists. */
int part_find_root_ext2(const struct part_table *pt);

#endif /* PART_H */
