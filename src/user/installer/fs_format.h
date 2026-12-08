#ifndef HOBBYOS_FS_FORMAT_H
#define HOBBYOS_FS_FORMAT_H

#include <stddef.h>
#include <stdint.h>

typedef int (*fs_part_read_fn)(void *ctx, uint64_t lba, void *buf, uint32_t nsec);
typedef int (*fs_part_write_fn)(void *ctx, uint64_t lba, const void *buf, uint32_t nsec);

typedef struct fs_part_io {
  void *ctx;
  fs_part_read_fn read;
  fs_part_write_fn write;
  uint64_t nsectors; /* total 512-byte sectors in this partition */
} fs_part_io_t;

typedef struct fat16_esp_vol {
  fs_part_io_t io;
  uint16_t bps;
  uint8_t  spc;
  uint16_t rsvd;
  uint8_t  nfats;
  uint16_t root_ent;
  uint16_t spf;
  uint32_t total_sectors;
  uint32_t root_lba;
  uint32_t root_secs;
  uint32_t data_lba;
  uint32_t total_clusters;
  uint16_t next_free_cluster;
} fat16_esp_vol_t;

/* Format partition as FAT16 ESP (512B sector, dual FAT, 512 root entries). */
int fat16_esp_format(const fs_part_io_t *io,
                     const char *label,
                     fat16_esp_vol_t *vol,
                     char *err_buf,
                     size_t err_sz);

/* Open an already-formatted FAT16 ESP partition. */
int fat16_esp_open(const fs_part_io_t *io,
                   fat16_esp_vol_t *vol,
                   char *err_buf,
                   size_t err_sz);

/* Create directory (idempotent if already exists; parent must exist). */
int fat16_esp_mkdir(fat16_esp_vol_t *vol, const char *path);

/* Create or overwrite file on FAT16 ESP (parent directory must exist). */
int fat16_esp_write_file(fat16_esp_vol_t *vol,
                         const char *path,
                         const void *data,
                         size_t len);

/* Check if path exists on FAT16 ESP (returns 0 if found, -1 if not). */
int fat16_esp_exists(fat16_esp_vol_t *vol,
                     const char *path,
                     int *is_dir_out,
                     uint32_t *size_out);

/* Format partition as spec-compliant 4 KiB-block ext4 filesystem with 256B
 * inodes, extents, 64bit, flex_bg, sparse_super, dir_nlink, extra_isize,
 * metadata_csum (Castagnoli CRC32C), primary + backup SBs, and lost+found. */
int ext4_format_root(const fs_part_io_t *io,
                     const char *label,
                     const uint8_t uuid_opt[16],
                     char *err_buf,
                     size_t err_sz);

/* Format a Linux v1 SWAPSPACE2 swap partition header (4 KiB page 0). */
int swap_format_partition(const fs_part_io_t *io,
                          char *err_buf,
                          size_t err_sz);

/* Build a 4 KiB SWAPSPACE2 header page in memory. */
void swap_build_header_page(uint8_t page4k[4096], uint32_t total_pages);

#endif /* HOBBYOS_FS_FORMAT_H */
