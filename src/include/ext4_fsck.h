#ifndef EXT4_FSCK_H
#define EXT4_FSCK_H

/*
 * ext4_fsck.h - Freestanding ext2/ext3/ext4 integrity checker, JBD2 journal
 *               replay trigger, safe preen repair engine, and lightweight
 *               FAT16 ESP BPB verifier.
 *
 * Designed to compile identically into:
 *   - HobbyOS ARM64 & x86_64 kernels (-mgeneral-regs-only, no FP/SIMD,
 *     byte-wise LE/BE access, caller-supplied alloc_fn / free_fn callbacks)
 *   - Userland FSCKEXT4.BIN
 *   - Host differential test ext4_fsck_test_host
 */

#include <stddef.h>
#include <stdint.h>
#include "ext2.h"

/* Return codes for ext4_fsck_run() (mirrors e2fsck convention for >= 0):
 *   0  : filesystem clean
 *   1  : errors found and fixed (safe to mount)
 *   4  : unfixed errors remain (or found in check_only mode)
 *  <0  : fatal I/O error, invalid arguments, OOM, or not a valid ext2/3/4 fs
 */
#define EXT4_FSCK_OK          0
#define EXT4_FSCK_FIXED       1
#define EXT4_FSCK_UNFIXED     4
#define EXT4_FSCK_ERR_IO     (-1)
#define EXT4_FSCK_ERR_INVAL  (-2)
#define EXT4_FSCK_ERR_NOMEM  (-3)

struct ext4_fsck_opts {
  int check_only;     /* non-zero: read-only check (-n), never write */
  int preen;          /* non-zero: automatically apply safe repairs (-p) */
  int force;          /* non-zero: force full 4-pass check even if clean (-f) */
  int verbose;        /* non-zero: emit detailed diagnostic lines via log_fn */
  int replay_journal; /* non-zero: replay JBD2 journal if dirty/RECOVER */
};

struct ext4_fsck_stats {
  uint32_t inodes_used;
  uint32_t inodes_total;
  uint64_t blocks_used;
  uint64_t blocks_total;
  uint32_t txns_replayed;
  uint32_t issues_found;
  uint32_t issues_fixed;
  uint32_t issues_unfixed;
  int was_dirty;
  int used_backup_sb;
  int is_ext4;
  uint32_t orphans_reclaimed;
  uint16_t s_errors; /* on-disk superblock s_errors policy (1=cont, 2=ro, 3=panic) */
};

/*
 * Run integrity check / journal replay / safe preen repairs on `dev`.
 *
 * `alloc_fn` and `free_fn` must be provided for dynamic bitmaps/scratch
 * buffers (in kernel mode: frame-backed allocator; in userland/host: malloc/free).
 * `log_fn` is optional (may be NULL).
 * `out` is optional (may be NULL; filled with counts and status flags).
 * `opts` is optional (NULL defaults to check_only=0, preen=1, replay_journal=1).
 *
 * Returns:
 *   0   clean
 *   1   errors fixed (safe to mount)
 *   4   unfixed errors
 *  <0   fatal I/O / invalid fs / OOM
 */
int ext4_fsck_run(const struct ext2_dev *dev,
                  const struct ext4_fsck_opts *opts,
                  void *(*alloc_fn)(size_t),
                  void (*free_fn)(void *),
                  void (*log_fn)(const char *),
                  struct ext4_fsck_stats *out);

/*
 * Lightweight ESP FAT16 Boot Check:
 * Non-fatally validates the /boot FAT16 ESP BPB (boot jump, 512B sector,
 * power-of-2 sectors/cluster, reserved/FAT/root/total geometry) and checks
 * dual-FAT consistency when multiple FAT copies are present.
 *
 * Returns:
 *   0   valid and consistent
 *  >0   non-fatal inconsistencies/warnings logged via log_fn
 *  <0   I/O error or invalid/unreadable BPB
 */
int fat16_boot_fsck_bpb(const struct ext2_dev *dev,
                        void (*log_fn)(const char *));

#endif /* EXT4_FSCK_H */
