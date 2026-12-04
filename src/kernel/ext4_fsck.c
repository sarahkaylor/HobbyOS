/*
 * ext4_fsck.c - Freestanding ext2/ext3/ext4 integrity checker, JBD2 journal
 *               replay trigger, safe preen repair engine, and lightweight
 *               FAT16 ESP BPB verifier.
 *
 * Compiles identically into:
 *   - HobbyOS ARM64 & x86_64 kernels (-mgeneral-regs-only, no FP/SIMD,
 *     byte-wise LE/BE readers/writers, caller alloc_fn/free_fn)
 *   - Userland FSCKEXT4.BIN
 *   - Host differential test ext4_fsck_test_host
 */

#include "ext2.h"
#include "ext4_fsck.h"
#include "crc32c.h"
#include "jbd2.h"
#include "errno.h"

/* 4080 = 4096 - 16 so kernel fsck_frame_alloc's 16-byte header fits inside a
 * single 4 KiB physical frame (avoids 2-frame contiguous allocations).
 * 4080 is divisible by 16 and 2, so pu16 entries never straddle pages. */
#define FSCK_PAGE_SZ 4080u
#define FSCK_MAX_EXTENT_DEPTH 5u
#define FSCK_JBD2_CACHE_CAP 16u
#define FSCK_STRUCT_ERR 1

/* ---- Freestanding byte-wise helpers ----------------------------------- */

static inline uint16_t rd16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}

static inline void wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static void fsck_zero(void *dst, size_t n) {
  uint8_t *p = (uint8_t *)dst;
  for (size_t i = 0; i < n; i++) p[i] = 0;
}

static void fsck_copy(void *dst, const void *src, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static void fsck_le32(uint8_t out[4], uint32_t v) { wr32(out, v); }

/* ---- Log formatting helpers (no stdio/snprintf) ----------------------- */

struct log_buf {
  char data[256];
  size_t len;
};

static void lb_init(struct log_buf *b) {
  b->len = 0;
  b->data[0] = '\0';
}

static void lb_str(struct log_buf *b, const char *s) {
  if (!s) return;
  while (*s && b->len + 1 < sizeof(b->data)) {
    b->data[b->len++] = *s++;
  }
  b->data[b->len] = '\0';
}

static void lb_u64(struct log_buf *b, uint64_t v) {
  char tmp[24];
  size_t n = 0;
  do {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  } while (v != 0 && n < sizeof(tmp));
  while (n > 0 && b->len + 1 < sizeof(b->data)) {
    b->data[b->len++] = tmp[--n];
  }
  b->data[b->len] = '\0';
}

static void emit_log(void (*log_fn)(const char *), const char *msg) {
  if (log_fn && msg) log_fn(msg);
}

/* ---- Paged array/bitmap (allocates in <= 4 KiB chunks) ---------------- */

struct fsck_paged {
  uint8_t **pages;
  uint32_t npages;
};

static int paged_init(struct fsck_paged *p, uint64_t total_bytes,
                      void *(*alloc_fn)(size_t), void (*free_fn)(void *)) {
  p->pages = NULL;
  p->npages = 0;
  if (total_bytes == 0) return 0;
  uint64_t np = (total_bytes + FSCK_PAGE_SZ - 1u) / FSCK_PAGE_SZ;
  if (np > 0xFFFFFFFFull) return -1;
  p->npages = (uint32_t)np;
  p->pages = (uint8_t **)alloc_fn((size_t)p->npages * sizeof(uint8_t *));
  if (!p->pages) {
    p->npages = 0;
    return -1;
  }
  for (uint32_t i = 0; i < p->npages; i++) p->pages[i] = NULL;
  for (uint32_t i = 0; i < p->npages; i++) {
    p->pages[i] = (uint8_t *)alloc_fn(FSCK_PAGE_SZ);
    if (!p->pages[i]) {
      for (uint32_t j = 0; j < i; j++) free_fn(p->pages[j]);
      free_fn(p->pages);
      p->pages = NULL;
      p->npages = 0;
      return -1;
    }
    fsck_zero(p->pages[i], FSCK_PAGE_SZ);
  }
  return 0;
}

static void paged_free(struct fsck_paged *p, void (*free_fn)(void *)) {
  if (!p->pages) return;
  for (uint32_t i = 0; i < p->npages; i++) {
    if (p->pages[i]) free_fn(p->pages[i]);
  }
  free_fn(p->pages);
  p->pages = NULL;
  p->npages = 0;
}

static inline int pbit_get(const struct fsck_paged *p, uint64_t idx) {
  uint64_t byte = idx >> 3;
  uint32_t pg = (uint32_t)(byte / FSCK_PAGE_SZ);
  uint32_t off = (uint32_t)(byte % FSCK_PAGE_SZ);
  if (pg >= p->npages) return 0;
  return (p->pages[pg][off] >> (idx & 7u)) & 1u;
}

static inline void pbit_set(struct fsck_paged *p, uint64_t idx) {
  uint64_t byte = idx >> 3;
  uint32_t pg = (uint32_t)(byte / FSCK_PAGE_SZ);
  uint32_t off = (uint32_t)(byte % FSCK_PAGE_SZ);
  if (pg < p->npages) {
    p->pages[pg][off] |= (uint8_t)(1u << (idx & 7u));
  }
}

static inline void pbit_clear(struct fsck_paged *p, uint64_t idx) {
  uint64_t byte = idx >> 3;
  uint32_t pg = (uint32_t)(byte / FSCK_PAGE_SZ);
  uint32_t off = (uint32_t)(byte % FSCK_PAGE_SZ);
  if (pg < p->npages) {
    p->pages[pg][off] &= (uint8_t)~(1u << (idx & 7u));
  }
}

static inline uint8_t pu8_get(const struct fsck_paged *p, uint32_t idx) {
  uint64_t byte = (uint64_t)idx;
  uint32_t pg = (uint32_t)(byte / FSCK_PAGE_SZ);
  uint32_t off = (uint32_t)(byte % FSCK_PAGE_SZ);
  if (pg >= p->npages) return 0;
  return p->pages[pg][off];
}

static inline void pu8_set(struct fsck_paged *p, uint32_t idx, uint8_t v) {
  uint64_t byte = (uint64_t)idx;
  uint32_t pg = (uint32_t)(byte / FSCK_PAGE_SZ);
  uint32_t off = (uint32_t)(byte % FSCK_PAGE_SZ);
  if (pg < p->npages) {
    p->pages[pg][off] = v;
  }
}

static inline uint16_t pu16_get(const struct fsck_paged *p, uint32_t idx) {
  uint64_t byte = (uint64_t)idx * 2u;
  uint32_t pg = (uint32_t)(byte / FSCK_PAGE_SZ);
  uint32_t off = (uint32_t)(byte % FSCK_PAGE_SZ);
  if (pg >= p->npages) return 0;
  return rd16(p->pages[pg] + off);
}

static inline void pu16_set(struct fsck_paged *p, uint32_t idx, uint16_t v) {
  uint64_t byte = (uint64_t)idx * 2u;
  uint32_t pg = (uint32_t)(byte / FSCK_PAGE_SZ);
  uint32_t off = (uint32_t)(byte % FSCK_PAGE_SZ);
  if (pg < p->npages) {
    wr16(p->pages[pg] + off, v);
  }
}

/* ---- Re-entrant JBD2 ext2_fs helpers (zero global mutable state) ------ */

static void *fsck_ext2_noop_alloc(uint32_t n) {
  (void)n;
  return NULL;
}

static int fsck_dev_ro_write(void *ctx, uint64_t sector, const void *buf,
                             uint32_t nsec) {
  (void)ctx;
  (void)sector;
  (void)buf;
  (void)nsec;
  return -1;
}

/* ---- Filesystem check context ----------------------------------------- */

struct fsck_gd {
  uint64_t bbitmap;
  uint64_t ibitmap;
  uint64_t itable;
  uint32_t free_b;
  uint32_t free_i;
  uint32_t dirs;
  uint16_t flags;
  uint32_t bbitmap_csum;
  uint32_t ibitmap_csum;
  uint32_t itable_unused;
  uint16_t checksum;
};

struct fsck_ctx {
  const struct ext2_dev *dev;
  struct ext4_fsck_opts opts;
  void *(*alloc_fn)(size_t);
  void (*free_fn)(void *);
  void (*log_fn)(const char *);
  struct ext4_fsck_stats stats;

  uint8_t sb[1024];
  int sb_dirty;

  uint32_t bs;
  uint32_t log_bs;
  uint32_t spb;
  uint32_t ppb;
  uint64_t blocks_count;
  uint32_t inodes_count;
  uint64_t free_blocks;
  uint32_t free_inodes;
  uint32_t first_data_block;
  uint32_t bpg;
  uint32_t ipg;
  uint32_t groups;
  uint32_t inode_size;
  uint32_t first_ino;
  uint32_t rev;
  uint32_t desc_size;
  uint32_t itb_per_group;
  uint64_t gdt_block;
  uint64_t gdt_blocks;
  uint32_t feat_compat;
  uint32_t feat_incompat;
  uint32_t feat_ro;
  uint16_t s_state;
  uint16_t s_errors;
  uint16_t s_mnt_count;
  int16_t s_max_mnt_count;
  uint32_t s_last_orphan;

  int is_64bit;
  int has_csum;
  int has_journal;
  int filetype;
  uint32_t csum_seed;

  struct fsck_paged blk_seen;
  struct fsck_paged blk_dup;
  struct fsck_paged ino_seen;
  struct fsck_paged ino_dir;
  struct fsck_paged ino_ftype;
  struct fsck_paged ino_orphan_list;
  struct fsck_paged ino_reclaimed;
  struct fsck_paged ino_link_disk;
  struct fsck_paged ino_link_calc;
  struct fsck_paged gd_csum_bad;
  uint8_t *blk_buf;
  uint8_t *blk_buf2;
};

static void fsck_log_msg(const struct fsck_ctx *ctx, const char *msg) {
  emit_log(ctx->log_fn, msg);
}

static void fsck_log_verbose(const struct fsck_ctx *ctx, const char *msg) {
  if (ctx->opts.verbose) emit_log(ctx->log_fn, msg);
}

static void record_issue(struct fsck_ctx *ctx, int fixed) {
  ctx->stats.issues_found++;
  if (fixed) {
    ctx->stats.issues_fixed++;
  } else {
    ctx->stats.issues_unfixed++;
  }
}

/* ---- Block-level I/O -------------------------------------------------- */

static int fsck_read_blk(const struct fsck_ctx *ctx, uint64_t blk, void *buf) {
  if (blk >= ctx->blocks_count) return -1;
  uint64_t sec = blk * (uint64_t)ctx->spb;
  if (sec + ctx->spb > ctx->dev->nsectors) return -1;
  return ctx->dev->read(ctx->dev->ctx, sec, buf, ctx->spb);
}

static int fsck_write_blk(const struct fsck_ctx *ctx, uint64_t blk,
                          const void *buf) {
  if (ctx->opts.check_only || !ctx->dev->write) return -1;
  if (blk >= ctx->blocks_count) return -1;
  uint64_t sec = blk * (uint64_t)ctx->spb;
  if (sec + ctx->spb > ctx->dev->nsectors) return -1;
  return ctx->dev->write(ctx->dev->ctx, sec, buf, ctx->spb);
}

static int valid_blk(const struct fsck_ctx *ctx, uint64_t blk) {
  return blk >= ctx->first_data_block && blk < ctx->blocks_count && blk != 0;
}

/* ---- Sparse superblock group check ------------------------------------ */

static int is_power_of(uint32_t val, uint32_t base) {
  if (val == 0) return 0;
  while (val > 1) {
    if ((val % base) != 0) return 0;
    val /= base;
  }
  return 1;
}

static int group_has_super(const struct fsck_ctx *ctx, uint32_t g) {
  if (g == 0) return 1;
  if (ctx->feat_compat & EXT4_FEATURE_COMPAT_SPARSE_SUPER2) {
    uint32_t b0 = rd32(ctx->sb + 0x268);
    uint32_t b1 = rd32(ctx->sb + 0x26C);
    return (g == b0 || g == b1);
  }
  if (!(ctx->feat_ro & EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER)) return 1;
  if (g == 1) return 1;
  return is_power_of(g, 3) || is_power_of(g, 5) || is_power_of(g, 7);
}

/* ---- Superblock validation & checksums -------------------------------- */

static uint32_t compute_csum_seed(const uint8_t *sb, uint32_t incompat) {
  if (incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED) {
    return rd32(sb + 0x270);
  }
  return ext4_crc32c(~0u, sb + 0x68, 16);
}

static int parse_and_validate_sb(const uint8_t *sb, uint64_t dev_nsectors,
                                 struct fsck_ctx *ctx) {
  if (rd16(sb + 0x38) != 0xEF53u) return -1;

  uint32_t log_bs = rd32(sb + 0x18);
  if (log_bs > 2u) return -1;
  uint32_t bs = 1024u << log_bs;
  uint32_t spb = bs / 512u;
  uint32_t ppb = bs / 4u;

  uint32_t rev = rd32(sb + 0x4C);
  if (rev > 1u) return -1;

  uint32_t inodes_count = rd32(sb + 0x00);
  uint32_t first_data_block = rd32(sb + 0x14);
  uint32_t bpg = rd32(sb + 0x20);
  uint32_t ipg = rd32(sb + 0x28);

  if (first_data_block != (bs == 1024u ? 1u : 0u)) return -1;
  if (bpg == 0 || bpg > 8u * bs) return -1;
  if (ipg == 0 || ipg > 8u * bs) return -1;

  uint32_t inode_size = (rev == 0) ? 128u : rd16(sb + 0x58);
  uint32_t first_ino = (rev == 0) ? 11u : rd32(sb + 0x54);
  uint32_t compat = (rev == 0) ? 0u : rd32(sb + 0x5C);
  uint32_t incompat = (rev == 0) ? 0u : rd32(sb + 0x60);
  uint32_t ro_compat = (rev == 0) ? 0u : rd32(sb + 0x64);

  if (inode_size < 128u || inode_size > bs ||
      (inode_size & (inode_size - 1u)) != 0) {
    return -1;
  }

  /* Reject unknown INCOMPAT bits so we never misinterpret or corrupt disk */
  if (incompat & ~(uint32_t)EXT2_INCOMPAT_SUPP) return -2;

  int is_64bit = (incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0;
  uint32_t s_desc_size = (rev == 0) ? 32u : rd16(sb + 0xFE);
  uint32_t desc_size = (is_64bit && s_desc_size >= 64u) ? s_desc_size : 32u;
  if (desc_size > bs || (desc_size & (desc_size - 1u)) != 0) return -1;

  uint64_t blocks_count = rd32(sb + 0x04);
  uint64_t free_blocks = rd32(sb + 0x0C);
  if (is_64bit) {
    blocks_count |= ((uint64_t)rd32(sb + 0x150) << 32);
    free_blocks |= ((uint64_t)rd32(sb + 0x158) << 32);
  }
  uint32_t free_inodes = rd32(sb + 0x10);

  if (blocks_count <= (uint64_t)first_data_block + 1u) return -1;
  if (blocks_count > dev_nsectors / (uint64_t)spb) return -1;

  uint64_t groups64 =
      (blocks_count - first_data_block + bpg - 1u) / (uint64_t)bpg;
  if (groups64 == 0 || groups64 > 0xFFFFFFFFull) return -1;
  uint32_t groups = (uint32_t)groups64;

  if ((uint64_t)groups * (uint64_t)ipg != (uint64_t)inodes_count) return -1;
  if (first_ino <= EXT2_ROOT_INO || first_ino > inodes_count) return -1;

  uint32_t itb_per_group =
      (uint32_t)(((uint64_t)ipg * inode_size + bs - 1u) >> (10u + log_bs));
  uint64_t gdt_block = (uint64_t)first_data_block + 1u;
  uint64_t gdt_blocks =
      ((uint64_t)groups * desc_size + bs - 1u) >> (10u + log_bs);
  if (gdt_block + gdt_blocks > blocks_count) return -1;

  int has_csum = (ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) != 0;
  if (has_csum) {
    if (sb[0x175] != 1u) return -2;
    uint32_t want = rd32(sb + 0x3FC);
    uint32_t got = ext4_crc32c(~0u, sb, 0x3FC);
    if (want != got) return -3;
  }

  if (ctx) {
    fsck_copy(ctx->sb, sb, 1024);
    ctx->bs = bs;
    ctx->log_bs = 10u + log_bs;
    ctx->spb = spb;
    ctx->ppb = ppb;
    ctx->blocks_count = blocks_count;
    ctx->inodes_count = inodes_count;
    ctx->free_blocks = free_blocks;
    ctx->free_inodes = free_inodes;
    ctx->first_data_block = first_data_block;
    ctx->bpg = bpg;
    ctx->ipg = ipg;
    ctx->groups = groups;
    ctx->inode_size = inode_size;
    ctx->first_ino = first_ino;
    ctx->rev = rev;
    ctx->desc_size = desc_size;
    ctx->itb_per_group = itb_per_group;
    ctx->gdt_block = gdt_block;
    ctx->gdt_blocks = gdt_blocks;
    ctx->feat_compat = compat;
    ctx->feat_incompat = incompat;
    ctx->feat_ro = ro_compat;
    ctx->s_state = rd16(sb + 0x3A);
    ctx->s_errors = rd16(sb + 0x3C);
    ctx->s_mnt_count = rd16(sb + 0x34);
    ctx->s_max_mnt_count = (int16_t)rd16(sb + 0x36);
    ctx->s_last_orphan = rd32(sb + 0xE8);
    ctx->stats.s_errors = ctx->s_errors;
    ctx->is_64bit = (is_64bit && desc_size >= 64u) ? 1 : 0;
    ctx->has_csum = has_csum;
    ctx->has_journal = (compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL) != 0;
    ctx->filetype = (incompat & EXT2_FEATURE_INCOMPAT_FILETYPE) != 0;
    ctx->csum_seed = has_csum ? compute_csum_seed(sb, incompat) : 0u;
    ctx->stats.is_ext4 =
        ((incompat & (EXT4_FEATURE_INCOMPAT_EXTENTS |
                      EXT4_FEATURE_INCOMPAT_64BIT |
                      EXT4_FEATURE_INCOMPAT_FLEX_BG)) != 0 ||
         (ro_compat & (EXT4_FEATURE_RO_COMPAT_HUGE_FILE |
                       EXT4_FEATURE_RO_COMPAT_DIR_NLINK |
                       EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE |
                       EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)) != 0 ||
         ctx->has_journal)
            ? 1
            : 0;
    ctx->stats.inodes_total = inodes_count;
    ctx->stats.blocks_total = blocks_count;
  }
  return 0;
}

static int try_backup_sb_at(const struct ext2_dev *dev, uint64_t backup_blk,
                            uint32_t spb, struct fsck_ctx *ctx) {
  if (backup_blk == 0 || backup_blk * (uint64_t)spb + 2u > dev->nsectors) {
    return -1;
  }
  uint8_t cand[1024];
  if (dev->read(dev->ctx, backup_blk * (uint64_t)spb, cand, 2u) != 0) {
    return -1;
  }
  if (parse_and_validate_sb(cand, dev->nsectors, ctx) != 0) {
    return -1;
  }
  /* Verify this candidate actually has bpg matching backup_blk */
  if ((uint64_t)ctx->bpg + ctx->first_data_block != backup_blk ||
      ctx->spb != spb) {
    return -1;
  }
  return 0;
}

static int locate_and_restore_backup_sb(const struct ext2_dev *dev,
                                        const uint8_t *bad_primary,
                                        struct fsck_ctx *ctx) {
  int found = 0;

  /* First try using plausible geometry from the damaged primary SB */
  uint32_t p_log = rd32(bad_primary + 0x18);
  uint32_t p_bpg = rd32(bad_primary + 0x20);
  uint32_t p_fdb = rd32(bad_primary + 0x14);
  if (p_log <= 2u && p_bpg > 0 && p_bpg <= (8192u << p_log)) {
    uint32_t spb = (1024u << p_log) / 512u;
    uint64_t cand_blk = (uint64_t)p_bpg + (uint64_t)p_fdb;
    if (try_backup_sb_at(dev, cand_blk, spb, ctx) == 0) {
      found = 1;
    }
  }

  /* Fallback probe of standard group-1 locations for 4K, 2K, 1K block sizes */
  if (!found) {
    static const struct {
      uint32_t spb;
      uint64_t blk;
    } probes[] = {
        {8u, 32768ull}, /* 4 KiB blocks: bpg=32768, first_data_block=0 */
        {4u, 16384ull}, /* 2 KiB blocks: bpg=16384, first_data_block=0 */
        {2u, 8193ull},  /* 1 KiB blocks: bpg=8192,  first_data_block=1 */
    };
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
      if (try_backup_sb_at(dev, probes[i].blk, probes[i].spb, ctx) == 0) {
        found = 1;
        break;
      }
    }
  }

  if (!found) return -1;

  /* Prepare restored primary SB: group number = 0, recompute s_checksum */
  wr16(ctx->sb + 0x5A, 0u);
  if (ctx->has_csum) {
    wr32(ctx->sb + 0x3FC, ext4_crc32c(~0u, ctx->sb, 0x3FC));
  }
  ctx->stats.used_backup_sb = 1;
  ctx->stats.was_dirty = 1;

  if (!ctx->opts.check_only && ctx->dev->write) {
    if (ctx->dev->write(ctx->dev->ctx, 2u, ctx->sb, 2u) != 0) {
      return EXT4_FSCK_ERR_IO;
    }
    record_issue(ctx, 1);
    fsck_log_msg(ctx, "[FSCK] primary superblock corrupt; restored from group 1 backup");
  } else {
    record_issue(ctx, 0);
    fsck_log_msg(ctx, "[FSCK] primary superblock corrupt; group 1 backup valid (read-only)");
  }
  return 0;
}

/* ---- Checksum calculators --------------------------------------------- */

static uint16_t calc_gdt_csum(const struct fsck_ctx *ctx, uint32_t g,
                              const uint8_t *gd) {
  uint8_t gle[4];
  uint8_t zero2[2] = {0, 0};
  fsck_le32(gle, g);
  uint32_t crc = ext4_crc32c(ctx->csum_seed, gle, 4);
  crc = ext4_crc32c(crc, gd, 0x1E);
  crc = ext4_crc32c(crc, zero2, 2);
  if (ctx->desc_size > 0x20u) {
    crc = ext4_crc32c(crc, gd + 0x20, ctx->desc_size - 0x20u);
  }
  return (uint16_t)(crc & 0xFFFFu);
}

static uint32_t calc_bitmap_csum(const struct fsck_ctx *ctx, const uint8_t *bm,
                                 uint32_t nbytes) {
  uint32_t crc = ext4_crc32c(ctx->csum_seed, bm, nbytes);
  if (!ctx->is_64bit) crc &= 0xFFFFu;
  return crc;
}

static uint32_t calc_inode_csum(const struct fsck_ctx *ctx, uint32_t ino,
                                const uint8_t *raw) {
  uint8_t le_ino[4], le_gen[4];
  uint8_t zero2[2] = {0, 0};
  fsck_le32(le_ino, ino);
  fsck_le32(le_gen, rd32(raw + 0x64));

  uint32_t crc = ext4_crc32c(ctx->csum_seed, le_ino, 4);
  crc = ext4_crc32c(crc, le_gen, 4);
  crc = ext4_crc32c(crc, raw, 0x7C);
  crc = ext4_crc32c(crc, zero2, 2);
  crc = ext4_crc32c(crc, raw + 0x7E, 2);

  uint16_t extra_isize = 0;
  if (ctx->inode_size > 128u) {
    extra_isize = rd16(raw + 0x80);
    crc = ext4_crc32c(crc, raw + 0x80, 2);
    if (ctx->inode_size >= 132u && extra_isize >= 4u) {
      crc = ext4_crc32c(crc, zero2, 2);
      if (ctx->inode_size > 0x84u) {
        crc = ext4_crc32c(crc, raw + 0x84, ctx->inode_size - 0x84u);
      }
    } else if (ctx->inode_size > 0x82u) {
      crc = ext4_crc32c(crc, raw + 0x82, ctx->inode_size - 0x82u);
    }
  }
  if (ctx->inode_size < 132u || extra_isize < 4u) {
    crc &= 0xFFFFu;
  }
  return crc;
}

static uint32_t stored_inode_csum(const struct fsck_ctx *ctx,
                                  const uint8_t *raw) {
  uint32_t csum = rd16(raw + 0x7C);
  if (ctx->inode_size >= 132u && rd16(raw + 0x80) >= 4u) {
    csum |= ((uint32_t)rd16(raw + 0x82) << 16);
  }
  return csum;
}

static uint32_t calc_ino_block_csum(const struct fsck_ctx *ctx, uint32_t ino,
                                    uint32_t gen, const uint8_t *blk,
                                    size_t len) {
  uint8_t le_ino[4], le_gen[4];
  fsck_le32(le_ino, ino);
  fsck_le32(le_gen, gen);
  uint32_t crc = ext4_crc32c(ctx->csum_seed, le_ino, 4);
  crc = ext4_crc32c(crc, le_gen, 4);
  return ext4_crc32c(crc, blk, len);
}

/* ---- Group Descriptor read/write -------------------------------------- */

static int gd_read(const struct fsck_ctx *ctx, uint32_t g, struct fsck_gd *out,
                   uint8_t *gdt_blk_buf) {
  if (g >= ctx->groups) return -1;
  uint64_t byte = (uint64_t)g * (uint64_t)ctx->desc_size;
  uint64_t blk = ctx->gdt_block + (byte >> ctx->log_bs);
  uint32_t off = (uint32_t)(byte & (ctx->bs - 1u));
  if (fsck_read_blk(ctx, blk, gdt_blk_buf) != 0) return -1;
  const uint8_t *p = gdt_blk_buf + off;

  out->bbitmap = rd32(p + 0x00);
  out->ibitmap = rd32(p + 0x04);
  out->itable = rd32(p + 0x08);
  out->free_b = rd16(p + 0x0C);
  out->free_i = rd16(p + 0x0E);
  out->dirs = rd16(p + 0x10);
  out->flags = rd16(p + 0x12);
  out->bbitmap_csum = rd16(p + 0x18);
  out->ibitmap_csum = rd16(p + 0x1A);
  out->itable_unused = rd16(p + 0x1C);
  out->checksum = rd16(p + 0x1E);

  if (ctx->is_64bit) {
    out->bbitmap |= ((uint64_t)rd32(p + 0x20) << 32);
    out->ibitmap |= ((uint64_t)rd32(p + 0x24) << 32);
    out->itable |= ((uint64_t)rd32(p + 0x28) << 32);
    out->free_b |= ((uint32_t)rd16(p + 0x2C) << 16);
    out->free_i |= ((uint32_t)rd16(p + 0x2E) << 16);
    out->dirs |= ((uint32_t)rd16(p + 0x30) << 16);
    out->bbitmap_csum |= ((uint32_t)rd16(p + 0x38) << 16);
    out->ibitmap_csum |= ((uint32_t)rd16(p + 0x3A) << 16);
    out->itable_unused |= ((uint32_t)rd16(p + 0x3C) << 16);
  }
  return 0;
}

static int gd_validate_bounds(const struct fsck_ctx *ctx, uint32_t g,
                              const struct fsck_gd *gd, const uint8_t *raw_gd) {
  if (!valid_blk(ctx, gd->bbitmap) || !valid_blk(ctx, gd->ibitmap) ||
      !valid_blk(ctx, gd->itable) ||
      gd->itable + (uint64_t)ctx->itb_per_group > ctx->blocks_count) {
    return -1;
  }
  if (gd->free_b > ctx->bpg || gd->free_i > ctx->ipg || gd->dirs > ctx->ipg) {
    return -1;
  }
  if (ctx->has_csum) {
    uint16_t want = calc_gdt_csum(ctx, g, raw_gd);
    if (want != gd->checksum) return -2;
  }
  return 0;
}

/* ---- Inode reading helper --------------------------------------------- */

static int read_inode_raw(const struct fsck_ctx *ctx, uint32_t ino,
                          uint8_t *ino_out) {
  if (ino < 1 || ino > ctx->inodes_count) return -1;
  uint32_t g = (ino - 1u) / ctx->ipg;
  uint32_t idx = (ino - 1u) % ctx->ipg;
  struct fsck_gd gd;
  if (gd_read(ctx, g, &gd, ctx->blk_buf) != 0) return -1;
  if (!valid_blk(ctx, gd.itable) ||
      gd.itable + ctx->itb_per_group > ctx->blocks_count) {
    return -1;
  }
  uint64_t byte = (uint64_t)idx * (uint64_t)ctx->inode_size;
  uint64_t blk = gd.itable + (byte >> ctx->log_bs);
  uint32_t off = (uint32_t)(byte & (ctx->bs - 1u));
  if (fsck_read_blk(ctx, blk, ctx->blk_buf) != 0) return -1;
  fsck_copy(ino_out, ctx->blk_buf + off, ctx->inode_size);
  return 0;
}

/* ---- Block map (read-only traversal for directories & fast check) ----- */

static int bmap_extent_ro(const struct fsck_ctx *ctx, const uint8_t *raw_ino,
                          uint32_t ino, uint64_t lblk, uint64_t *pblk_out) {
  *pblk_out = 0;
  if (lblk > 0xFFFFFFFFull) return 0;
  uint32_t target = (uint32_t)lblk;
  uint32_t gen = rd32(raw_ino + 0x64);

  const uint8_t *node = raw_ino + 0x28;
  uint16_t max_cap = 4u;
  int expected_depth = -1;

  uint8_t *ebuf = NULL;
  for (uint32_t hop = 0; hop <= FSCK_MAX_EXTENT_DEPTH; hop++) {
    uint16_t magic = rd16(node + 0);
    uint16_t entries = rd16(node + 2);
    uint16_t max_ent = rd16(node + 4);
    uint16_t depth = rd16(node + 6);

    if (magic != EXT4_EXT_MAGIC || max_ent > max_cap || entries > max_ent) {
      if (ebuf) ctx->free_fn(ebuf);
      return -1;
    }
    if (hop == 0) {
      if (depth > FSCK_MAX_EXTENT_DEPTH) return -1;
      expected_depth = (int)depth;
    } else if ((int)depth != expected_depth) {
      if (ebuf) ctx->free_fn(ebuf);
      return -1;
    }

    if (entries == 0) {
      if (ebuf) ctx->free_fn(ebuf);
      return 0;
    }

    int lo = 0, hi = (int)entries - 1, found = -1;
    while (lo <= hi) {
      int mid = lo + (hi - lo) / 2;
      uint32_t key = rd32(node + 12u + (uint32_t)mid * 12u);
      if (key <= target) {
        found = mid;
        lo = mid + 1;
      } else {
        hi = mid - 1;
      }
    }
    if (found < 0) {
      if (ebuf) ctx->free_fn(ebuf);
      return 0;
    }

    const uint8_t *e = node + 12u + (uint32_t)found * 12u;
    if (depth == 0) {
      uint32_t ee_block = rd32(e + 0);
      uint16_t ee_len_raw = rd16(e + 4);
      uint16_t ee_start_hi = rd16(e + 6);
      uint32_t ee_start_lo = rd32(e + 8);
      int unwritten = (ee_len_raw > EXT4_EXT_MAX_LEN);
      uint32_t ee_len = unwritten ? (ee_len_raw - EXT4_EXT_MAX_LEN) : ee_len_raw;

      if (ee_len == 0 || (uint64_t)(target - ee_block) >= (uint64_t)ee_len) {
        if (ebuf) ctx->free_fn(ebuf);
        return 0;
      }
      if (unwritten) {
        if (ebuf) ctx->free_fn(ebuf);
        return 0;
      }
      uint64_t phys = (((uint64_t)ee_start_hi << 32) | ee_start_lo) +
                      (uint64_t)(target - ee_block);
      if (!valid_blk(ctx, phys)) {
        if (ebuf) ctx->free_fn(ebuf);
        return -1;
      }
      if (ebuf) ctx->free_fn(ebuf);
      *pblk_out = phys;
      return 0;
    }

    uint32_t child_lo = rd32(e + 4);
    uint16_t child_hi = rd16(e + 8);
    uint64_t child = ((uint64_t)child_hi << 32) | child_lo;
    if (!valid_blk(ctx, child)) {
      if (ebuf) ctx->free_fn(ebuf);
      return -1;
    }
    if (!ebuf) {
      ebuf = (uint8_t *)ctx->alloc_fn(ctx->bs);
      if (!ebuf) return -1;
    }
    if (fsck_read_blk(ctx, child, ebuf) != 0) {
      ctx->free_fn(ebuf);
      return -1;
    }
    if (ctx->has_csum) {
      uint16_t cmax = rd16(ebuf + 4);
      uint32_t tail_off = 12u + (uint32_t)cmax * 12u;
      if (cmax == 0 || tail_off + 4u > ctx->bs) {
        ctx->free_fn(ebuf);
        return -1;
      }
      uint32_t want = rd32(ebuf + tail_off);
      uint32_t got = calc_ino_block_csum(ctx, ino, gen, ebuf, tail_off);
      if (want != got) {
        ctx->free_fn(ebuf);
        return -1;
      }
    }
    node = ebuf;
    max_cap = (uint16_t)((ctx->bs - 12u - (ctx->has_csum ? 4u : 0u)) / 12u);
    expected_depth = (int)depth - 1;
  }

  if (ebuf) ctx->free_fn(ebuf);
  return -1;
}

static int bmap_indirect_ro(const struct fsck_ctx *ctx, const uint8_t *raw_ino,
                            uint64_t lblk, uint64_t *pblk_out) {
  *pblk_out = 0;
  uint64_t p = ctx->ppb;
  uint32_t idx[3];
  int depth = 0, slot = 0;

  if (lblk < 12u) {
    depth = 0;
    slot = (int)lblk;
  } else if ((lblk -= 12u) < p) {
    depth = 1;
    slot = 12;
    idx[0] = (uint32_t)lblk;
  } else if ((lblk -= p) < p * p) {
    depth = 2;
    slot = 13;
    idx[0] = (uint32_t)(lblk / p);
    idx[1] = (uint32_t)(lblk % p);
  } else if ((lblk -= p * p) < p * p * p) {
    depth = 3;
    slot = 14;
    idx[0] = (uint32_t)(lblk / (p * p));
    idx[1] = (uint32_t)((lblk / p) % p);
    idx[2] = (uint32_t)(lblk % p);
  } else {
    return -1;
  }

  uint32_t cur = rd32(raw_ino + 0x28 + (uint32_t)slot * 4u);
  if (!cur) return 0;
  if (!valid_blk(ctx, cur)) return -1;
  if (depth == 0) {
    *pblk_out = cur;
    return 0;
  }

  uint8_t *ibuf = (uint8_t *)ctx->alloc_fn(ctx->bs);
  if (!ibuf) return -1;
  for (int lvl = 0; lvl < depth; lvl++) {
    if (fsck_read_blk(ctx, cur, ibuf) != 0) {
      ctx->free_fn(ibuf);
      return -1;
    }
    uint32_t nxt = rd32(ibuf + idx[lvl] * 4u);
    if (!nxt) {
      ctx->free_fn(ibuf);
      *pblk_out = 0;
      return 0;
    }
    if (!valid_blk(ctx, nxt)) {
      ctx->free_fn(ibuf);
      return -1;
    }
    cur = nxt;
  }
  ctx->free_fn(ibuf);
  *pblk_out = cur;
  return 0;
}

static int bmap_ro(const struct fsck_ctx *ctx, const uint8_t *raw_ino,
                   uint32_t ino, uint64_t lblk, uint64_t *pblk_out) {
  uint32_t flags = rd32(raw_ino + 0x20);
  if (flags & EXT4_EXTENTS_FL) {
    return bmap_extent_ro(ctx, raw_ino, ino, lblk, pblk_out);
  }
  return bmap_indirect_ro(ctx, raw_ino, lblk, pblk_out);
}

/* ---- JBD2 inspection & replay ----------------------------------------- */

static void fsck_jbd2_free_fs(struct fsck_ctx *ctx, struct ext2_fs *fs) {
  if (!fs) return;
  for (uint32_t i = 0; i < fs->ncache; i++) {
    if (fs->cache[i].data) ctx->free_fn(fs->cache[i].data);
    if (fs->cache[i].pre) ctx->free_fn(fs->cache[i].pre);
  }
  for (uint32_t i = 0; i < fs->npre_free; i++) {
    if (fs->prepool[i]) ctx->free_fn(fs->prepool[i]);
  }
  for (uint32_t i = 0; i < fs->nscratch; i++) {
    if (fs->scratch[i]) ctx->free_fn(fs->scratch[i]);
  }
  ctx->free_fn(fs);
}

static int run_jbd2_check_and_replay(struct fsck_ctx *ctx) {
  if (!ctx->has_journal) return 0;
  if (ctx->stats.used_backup_sb && ctx->opts.check_only) return 0;

  struct ext2_fs *fs = (struct ext2_fs *)ctx->alloc_fn(sizeof(struct ext2_fs));
  if (!fs) return EXT4_FSCK_ERR_NOMEM;
  fsck_zero(fs, sizeof(struct ext2_fs));

  /* Pre-allocate scratch & cache buffers directly on `fs` after ext2_open_raw()
   * so neither jbd2_read_sb() nor jbd2_replay() ever calls alloc_buf() —
   * eliminating all static/global state and keeping ext4_fsck_run() re-entrant. */
  fs->alloc_buf = fsck_ext2_noop_alloc;
  fs->cache_cap = FSCK_JBD2_CACHE_CAP;

  struct ext2_dev jdev = *ctx->dev;
  if (!jdev.write) jdev.write = fsck_dev_ro_write;

  int rc = ext2_open_raw(fs, &jdev);
  if (rc != 0) {
    ctx->free_fn(fs);
    return EXT4_FSCK_ERR_IO;
  }

  /* Pre-allocate 4 scratch buffers (j_scratch 0..3) and cache_cap buffers */
  for (uint32_t i = 0; i < 4u; i++) {
    uint8_t *sb_buf = (uint8_t *)ctx->alloc_fn(4096u);
    if (!sb_buf) {
      fsck_jbd2_free_fs(ctx, fs);
      return EXT4_FSCK_ERR_NOMEM;
    }
    fs->scratch[fs->nscratch++] = sb_buf;
  }
  for (uint32_t i = 0; i < fs->cache_cap; i++) {
    uint8_t *cb_buf = (uint8_t *)ctx->alloc_fn(4096u);
    if (!cb_buf) {
      fsck_jbd2_free_fs(ctx, fs);
      return EXT4_FSCK_ERR_NOMEM;
    }
    struct ext2_cbuf *c = &fs->cache[i];
    fsck_zero(c, sizeof(*c));
    c->data = cb_buf;
    c->hnext = -1;
    fs->ncache++;
  }

  struct jbd2_sb jsb;
  fsck_zero(&jsb, sizeof(jsb));
  rc = jbd2_read_sb(fs, &jsb);
  if (rc != 0) {
    fsck_jbd2_free_fs(ctx, fs);
    fsck_log_msg(ctx, "[FSCK] JBD2 journal superblock corrupt or unreadable");
    record_issue(ctx, 0);
    return 0;
  }

  int need_replay = ((ctx->feat_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) != 0 ||
                     !(ctx->s_state & EXT2_VALID_FS) ||
                     (ctx->s_state & (EXT2_ERROR_FS | EXT4_ORPHAN_FS)) != 0 ||
                     jsb.start != 0u);

  if (need_replay) {
    ctx->stats.was_dirty = 1;
    if (ctx->opts.replay_journal && !ctx->opts.check_only) {
      struct jbd2_replay_stats rst;
      fsck_zero(&rst, sizeof(rst));
      int rrc = jbd2_replay(fs, &rst);
      if (rrc == 0) {
        ctx->stats.txns_replayed = rst.txns_replayed;
        if (rst.txns_replayed > 0 || rst.was_dirty) {
          struct log_buf lb;
          lb_init(&lb);
          lb_str(&lb, "[FSCK] JBD2 replayed ");
          lb_u64(&lb, rst.txns_replayed);
          lb_str(&lb, " txns, ");
          lb_u64(&lb, rst.blocks_replayed);
          lb_str(&lb, " blocks");
          fsck_log_msg(ctx, lb.data);
          ctx->stats.issues_found += rst.txns_replayed ? rst.txns_replayed : 1u;
          ctx->stats.issues_fixed += rst.txns_replayed ? rst.txns_replayed : 1u;
        }
        /* Re-read primary SB since replay cleared RECOVER and may update SB */
        uint8_t new_sb[1024];
        if (ctx->dev->read(ctx->dev->ctx, 2u, new_sb, 2u) == 0) {
          (void)parse_and_validate_sb(new_sb, ctx->dev->nsectors, ctx);
        }
      } else {
        fsck_log_msg(ctx, "[FSCK] JBD2 replay failed");
        record_issue(ctx, 0);
      }
    } else if (jsb.start != 0 ||
               (ctx->feat_incompat & EXT4_FEATURE_INCOMPAT_RECOVER)) {
      fsck_log_msg(ctx, "[FSCK] JBD2 journal needs replay (read-only/no-replay)");
      record_issue(ctx, 0);
    }
  }

  fsck_jbd2_free_fs(ctx, fs);
  return 0;
}

/* ---- Directory tail & entry validation helpers ------------------------ */

static uint8_t mode_to_ft(uint16_t mode) {
  switch (mode & EXT2_S_IFMT) {
  case EXT2_S_IFREG: return EXT2_FT_REG;
  case EXT2_S_IFDIR: return EXT2_FT_DIR;
  case EXT2_S_IFCHR: return EXT2_FT_CHR;
  case EXT2_S_IFBLK: return EXT2_FT_BLK;
  case EXT2_S_IFIFO: return EXT2_FT_FIFO;
  case EXT2_S_IFSOCK: return EXT2_FT_SOCK;
  case EXT2_S_IFLNK: return EXT2_FT_SYMLINK;
  default: return EXT2_FT_UNKNOWN;
  }
}

static int validate_dir_tail(const struct fsck_ctx *ctx, uint32_t dir_ino,
                             uint32_t gen, const uint8_t *blk) {
  if (!ctx->has_csum) return 0;
  if (ctx->bs < 12u) return -1;
  const uint8_t *tail = blk + ctx->bs - 12u;
  if (rd32(tail + 0) != 0u) return -1;
  if (rd16(tail + 4) != 12u) return -1;
  if (tail[6] != 0u) return -1;
  if (tail[7] != EXT4_FT_DIR_CSUM) return -1;
  uint32_t want = rd32(tail + 8);
  uint32_t got = calc_ino_block_csum(ctx, dir_ino, gen, blk, ctx->bs - 12u);
  return (want == got) ? 0 : -1;
}

/* ---- Fast clean path verification ------------------------------------- */

static int try_fast_clean_path(struct fsck_ctx *ctx) {
  if (ctx->stats.used_backup_sb || ctx->stats.was_dirty ||
      ctx->stats.txns_replayed != 0 || ctx->opts.force ||
      ctx->stats.issues_found != 0) {
    return 0;
  }
  if (!(ctx->s_state & EXT2_VALID_FS)) return 0;
  if (ctx->s_state & (EXT2_ERROR_FS | EXT4_ORPHAN_FS)) return 0;
  if (ctx->s_last_orphan != 0u) return 0;
  if (ctx->s_max_mnt_count > 0 &&
      ctx->s_mnt_count >= (uint16_t)ctx->s_max_mnt_count) {
    return 0;
  }

  /* Verify all GDT entries (bounds + bg_checksum) */
  for (uint32_t g = 0; g < ctx->groups; g++) {
    struct fsck_gd gd;
    if (gd_read(ctx, g, &gd, ctx->blk_buf) != 0) return 0;
    uint64_t byte = (uint64_t)g * (uint64_t)ctx->desc_size;
    uint32_t off = (uint32_t)(byte & (ctx->bs - 1u));
    if (gd_validate_bounds(ctx, g, &gd, ctx->blk_buf + off) != 0) {
      return 0;
    }
  }

  /* Verify root inode (ino 2): must be dir, valid csum, valid extents/blocks */
  uint8_t *root_ino = (uint8_t *)ctx->alloc_fn(ctx->inode_size);
  if (!root_ino) return 0;
  if (read_inode_raw(ctx, EXT2_ROOT_INO, root_ino) != 0) {
    ctx->free_fn(root_ino);
    return 0;
  }

  uint16_t rmode = rd16(root_ino + 0x00);
  uint16_t rlinks = rd16(root_ino + 0x1A);
  uint32_t rgen = rd32(root_ino + 0x64);
  uint32_t rflags = rd32(root_ino + 0x20);
  uint64_t rsize = rd32(root_ino + 0x04);
  if ((rmode & EXT2_S_IFMT) != EXT2_S_IFDIR || rlinks < 2u || rsize < ctx->bs) {
    ctx->free_fn(root_ino);
    return 0;
  }
  if (ctx->has_csum) {
    uint32_t want = stored_inode_csum(ctx, root_ino);
    uint32_t got = calc_inode_csum(ctx, EXT2_ROOT_INO, root_ino);
    if (want != got) {
      ctx->free_fn(root_ino);
      return 0;
    }
  }

  uint64_t root_blk0 = 0;
  if (bmap_ro(ctx, root_ino, EXT2_ROOT_INO, 0, &root_blk0) != 0 ||
      root_blk0 == 0) {
    ctx->free_fn(root_ino);
    return 0;
  }
  if (fsck_read_blk(ctx, root_blk0, ctx->blk_buf2) != 0) {
    ctx->free_fn(root_ino);
    return 0;
  }
  if (!(rflags & EXT2_INDEX_FL) && ctx->has_csum) {
    if (validate_dir_tail(ctx, EXT2_ROOT_INO, rgen, ctx->blk_buf2) != 0) {
      ctx->free_fn(root_ino);
      return 0;
    }
  }
  /* Quick check on '.' and '..' in root block 0 */
  if (rd32(ctx->blk_buf2 + 0) != EXT2_ROOT_INO ||
      rd16(ctx->blk_buf2 + 4) < 12u || ctx->blk_buf2[6] != 1u ||
      ctx->blk_buf2[8] != '.') {
    ctx->free_fn(root_ino);
    return 0;
  }
  ctx->free_fn(root_ino);

  /* Fast clean path passed */
  ctx->stats.inodes_used =
      (ctx->inodes_count >= ctx->free_inodes)
          ? (ctx->inodes_count - ctx->free_inodes)
          : 0u;
  ctx->stats.blocks_used =
      (ctx->blocks_count >= ctx->free_blocks)
          ? (ctx->blocks_count - ctx->free_blocks)
          : 0u;

  fsck_log_verbose(ctx, "[FSCK] fast clean path OK");
  return 1;
}

/* ---- Pass 1: Claim block & validate extent/indirect trees ------------- */

static void claim_block(struct fsck_ctx *ctx, uint64_t blk) {
  if (!valid_blk(ctx, blk)) {
    record_issue(ctx, 0);
    return;
  }
  if (pbit_get(&ctx->blk_seen, blk)) {
    pbit_set(&ctx->blk_dup, blk);
    record_issue(ctx, 0);
    return;
  }
  pbit_set(&ctx->blk_seen, blk);
}

static int validate_extent_node(struct fsck_ctx *ctx, uint32_t ino,
                                uint32_t gen, const uint8_t *node,
                                int is_root, int expected_depth,
                                uint64_t *min_lblk, uint64_t *end_lblk) {
  uint16_t magic = rd16(node + 0);
  uint16_t entries = rd16(node + 2);
  uint16_t max_ent = rd16(node + 4);
  uint16_t depth = rd16(node + 6);

  uint16_t max_cap = is_root
                         ? 4u
                         : (uint16_t)((ctx->bs - 12u -
                                       (ctx->has_csum ? 4u : 0u)) /
                                      12u);

  if (magic != EXT4_EXT_MAGIC || max_ent == 0 || max_ent > max_cap ||
      entries > max_ent) {
    record_issue(ctx, 0);
    return FSCK_STRUCT_ERR;
  }
  if (is_root) {
    if (depth > FSCK_MAX_EXTENT_DEPTH) {
      record_issue(ctx, 0);
      return FSCK_STRUCT_ERR;
    }
  } else if ((int)depth != expected_depth) {
    record_issue(ctx, 0);
    return FSCK_STRUCT_ERR;
  }

  if (entries == 0) {
    if (!is_root) {
      record_issue(ctx, 0);
      return FSCK_STRUCT_ERR;
    }
    return 0;
  }

  if (depth == 0) {
    uint64_t prev_end = *end_lblk;
    for (uint16_t i = 0; i < entries; i++) {
      const uint8_t *e = node + 12u + (uint32_t)i * 12u;
      uint32_t ee_block = rd32(e + 0);
      uint16_t ee_len_raw = rd16(e + 4);
      uint16_t ee_start_hi = rd16(e + 6);
      uint32_t ee_start_lo = rd32(e + 8);
      uint32_t ee_len = (ee_len_raw > EXT4_EXT_MAX_LEN)
                            ? (ee_len_raw - EXT4_EXT_MAX_LEN)
                            : ee_len_raw;
      if (ee_len == 0 || ee_len > EXT4_EXT_MAX_LEN) {
        record_issue(ctx, 0);
        return FSCK_STRUCT_ERR;
      }
      if ((uint64_t)ee_block < prev_end || (uint64_t)ee_block < *min_lblk) {
        record_issue(ctx, 0);
        return FSCK_STRUCT_ERR;
      }
      if ((uint64_t)ee_block + (uint64_t)ee_len > 0x100000000ull) {
        record_issue(ctx, 0);
        return FSCK_STRUCT_ERR;
      }
      uint64_t phys = ((uint64_t)ee_start_hi << 32) | ee_start_lo;
      if (!valid_blk(ctx, phys) ||
          phys + (uint64_t)ee_len > ctx->blocks_count) {
        record_issue(ctx, 0);
        return FSCK_STRUCT_ERR;
      }
      for (uint32_t k = 0; k < ee_len; k++) {
        claim_block(ctx, phys + k);
      }
      prev_end = (uint64_t)ee_block + (uint64_t)ee_len;
    }
    *end_lblk = prev_end;
    *min_lblk = prev_end;
    return 0;
  }

  /* Interior index node */
  uint8_t *cbuf = (uint8_t *)ctx->alloc_fn(ctx->bs);
  if (!cbuf) return EXT4_FSCK_ERR_NOMEM;

  uint64_t prev_idx_blk = *min_lblk;
  int rc = 0;
  for (uint16_t i = 0; i < entries; i++) {
    const uint8_t *e = node + 12u + (uint32_t)i * 12u;
    uint32_t ei_block = rd32(e + 0);
    uint32_t leaf_lo = rd32(e + 4);
    uint16_t leaf_hi = rd16(e + 8);
    if ((i > 0 && (uint64_t)ei_block <= prev_idx_blk) ||
        (uint64_t)ei_block < *min_lblk) {
      record_issue(ctx, 0);
      rc = FSCK_STRUCT_ERR;
      break;
    }
    uint64_t child = ((uint64_t)leaf_hi << 32) | leaf_lo;
    if (!valid_blk(ctx, child)) {
      record_issue(ctx, 0);
      rc = FSCK_STRUCT_ERR;
      break;
    }
    claim_block(ctx, child);
    if (fsck_read_blk(ctx, child, cbuf) != 0) {
      ctx->free_fn(cbuf);
      return EXT4_FSCK_ERR_IO;
    }
    if (ctx->has_csum) {
      uint16_t cmax = rd16(cbuf + 4);
      uint32_t tail_off = 12u + (uint32_t)cmax * 12u;
      if (cmax == 0 || tail_off + 4u > ctx->bs) {
        record_issue(ctx, 0);
        rc = FSCK_STRUCT_ERR;
        break;
      }
      uint32_t want = rd32(cbuf + tail_off);
      uint32_t got = calc_ino_block_csum(ctx, ino, gen, cbuf, tail_off);
      if (want != got) {
        record_issue(ctx, 0);
        rc = FSCK_STRUCT_ERR;
        break;
      }
    }
    uint64_t child_min = ei_block;
    int crc = validate_extent_node(ctx, ino, gen, cbuf, 0, (int)depth - 1,
                                   &child_min, end_lblk);
    if (crc < 0) {
      ctx->free_fn(cbuf);
      return crc;
    }
    if (crc != 0) rc = FSCK_STRUCT_ERR;
    prev_idx_blk = ei_block;
  }

  ctx->free_fn(cbuf);
  return rc;
}

static int validate_indirect_tree(struct fsck_ctx *ctx, uint32_t blk,
                                  int depth) {
  if (blk == 0) return 0;
  if (!valid_blk(ctx, (uint64_t)blk)) {
    record_issue(ctx, 0);
    return FSCK_STRUCT_ERR;
  }
  claim_block(ctx, (uint64_t)blk);
  if (depth == 0) return 0;

  uint8_t *ibuf = (uint8_t *)ctx->alloc_fn(ctx->bs);
  if (!ibuf) return EXT4_FSCK_ERR_NOMEM;
  if (fsck_read_blk(ctx, (uint64_t)blk, ibuf) != 0) {
    ctx->free_fn(ibuf);
    return EXT4_FSCK_ERR_IO;
  }
  int rc = 0;
  for (uint32_t i = 0; i < ctx->ppb; i++) {
    uint32_t ch = rd32(ibuf + i * 4u);
    if (!ch) continue;
    int crc = validate_indirect_tree(ctx, ch, depth - 1);
    if (crc < 0) {
      ctx->free_fn(ibuf);
      return crc;
    }
    if (crc != 0) rc = FSCK_STRUCT_ERR;
  }
  ctx->free_fn(ibuf);
  return rc;
}

static int validate_inode_blocks(struct fsck_ctx *ctx, uint32_t ino,
                                 const uint8_t *raw) {
  uint16_t mode = rd16(raw + 0x00);
  uint32_t blocks_lo = rd32(raw + 0x1C);
  uint32_t flags = rd32(raw + 0x20);
  uint32_t gen = rd32(raw + 0x64);
  uint64_t file_acl = rd32(raw + 0x68);
  if (ctx->is_64bit && ctx->inode_size >= 128u) {
    file_acl |= ((uint64_t)rd16(raw + 0x76) << 32);
  }

  /* External EA block (may be shared by multiple inodes via h_refcount) */
  if (file_acl != 0) {
    if (!valid_blk(ctx, file_acl)) {
      record_issue(ctx, 0);
    } else if (!pbit_get(&ctx->blk_seen, file_acl)) {
      if (fsck_read_blk(ctx, file_acl, ctx->blk_buf2) == 0 &&
          rd32(ctx->blk_buf2) == 0xEA020000u) {
        pbit_set(&ctx->blk_seen, file_acl);
      } else {
        claim_block(ctx, file_acl);
      }
    } else {
      /* Already seen: valid only if it's an EA block with refcount > 1 */
      if (fsck_read_blk(ctx, file_acl, ctx->blk_buf2) != 0 ||
          rd32(ctx->blk_buf2) != 0xEA020000u ||
          rd32(ctx->blk_buf2 + 4) < 2u) {
        pbit_set(&ctx->blk_dup, file_acl);
        record_issue(ctx, 0);
      }
    }
  }

  uint16_t fmt = mode & EXT2_S_IFMT;
  if (fmt != EXT2_S_IFREG && fmt != EXT2_S_IFDIR && fmt != EXT2_S_IFLNK) {
    return 0;
  }

  /* Fast symlink: target inline in i_block[0..14] */
  if (fmt == EXT2_S_IFLNK) {
    uint32_t acl_secs = file_acl ? ctx->spb : 0u;
    if (blocks_lo <= acl_secs) return 0;
  }

  if (flags & EXT4_EXTENTS_FL) {
    uint64_t min_lblk = 0, end_lblk = 0;
    return validate_extent_node(ctx, ino, gen, raw + 0x28, 1, 0, &min_lblk,
                                &end_lblk);
  }

  int rc = 0;
  for (int i = 0; i < 12; i++) {
    uint32_t b = rd32(raw + 0x28 + (uint32_t)i * 4u);
    if (b) {
      int crc = validate_indirect_tree(ctx, b, 0);
      if (crc != 0) rc = crc;
    }
  }
  for (int d = 1; d <= 3; d++) {
    uint32_t b = rd32(raw + 0x28 + (uint32_t)(11 + d) * 4u);
    if (b) {
      int crc = validate_indirect_tree(ctx, b, d);
      if (crc < 0) return crc;
      if (crc != 0) rc = FSCK_STRUCT_ERR;
    }
  }
  return rc;
}

static int mark_fs_metadata_blocks(struct fsck_ctx *ctx) {
  /* Primary SB + GDT, plus sparse backup SB + GDT */
  for (uint32_t g = 0; g < ctx->groups; g++) {
    if (group_has_super(ctx, g)) {
      uint64_t sb_blk =
          (uint64_t)ctx->first_data_block + (uint64_t)g * ctx->bpg;
      if (sb_blk < ctx->blocks_count) {
        pbit_set(&ctx->blk_seen, sb_blk);
        for (uint64_t b = 1; b <= ctx->gdt_blocks; b++) {
          if (sb_blk + b < ctx->blocks_count) {
            pbit_set(&ctx->blk_seen, sb_blk + b);
          }
        }
      }
    }
  }

  /* Per-group bitmaps and inode tables */
  for (uint32_t g = 0; g < ctx->groups; g++) {
    struct fsck_gd gd;
    if (gd_read(ctx, g, &gd, ctx->blk_buf) != 0) return EXT4_FSCK_ERR_IO;
    uint64_t byte = (uint64_t)g * (uint64_t)ctx->desc_size;
    uint32_t off = (uint32_t)(byte & (ctx->bs - 1u));
    int gret = gd_validate_bounds(ctx, g, &gd, ctx->blk_buf + off);
    if (gret == -1) {
      record_issue(ctx, 0);
      return EXT4_FSCK_UNFIXED;
    }
    if (gret == -2) {
      /* Bad GDT csum: track per-group so Pass 4 reconciles & fixes cleanly */
      pbit_set(&ctx->gd_csum_bad, g);
    }
    pbit_set(&ctx->blk_seen, gd.bbitmap);
    pbit_set(&ctx->blk_seen, gd.ibitmap);
    for (uint32_t k = 0; k < ctx->itb_per_group; k++) {
      pbit_set(&ctx->blk_seen, gd.itable + k);
    }
  }
  return 0;
}

static int pass1_scan_inodes(struct fsck_ctx *ctx) {
  int mrc = mark_fs_metadata_blocks(ctx);
  if (mrc != 0) return mrc;

  uint8_t *ibm_buf = (uint8_t *)ctx->alloc_fn(ctx->bs);
  uint8_t *raw_ino = (uint8_t *)ctx->alloc_fn(ctx->inode_size);
  if (!ibm_buf || !raw_ino) {
    if (ibm_buf) ctx->free_fn(ibm_buf);
    if (raw_ino) ctx->free_fn(raw_ino);
    return EXT4_FSCK_ERR_NOMEM;
  }

  /* Walk the superblock s_last_orphan singly-linked list (i_dtime = next ino)
   * so Pass 1 recognizes orphan-list inodes whose i_dtime holds a next pointer
   * instead of a deletion timestamp. */
  if (ctx->s_last_orphan != 0u) {
    uint32_t cur = ctx->s_last_orphan;
    uint32_t hops = 0;
    while (cur >= ctx->first_ino && cur <= ctx->inodes_count &&
           hops < ctx->inodes_count) {
      if (pbit_get(&ctx->ino_orphan_list, cur)) break;
      pbit_set(&ctx->ino_orphan_list, cur);
      if (read_inode_raw(ctx, cur, raw_ino) != 0) break;
      cur = rd32(raw_ino + 0x14);
      hops++;
    }
  }

  uint32_t inodes_used = 0;
  for (uint32_t g = 0; g < ctx->groups; g++) {
    struct fsck_gd gd;
    if (gd_read(ctx, g, &gd, ctx->blk_buf) != 0) {
      ctx->free_fn(ibm_buf);
      ctx->free_fn(raw_ino);
      return EXT4_FSCK_ERR_IO;
    }
    if (gd.flags & EXT4_BG_INODE_UNINIT) {
      if (g == 0) {
        record_issue(ctx, 0);
      } else {
        continue;
      }
    }
    if (fsck_read_blk(ctx, gd.ibitmap, ibm_buf) != 0) {
      ctx->free_fn(ibm_buf);
      ctx->free_fn(raw_ino);
      return EXT4_FSCK_ERR_IO;
    }

    uint32_t cur_itb = 0xFFFFFFFFu;
    for (uint32_t idx = 0; idx < ctx->ipg; idx++) {
      uint32_t ino = g * ctx->ipg + idx + 1u;
      if (ino > ctx->inodes_count) break;
      int used = (ibm_buf[idx >> 3] >> (idx & 7u)) & 1u;
      if (!used) continue;

      inodes_used++;
      uint64_t byte = (uint64_t)idx * (uint64_t)ctx->inode_size;
      uint32_t itb_rel = (uint32_t)(byte >> ctx->log_bs);
      uint32_t off = (uint32_t)(byte & (ctx->bs - 1u));
      if (itb_rel != cur_itb) {
        if (fsck_read_blk(ctx, gd.itable + itb_rel, ctx->blk_buf) != 0) {
          ctx->free_fn(ibm_buf);
          ctx->free_fn(raw_ino);
          return EXT4_FSCK_ERR_IO;
        }
        cur_itb = itb_rel;
      }
      fsck_copy(raw_ino, ctx->blk_buf + off, ctx->inode_size);

      uint16_t mode = rd16(raw_ino + 0x00);
      uint32_t dtime = rd32(raw_ino + 0x14);
      uint16_t links = rd16(raw_ino + 0x1A);

      if (ino < ctx->first_ino && ino != EXT2_ROOT_INO) {
        if (mode == 0) {
          /* Unused reserved inode (< first_ino) keeps its bitmap bit set */
          continue;
        }
      } else {
        int on_orphan_list = pbit_get(&ctx->ino_orphan_list, ino);
        int is_orphan_cand = (mode != 0 && links == 0 &&
                              (dtime == 0 || on_orphan_list));
        if (mode == 0 || (dtime != 0 && !is_orphan_cand)) {
          /* Bitmap says used, inode is deleted or zeroed */
          record_issue(ctx, 0);
          continue;
        }
      }

      /* Validate mode type */
      uint16_t fmt = mode & EXT2_S_IFMT;
      if (fmt != EXT2_S_IFREG && fmt != EXT2_S_IFDIR && fmt != EXT2_S_IFLNK &&
          fmt != EXT2_S_IFCHR && fmt != EXT2_S_IFBLK && fmt != EXT2_S_IFIFO &&
          fmt != EXT2_S_IFSOCK) {
        record_issue(ctx, 0);
        continue;
      }

      if (ctx->has_csum) {
        uint32_t want = stored_inode_csum(ctx, raw_ino);
        uint32_t got = calc_inode_csum(ctx, ino, raw_ino);
        if (want != got) {
          record_issue(ctx, 0);
        }
      }

      pbit_set(&ctx->ino_seen, ino);
      pu8_set(&ctx->ino_ftype, ino, mode_to_ft(mode));
      if (fmt == EXT2_S_IFDIR) {
        pbit_set(&ctx->ino_dir, ino);
      }
      pu16_set(&ctx->ino_link_disk, ino, links);

      int brc = validate_inode_blocks(ctx, ino, raw_ino);
      if (brc < 0) {
        ctx->free_fn(ibm_buf);
        ctx->free_fn(raw_ino);
        return brc;
      }
    }
  }

  ctx->stats.inodes_used = inodes_used;
  ctx->free_fn(ibm_buf);
  ctx->free_fn(raw_ino);
  return 0;
}

/* ---- Pass 2: Directory validation & link counting --------------------- */

static int validate_linear_dir_block(struct fsck_ctx *ctx, uint32_t dir_ino,
                                     uint32_t gen, uint64_t lb,
                                     const uint8_t *blk) {
  uint32_t end_off = ctx->bs;
  if (ctx->has_csum) {
    if (validate_dir_tail(ctx, dir_ino, gen, blk) != 0) {
      record_issue(ctx, 0);
      return -1;
    }
    end_off = ctx->bs - 12u;
  }

  uint32_t off = 0;
  int entry_idx = 0;
  while (off < end_off) {
    if (off + 8u > end_off) {
      record_issue(ctx, 0);
      return -1;
    }
    uint32_t e_ino = rd32(blk + off);
    uint16_t rec_len = rd16(blk + off + 4);
    uint16_t name_len = ctx->filetype ? (uint16_t)blk[off + 6] : rd16(blk + off + 6);
    uint8_t ftype = blk[off + 7];

    if (rec_len < 8u || (rec_len & 3u) != 0 || off + rec_len > end_off) {
      record_issue(ctx, 0);
      return -1;
    }

    if (e_ino != 0) {
      if (name_len == 0 || name_len > EXT2_NAME_MAX ||
          (uint32_t)name_len + 8u > rec_len) {
        record_issue(ctx, 0);
        return -1;
      }
      if (e_ino > ctx->inodes_count || !pbit_get(&ctx->ino_seen, e_ino)) {
        record_issue(ctx, 0);
      } else {
        uint16_t cur_links = pu16_get(&ctx->ino_link_calc, e_ino);
        if (cur_links < 0xFFFFu) {
          pu16_set(&ctx->ino_link_calc, e_ino, (uint16_t)(cur_links + 1u));
        }

        if (ctx->filetype) {
          uint8_t want_ft = pu8_get(&ctx->ino_ftype, e_ino);
          if (ftype != want_ft) {
            record_issue(ctx, 0);
          }
        }
      }

      if (lb == 0 && entry_idx == 0) {
        if (name_len != 1u || blk[off + 8] != '.' || e_ino != dir_ino) {
          record_issue(ctx, 0);
        }
      } else if (lb == 0 && entry_idx == 1) {
        if (name_len != 2u || blk[off + 8] != '.' || blk[off + 9] != '.' ||
            !pbit_get(&ctx->ino_dir, e_ino) ||
            (dir_ino == EXT2_ROOT_INO && e_ino != EXT2_ROOT_INO)) {
          record_issue(ctx, 0);
        }
      }
    }
    entry_idx++;
    off += rec_len;
  }
  return (off == end_off) ? 0 : -1;
}

static int pass2_validate_dirs(struct fsck_ctx *ctx) {
  if (!pbit_get(&ctx->ino_seen, EXT2_ROOT_INO) ||
      !pbit_get(&ctx->ino_dir, EXT2_ROOT_INO)) {
    record_issue(ctx, 0);
    return 0;
  }

  uint8_t *dir_ino_buf = (uint8_t *)ctx->alloc_fn(ctx->inode_size);
  uint8_t *dbuf = (uint8_t *)ctx->alloc_fn(ctx->bs);
  if (!dir_ino_buf || !dbuf) {
    if (dir_ino_buf) ctx->free_fn(dir_ino_buf);
    if (dbuf) ctx->free_fn(dbuf);
    return EXT4_FSCK_ERR_NOMEM;
  }

  for (uint32_t ino = 1; ino <= ctx->inodes_count; ino++) {
    if (!pbit_get(&ctx->ino_dir, ino)) continue;
    if (read_inode_raw(ctx, ino, dir_ino_buf) != 0) {
      record_issue(ctx, 0);
      continue;
    }

    uint64_t size = rd32(dir_ino_buf + 0x04);
    uint32_t flags = rd32(dir_ino_buf + 0x20);
    uint32_t gen = rd32(dir_ino_buf + 0x64);
    uint64_t nblk = size >> ctx->log_bs;
    if (nblk == 0 || (size & (ctx->bs - 1u)) != 0) {
      record_issue(ctx, 0);
      continue;
    }

    int is_dx = (flags & EXT2_INDEX_FL) != 0;
    for (uint64_t lb = 0; lb < nblk; lb++) {
      uint64_t pblk = 0;
      if (bmap_ro(ctx, dir_ino_buf, ino, lb, &pblk) != 0 || pblk == 0) {
        record_issue(ctx, 0);
        continue;
      }
      if (fsck_read_blk(ctx, pblk, dbuf) != 0) {
        ctx->free_fn(dir_ino_buf);
        ctx->free_fn(dbuf);
        return EXT4_FSCK_ERR_IO;
      }

      if (is_dx && lb == 0) {
        /* Validate dx_root: '.' at 0 (rec_len 12) and '..' at 12 */
        uint32_t dot_ino = rd32(dbuf + 0);
        uint16_t dot_rl = rd16(dbuf + 4);
        uint32_t ddot_ino = rd32(dbuf + 12);
        uint16_t ddot_rl = rd16(dbuf + 16);
        if (dot_ino != ino || dot_rl != 12u || dbuf[6] != 1u || dbuf[8] != '.' ||
            ddot_rl != ctx->bs - 12u || dbuf[18] != 2u || dbuf[20] != '.' ||
            dbuf[21] != '.' || !pbit_get(&ctx->ino_dir, ddot_ino)) {
          record_issue(ctx, 0);
        } else {
          uint16_t c1 = pu16_get(&ctx->ino_link_calc, dot_ino);
          if (c1 < 0xFFFFu) pu16_set(&ctx->ino_link_calc, dot_ino, (uint16_t)(c1 + 1u));
          uint16_t c2 = pu16_get(&ctx->ino_link_calc, ddot_ino);
          if (c2 < 0xFFFFu) pu16_set(&ctx->ino_link_calc, ddot_ino, (uint16_t)(c2 + 1u));
        }
        continue;
      }
      if (is_dx && rd32(dbuf + 0) == 0u && rd16(dbuf + 4) == ctx->bs &&
          rd16(dbuf + 8) <= (ctx->bs - 8u) / 8u) {
        /* Interior dx_node block */
        continue;
      }

      (void)validate_linear_dir_block(ctx, ino, gen, lb, dbuf);
    }
  }

  ctx->free_fn(dir_ino_buf);
  ctx->free_fn(dbuf);
  return 0;
}

/* ---- Pass 3: Link counts & zero-link orphan reclamation --------------- */

static void unclaim_block(struct fsck_ctx *ctx, uint64_t blk) {
  if (!valid_blk(ctx, blk)) return;
  if (pbit_get(&ctx->blk_dup, blk)) return;
  pbit_clear(&ctx->blk_seen, blk);
}

static int unclaim_extent_node(struct fsck_ctx *ctx, const uint8_t *node,
                               int is_root, int expected_depth) {
  uint16_t magic = rd16(node + 0);
  uint16_t entries = rd16(node + 2);
  uint16_t max_ent = rd16(node + 4);
  uint16_t depth = rd16(node + 6);
  uint16_t max_cap = is_root
                         ? 4u
                         : (uint16_t)((ctx->bs - 12u -
                                       (ctx->has_csum ? 4u : 0u)) /
                                      12u);
  if (magic != EXT4_EXT_MAGIC || max_ent == 0 || max_ent > max_cap ||
      entries > max_ent) {
    return 0;
  }
  if (is_root) {
    if (depth > FSCK_MAX_EXTENT_DEPTH) return 0;
  } else if ((int)depth != expected_depth) {
    return 0;
  }
  if (depth == 0) {
    for (uint16_t i = 0; i < entries; i++) {
      const uint8_t *e = node + 12u + (uint32_t)i * 12u;
      uint16_t ee_len_raw = rd16(e + 4);
      uint16_t ee_start_hi = rd16(e + 6);
      uint32_t ee_start_lo = rd32(e + 8);
      uint32_t ee_len = (ee_len_raw > EXT4_EXT_MAX_LEN)
                            ? (ee_len_raw - EXT4_EXT_MAX_LEN)
                            : ee_len_raw;
      uint64_t phys = ((uint64_t)ee_start_hi << 32) | ee_start_lo;
      if (ee_len == 0 || ee_len > EXT4_EXT_MAX_LEN || !valid_blk(ctx, phys) ||
          phys + (uint64_t)ee_len > ctx->blocks_count) {
        continue;
      }
      for (uint32_t k = 0; k < ee_len; k++) {
        unclaim_block(ctx, phys + k);
      }
    }
    return 0;
  }

  uint8_t *cbuf = (uint8_t *)ctx->alloc_fn(ctx->bs);
  if (!cbuf) return EXT4_FSCK_ERR_NOMEM;
  for (uint16_t i = 0; i < entries; i++) {
    const uint8_t *e = node + 12u + (uint32_t)i * 12u;
    uint32_t leaf_lo = rd32(e + 4);
    uint16_t leaf_hi = rd16(e + 8);
    uint64_t child = ((uint64_t)leaf_hi << 32) | leaf_lo;
    if (!valid_blk(ctx, child)) continue;
    if (fsck_read_blk(ctx, child, cbuf) == 0) {
      int crc = unclaim_extent_node(ctx, cbuf, 0, (int)depth - 1);
      if (crc < 0) {
        ctx->free_fn(cbuf);
        return crc;
      }
    }
    unclaim_block(ctx, child);
  }
  ctx->free_fn(cbuf);
  return 0;
}

static int unclaim_indirect_tree(struct fsck_ctx *ctx, uint32_t blk,
                                 int depth) {
  if (blk == 0 || !valid_blk(ctx, (uint64_t)blk)) return 0;
  if (depth > 0) {
    uint8_t *ibuf = (uint8_t *)ctx->alloc_fn(ctx->bs);
    if (!ibuf) return EXT4_FSCK_ERR_NOMEM;
    if (fsck_read_blk(ctx, (uint64_t)blk, ibuf) == 0) {
      for (uint32_t i = 0; i < ctx->ppb; i++) {
        uint32_t ch = rd32(ibuf + i * 4u);
        if (!ch) continue;
        int crc = unclaim_indirect_tree(ctx, ch, depth - 1);
        if (crc < 0) {
          ctx->free_fn(ibuf);
          return crc;
        }
      }
    }
    ctx->free_fn(ibuf);
  }
  unclaim_block(ctx, (uint64_t)blk);
  return 0;
}

static int unclaim_inode_blocks(struct fsck_ctx *ctx, const uint8_t *raw) {
  uint16_t mode = rd16(raw + 0x00);
  uint32_t blocks_lo = rd32(raw + 0x1C);
  uint32_t flags = rd32(raw + 0x20);
  uint64_t file_acl = rd32(raw + 0x68);
  if (ctx->is_64bit && ctx->inode_size >= 128u) {
    file_acl |= ((uint64_t)rd16(raw + 0x76) << 32);
  }
  if (file_acl != 0 && valid_blk(ctx, file_acl)) {
    if (fsck_read_blk(ctx, file_acl, ctx->blk_buf2) == 0 &&
        rd32(ctx->blk_buf2) == 0xEA020000u) {
      uint32_t refs = rd32(ctx->blk_buf2 + 4);
      if (refs <= 1u) {
        unclaim_block(ctx, file_acl);
      }
    } else {
      unclaim_block(ctx, file_acl);
    }
  }

  uint16_t fmt = mode & EXT2_S_IFMT;
  if (fmt != EXT2_S_IFREG && fmt != EXT2_S_IFDIR && fmt != EXT2_S_IFLNK) {
    return 0;
  }
  if (fmt == EXT2_S_IFLNK) {
    uint32_t acl_secs = file_acl ? ctx->spb : 0u;
    if (blocks_lo <= acl_secs) return 0;
  }
  if (flags & EXT4_EXTENTS_FL) {
    return unclaim_extent_node(ctx, raw + 0x28, 1, 0);
  }
  for (int i = 0; i < 12; i++) {
    uint32_t b = rd32(raw + 0x28 + (uint32_t)i * 4u);
    if (b) unclaim_block(ctx, (uint64_t)b);
  }
  for (int d = 1; d <= 3; d++) {
    uint32_t b = rd32(raw + 0x28 + (uint32_t)(11 + d) * 4u);
    if (b) {
      int crc = unclaim_indirect_tree(ctx, b, d);
      if (crc < 0) return crc;
    }
  }
  return 0;
}

static int reclaim_orphan_inode(struct fsck_ctx *ctx, uint32_t ino) {
  if (ino < ctx->first_ino || ino > ctx->inodes_count) return 0;
  uint32_t g = (ino - 1u) / ctx->ipg;
  uint32_t idx = (ino - 1u) % ctx->ipg;

  struct fsck_gd gd;
  if (gd_read(ctx, g, &gd, ctx->blk_buf) != 0) return EXT4_FSCK_ERR_IO;
  if (!valid_blk(ctx, gd.itable) ||
      gd.itable + ctx->itb_per_group > ctx->blocks_count) {
    return EXT4_FSCK_ERR_IO;
  }

  uint64_t byte = (uint64_t)idx * (uint64_t)ctx->inode_size;
  uint64_t itb_blk = gd.itable + (byte >> ctx->log_bs);
  uint32_t off = (uint32_t)(byte & (ctx->bs - 1u));

  uint8_t *itb_buf = (uint8_t *)ctx->alloc_fn(ctx->bs);
  if (!itb_buf) return EXT4_FSCK_ERR_NOMEM;
  if (fsck_read_blk(ctx, itb_blk, itb_buf) != 0) {
    ctx->free_fn(itb_buf);
    return EXT4_FSCK_ERR_IO;
  }

  uint8_t *raw = itb_buf + off;
  int urc = unclaim_inode_blocks(ctx, raw);
  if (urc < 0) {
    ctx->free_fn(itb_buf);
    return urc;
  }

  /* Clear inode metadata and set non-zero deletion time */
  uint32_t del_time = rd32(ctx->sb + 0x30); /* s_wtime */
  if (del_time == 0) del_time = rd32(ctx->sb + 0x2C); /* s_mtime */
  if (del_time == 0) del_time = 1u;

  wr16(raw + 0x00, 0u);        /* i_mode */
  wr32(raw + 0x04, 0u);        /* i_size_lo */
  wr32(raw + 0x14, del_time);  /* i_dtime */
  wr16(raw + 0x1A, 0u);        /* i_links_count */
  wr32(raw + 0x1C, 0u);        /* i_blocks_lo */
  wr32(raw + 0x20, 0u);        /* i_flags */
  fsck_zero(raw + 0x28, 60u);  /* i_block[0..14] */
  wr32(raw + 0x68, 0u);        /* i_file_acl_lo */
  wr32(raw + 0x6C, 0u);        /* i_size_high */
  wr16(raw + 0x74, 0u);        /* i_blocks_high */
  wr16(raw + 0x76, 0u);        /* i_file_acl_high */

  if (ctx->has_csum) {
    uint32_t csum = calc_inode_csum(ctx, ino, raw);
    wr16(raw + 0x7C, (uint16_t)(csum & 0xFFFFu));
    if (ctx->inode_size >= 132u && rd16(raw + 0x80) >= 4u) {
      wr16(raw + 0x82, (uint16_t)(csum >> 16));
    }
  }

  if (fsck_write_blk(ctx, itb_blk, itb_buf) != 0) {
    ctx->free_fn(itb_buf);
    return EXT4_FSCK_ERR_IO;
  }
  ctx->free_fn(itb_buf);

  pbit_clear(&ctx->ino_seen, ino);
  pbit_clear(&ctx->ino_dir, ino);
  pbit_set(&ctx->ino_reclaimed, ino);
  if (ctx->stats.inodes_used > 0) ctx->stats.inodes_used--;
  ctx->stats.orphans_reclaimed++;
  record_issue(ctx, 1);

  struct log_buf lb;
  lb_init(&lb);
  lb_str(&lb, "[FSCK] reclaimed zero-link orphan inode ");
  lb_u64(&lb, ino);
  fsck_log_msg(ctx, lb.data);
  return 0;
}

static int pass3_check_links(struct fsck_ctx *ctx) {
  int has_dir_nlink =
      (ctx->feat_ro & EXT4_FEATURE_RO_COMPAT_DIR_NLINK) != 0;
  int can_fix = (ctx->opts.preen && !ctx->opts.check_only &&
                 ctx->dev->write != NULL);

  for (uint32_t ino = 1; ino <= ctx->inodes_count; ino++) {
    if (ino < ctx->first_ino && ino != EXT2_ROOT_INO) continue;
    if (!pbit_get(&ctx->ino_seen, ino)) continue;

    uint16_t disk_l = pu16_get(&ctx->ino_link_disk, ino);
    uint16_t calc_l = pu16_get(&ctx->ino_link_calc, ino);

    if (disk_l == 0u && calc_l == 0u && ino >= ctx->first_ino) {
      if (can_fix && !pbit_get(&ctx->ino_dir, ino)) {
        int rrc = reclaim_orphan_inode(ctx, ino);
        if (rrc < 0) return rrc;
      } else {
        record_issue(ctx, 0);
        struct log_buf lb;
        lb_init(&lb);
        lb_str(&lb, "[FSCK] unattached zero-link orphan inode ");
        lb_u64(&lb, ino);
        fsck_log_msg(ctx, lb.data);
      }
      continue;
    }

    if (disk_l == calc_l) continue;

    if (has_dir_nlink && pbit_get(&ctx->ino_dir, ino) && disk_l == 1u &&
        calc_l >= 65000u) {
      continue;
    }
    record_issue(ctx, 0);
  }
  return 0;
}

/* ---- Pass 4: Bitmaps, GDT & Superblock reconciliation ----------------- */

static void wr_gd_counts_and_csum(struct fsck_ctx *ctx, uint32_t g,
                                  uint8_t *gd_p, uint32_t free_b,
                                  uint32_t free_i, uint32_t dirs,
                                  uint16_t flags, uint32_t bbm_csum,
                                  uint32_t ibm_csum, uint32_t itable_unused) {
  wr16(gd_p + 0x0C, (uint16_t)(free_b & 0xFFFFu));
  wr16(gd_p + 0x0E, (uint16_t)(free_i & 0xFFFFu));
  wr16(gd_p + 0x10, (uint16_t)(dirs & 0xFFFFu));
  wr16(gd_p + 0x12, flags);
  wr16(gd_p + 0x18, (uint16_t)(bbm_csum & 0xFFFFu));
  wr16(gd_p + 0x1A, (uint16_t)(ibm_csum & 0xFFFFu));
  wr16(gd_p + 0x1C, (uint16_t)(itable_unused & 0xFFFFu));

  if (ctx->is_64bit) {
    wr16(gd_p + 0x2C, (uint16_t)(free_b >> 16));
    wr16(gd_p + 0x2E, (uint16_t)(free_i >> 16));
    wr16(gd_p + 0x30, (uint16_t)(dirs >> 16));
    wr16(gd_p + 0x38, (uint16_t)(bbm_csum >> 16));
    wr16(gd_p + 0x3A, (uint16_t)(ibm_csum >> 16));
    wr16(gd_p + 0x3C, (uint16_t)(itable_unused >> 16));
  }

  if (ctx->has_csum) {
    wr16(gd_p + 0x1E, calc_gdt_csum(ctx, g, gd_p));
  }
}

static int pass4_reconcile(struct fsck_ctx *ctx) {
  uint8_t *bm = (uint8_t *)ctx->alloc_fn(ctx->bs);
  if (!bm) return EXT4_FSCK_ERR_NOMEM;

  int can_fix = (ctx->opts.preen && !ctx->opts.check_only &&
                 ctx->dev->write != NULL);
  uint64_t total_free_b = 0;
  uint32_t total_free_i = 0;
  uint64_t total_used_b = 0;

  for (uint32_t g = 0; g < ctx->groups; g++) {
    uint64_t byte = (uint64_t)g * (uint64_t)ctx->desc_size;
    uint64_t gdt_blk = ctx->gdt_block + (byte >> ctx->log_bs);
    uint32_t gdt_off = (uint32_t)(byte & (ctx->bs - 1u));

    struct fsck_gd gd;
    if (gd_read(ctx, g, &gd, ctx->blk_buf) != 0) {
      ctx->free_fn(bm);
      return EXT4_FSCK_ERR_IO;
    }
    uint8_t *gd_p = ctx->blk_buf + gdt_off;

    /* 1. Block bitmap reconciliation for group g */
    uint64_t g_start = (uint64_t)ctx->first_data_block + (uint64_t)g * ctx->bpg;
    uint64_t g_left =
        (ctx->blocks_count > g_start) ? (ctx->blocks_count - g_start) : 0u;
    uint32_t nblks_g =
        (g_left < (uint64_t)ctx->bpg) ? (uint32_t)g_left : ctx->bpg;

    uint32_t used_b_g = 0;
    for (uint32_t bit = 0; bit < nblks_g; bit++) {
      if (pbit_get(&ctx->blk_seen, g_start + bit)) used_b_g++;
    }
    uint32_t actual_free_b = nblks_g - used_b_g;
    total_free_b += actual_free_b;
    total_used_b += used_b_g;

    uint32_t bbm_csum = gd.bbitmap_csum;
    uint16_t new_flags = gd.flags;
    uint32_t bbm_bytes = (ctx->bpg + 7u) / 8u;

    if (gd.flags & EXT4_BG_BLOCK_UNINIT) {
      if (used_b_g > 0) {
        if (can_fix) {
          new_flags &= (uint16_t)~EXT4_BG_BLOCK_UNINIT;
          fsck_zero(bm, ctx->bs);
          for (uint32_t bit = 0; bit < nblks_g; bit++) {
            if (pbit_get(&ctx->blk_seen, g_start + bit)) {
              bm[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
            }
          }
          for (uint32_t bit = nblks_g; bit < ctx->bs * 8u; bit++) {
            bm[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
          }
          if (ctx->has_csum) bbm_csum = calc_bitmap_csum(ctx, bm, bbm_bytes);
          if (fsck_write_blk(ctx, gd.bbitmap, bm) != 0) {
            ctx->free_fn(bm);
            return EXT4_FSCK_ERR_IO;
          }
          record_issue(ctx, 1);
        } else {
          record_issue(ctx, 0);
        }
      }
    } else {
      if (fsck_read_blk(ctx, gd.bbitmap, bm) != 0) {
        ctx->free_fn(bm);
        return EXT4_FSCK_ERR_IO;
      }
      int bbm_dirty = 0;
      for (uint32_t bit = 0; bit < nblks_g; bit++) {
        int on_disk = (bm[bit >> 3] >> (bit & 7u)) & 1u;
        int seen = pbit_get(&ctx->blk_seen, g_start + bit);
        if (on_disk && !seen) {
          /* Orphaned / leaked block */
          if (can_fix) {
            bm[bit >> 3] &= (uint8_t)~(1u << (bit & 7u));
            bbm_dirty = 1;
            record_issue(ctx, 1);
          } else {
            record_issue(ctx, 0);
          }
        } else if (!on_disk && seen) {
          /* Missing bit for a live block */
          if (can_fix && !pbit_get(&ctx->blk_dup, g_start + bit)) {
            bm[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
            bbm_dirty = 1;
            record_issue(ctx, 1);
          } else {
            record_issue(ctx, 0);
          }
        }
      }
      if (ctx->has_csum) {
        uint32_t calc = calc_bitmap_csum(ctx, bm, bbm_bytes);
        if (!bbm_dirty && calc != gd.bbitmap_csum) {
          record_issue(ctx, 0);
        } else if (bbm_dirty) {
          bbm_csum = calc;
        }
      }
      if (bbm_dirty) {
        if (fsck_write_blk(ctx, gd.bbitmap, bm) != 0) {
          ctx->free_fn(bm);
          return EXT4_FSCK_ERR_IO;
        }
      }
    }

    /* 2. Inode bitmap & directory count reconciliation for group g */
    uint32_t actual_free_i = ctx->ipg;
    uint32_t actual_dirs = 0;
    uint32_t ibm_csum = gd.ibitmap_csum;
    uint32_t ibm_bytes = (ctx->ipg + 7u) / 8u;
    uint32_t new_itable_unused = gd.itable_unused;

    if (gd.flags & EXT4_BG_INODE_UNINIT) {
      actual_free_i = ctx->ipg;
      actual_dirs = 0;
    } else {
      if (fsck_read_blk(ctx, gd.ibitmap, bm) != 0) {
        ctx->free_fn(bm);
        return EXT4_FSCK_ERR_IO;
      }
      int ibm_dirty = 0;
      uint32_t used_i_g = 0;
      int32_t max_used_idx = -1;
      for (uint32_t idx = 0; idx < ctx->ipg; idx++) {
        uint32_t ino = g * ctx->ipg + idx + 1u;
        if (ino > ctx->inodes_count) break;
        if (pbit_get(&ctx->ino_reclaimed, ino) &&
            ((bm[idx >> 3] >> (idx & 7u)) & 1u)) {
          bm[idx >> 3] &= (uint8_t)~(1u << (idx & 7u));
          ibm_dirty = 1;
        }
        if ((bm[idx >> 3] >> (idx & 7u)) & 1u) {
          used_i_g++;
          max_used_idx = (int32_t)idx;
        }
        if (pbit_get(&ctx->ino_dir, ino)) actual_dirs++;
      }
      actual_free_i = ctx->ipg - used_i_g;
      uint32_t max_unused = (max_used_idx >= 0)
                                ? (ctx->ipg - (uint32_t)(max_used_idx + 1))
                                : ctx->ipg;
      if (new_itable_unused > max_unused) {
        new_itable_unused = max_unused;
      }

      if (ctx->has_csum) {
        uint32_t calc = calc_bitmap_csum(ctx, bm, ibm_bytes);
        if (!ibm_dirty && calc != gd.ibitmap_csum) {
          record_issue(ctx, 0);
        } else if (ibm_dirty) {
          ibm_csum = calc;
        }
      }
      if (ibm_dirty && can_fix) {
        if (fsck_write_blk(ctx, gd.ibitmap, bm) != 0) {
          ctx->free_fn(bm);
          return EXT4_FSCK_ERR_IO;
        }
      }
    }
    total_free_i += actual_free_i;

    /* 3. Compare & repair GDT counts and GDT bg_checksum */
    int gd_csum_was_bad = pbit_get(&ctx->gd_csum_bad, g);
    int gd_counts_bad = (gd.free_b != actual_free_b ||
                         gd.free_i != actual_free_i ||
                         gd.dirs != actual_dirs);
    int gd_dirty = (new_flags != gd.flags || bbm_csum != gd.bbitmap_csum ||
                    ibm_csum != gd.ibitmap_csum ||
                    new_itable_unused != gd.itable_unused || gd_csum_was_bad);

    if (gd_counts_bad || gd_csum_was_bad) {
      if (can_fix) {
        record_issue(ctx, 1);
        gd_dirty = 1;
      } else {
        record_issue(ctx, 0);
      }
    }
    if (gd_dirty && can_fix) {
      wr_gd_counts_and_csum(ctx, g, gd_p, actual_free_b, actual_free_i,
                            actual_dirs, new_flags, bbm_csum, ibm_csum,
                            new_itable_unused);
      if (fsck_write_blk(ctx, gdt_blk, ctx->blk_buf) != 0) {
        ctx->free_fn(bm);
        return EXT4_FSCK_ERR_IO;
      }
    }
  }

  ctx->free_fn(bm);
  ctx->stats.blocks_used = total_used_b;

  /* 4. Superblock free counts, orphan head, mount count & s_state reconciliation */
  if (ctx->free_blocks != total_free_b || ctx->free_inodes != total_free_i) {
    if (can_fix) {
      wr32(ctx->sb + 0x0C, (uint32_t)(total_free_b & 0xFFFFFFFFull));
      if (ctx->is_64bit) {
        wr32(ctx->sb + 0x158, (uint32_t)(total_free_b >> 32));
      }
      wr32(ctx->sb + 0x10, total_free_i);
      ctx->free_blocks = total_free_b;
      ctx->free_inodes = total_free_i;
      ctx->sb_dirty = 1;
      record_issue(ctx, 1);
    } else {
      record_issue(ctx, 0);
    }
  }

  if (ctx->s_last_orphan != 0u) {
    if (can_fix && ctx->stats.issues_unfixed == 0) {
      wr32(ctx->sb + 0xE8, 0u);
      ctx->s_last_orphan = 0u;
      ctx->sb_dirty = 1;
      if (ctx->stats.orphans_reclaimed == 0) {
        record_issue(ctx, 1);
      }
    } else {
      record_issue(ctx, 0);
    }
  }

  if (!ctx->opts.check_only && ctx->dev->write &&
      ctx->stats.issues_unfixed == 0 && ctx->s_max_mnt_count > 0 &&
      ctx->s_mnt_count >= (uint16_t)ctx->s_max_mnt_count) {
    ctx->s_mnt_count = 0u;
    wr16(ctx->sb + 0x34, 0u);
    ctx->sb_dirty = 1;
    fsck_log_verbose(ctx, "[FSCK] max mount count reached; full check clean, reset s_mnt_count=0");
  }

  if (!(ctx->s_state & EXT2_VALID_FS) ||
      (ctx->s_state & (EXT2_ERROR_FS | EXT4_ORPHAN_FS)) ||
      (ctx->opts.replay_journal &&
       (ctx->feat_incompat & EXT4_FEATURE_INCOMPAT_RECOVER))) {
    ctx->stats.was_dirty = 1;
    if (ctx->stats.issues_unfixed == 0 && !ctx->opts.check_only &&
        ctx->dev->write) {
      ctx->s_state = EXT2_VALID_FS;
      wr16(ctx->sb + 0x3A, ctx->s_state);
      if (ctx->opts.replay_journal &&
          (ctx->feat_incompat & EXT4_FEATURE_INCOMPAT_RECOVER)) {
        ctx->feat_incompat &= ~(uint32_t)EXT4_FEATURE_INCOMPAT_RECOVER;
        wr32(ctx->sb + 0x60, ctx->feat_incompat);
      }
      ctx->sb_dirty = 1;
      if (ctx->stats.issues_found == 0) {
        record_issue(ctx, 1);
      } else {
        ctx->stats.issues_fixed++;
        ctx->stats.issues_found++;
      }
    } else if (ctx->opts.check_only || ctx->stats.issues_unfixed > 0) {
      record_issue(ctx, 0);
    }
  }

  if (ctx->sb_dirty && !ctx->opts.check_only && ctx->dev->write) {
    if (ctx->has_csum) {
      wr32(ctx->sb + 0x3FC, ext4_crc32c(~0u, ctx->sb, 0x3FC));
    }
    if (ctx->dev->write(ctx->dev->ctx, 2u, ctx->sb, 2u) != 0) {
      return EXT4_FSCK_ERR_IO;
    }
    ctx->sb_dirty = 0;
  }

  return 0;
}

/* ---- Public entry point: ext4_fsck_run -------------------------------- */

int ext4_fsck_run(const struct ext2_dev *dev,
                  const struct ext4_fsck_opts *opts,
                  void *(*alloc_fn)(size_t),
                  void (*free_fn)(void *),
                  void (*log_fn)(const char *),
                  struct ext4_fsck_stats *out) {
  if (!dev || !dev->read || dev->nsectors < 4u || !alloc_fn || !free_fn) {
    return EXT4_FSCK_ERR_INVAL;
  }

  struct ext4_fsck_opts def_opts = {0, 1, 0, 0, 1};
  const struct ext4_fsck_opts *use_opts = opts ? opts : &def_opts;
  if (!use_opts->check_only && !dev->write) {
    return EXT4_FSCK_ERR_INVAL;
  }

  struct fsck_ctx *ctx = (struct fsck_ctx *)alloc_fn(sizeof(struct fsck_ctx));
  if (!ctx) return EXT4_FSCK_ERR_NOMEM;
  fsck_zero(ctx, sizeof(struct fsck_ctx));
  ctx->dev = dev;
  ctx->opts = *use_opts;
  ctx->alloc_fn = alloc_fn;
  ctx->free_fn = free_fn;
  ctx->log_fn = log_fn;

  uint8_t primary_sb[1024];
  if (dev->read(dev->ctx, 2u, primary_sb, 2u) != 0) {
    free_fn(ctx);
    return EXT4_FSCK_ERR_IO;
  }

  int sb_rc = parse_and_validate_sb(primary_sb, dev->nsectors, ctx);
  if (sb_rc == -2) {
    /* Unsupported INCOMPAT feature */
    free_fn(ctx);
    return EXT4_FSCK_ERR_INVAL;
  }
  if (sb_rc != 0) {
    int brc = locate_and_restore_backup_sb(dev, primary_sb, ctx);
    if (brc != 0) {
      emit_log(log_fn, "[FSCK] invalid superblock and no valid backup found");
      free_fn(ctx);
      return (brc < 0) ? brc : EXT4_FSCK_ERR_INVAL;
    }
  }

  ctx->blk_buf = (uint8_t *)alloc_fn(ctx->bs);
  ctx->blk_buf2 = (uint8_t *)alloc_fn(ctx->bs);
  if (!ctx->blk_buf || !ctx->blk_buf2) {
    if (ctx->blk_buf) free_fn(ctx->blk_buf);
    if (ctx->blk_buf2) free_fn(ctx->blk_buf2);
    free_fn(ctx);
    return EXT4_FSCK_ERR_NOMEM;
  }

  /* Phase 1: JBD2 journal check & replay (if needed) */
  int jrc = run_jbd2_check_and_replay(ctx);
  if (jrc < 0) {
    free_fn(ctx->blk_buf);
    free_fn(ctx->blk_buf2);
    free_fn(ctx);
    return jrc;
  }

  /* Phase 2: Fast clean path */
  if (try_fast_clean_path(ctx)) {
    if (out) *out = ctx->stats;
    free_fn(ctx->blk_buf);
    free_fn(ctx->blk_buf2);
    free_fn(ctx);
    return EXT4_FSCK_OK;
  }

  /* Phase 3: Full 4-pass check */
  uint64_t blk_bm_bytes = (ctx->blocks_count + 7ull) / 8ull;
  uint64_t ino_bm_bytes = ((uint64_t)ctx->inodes_count + 8ull) / 8ull;
  uint64_t ino_ft_bytes = (uint64_t)ctx->inodes_count + 1ull;
  uint64_t link_arr_bytes = ((uint64_t)ctx->inodes_count + 1ull) * 2ull;
  uint64_t gd_bm_bytes = ((uint64_t)ctx->groups + 7ull) / 8ull;

  if (paged_init(&ctx->blk_seen, blk_bm_bytes, alloc_fn, free_fn) != 0 ||
      paged_init(&ctx->blk_dup, blk_bm_bytes, alloc_fn, free_fn) != 0 ||
      paged_init(&ctx->ino_seen, ino_bm_bytes, alloc_fn, free_fn) != 0 ||
      paged_init(&ctx->ino_dir, ino_bm_bytes, alloc_fn, free_fn) != 0 ||
      paged_init(&ctx->ino_ftype, ino_ft_bytes, alloc_fn, free_fn) != 0 ||
      paged_init(&ctx->ino_orphan_list, ino_bm_bytes, alloc_fn, free_fn) != 0 ||
      paged_init(&ctx->ino_reclaimed, ino_bm_bytes, alloc_fn, free_fn) != 0 ||
      paged_init(&ctx->ino_link_disk, link_arr_bytes, alloc_fn, free_fn) != 0 ||
      paged_init(&ctx->ino_link_calc, link_arr_bytes, alloc_fn, free_fn) != 0 ||
      paged_init(&ctx->gd_csum_bad, gd_bm_bytes, alloc_fn, free_fn) != 0) {
    paged_free(&ctx->blk_seen, free_fn);
    paged_free(&ctx->blk_dup, free_fn);
    paged_free(&ctx->ino_seen, free_fn);
    paged_free(&ctx->ino_dir, free_fn);
    paged_free(&ctx->ino_ftype, free_fn);
    paged_free(&ctx->ino_orphan_list, free_fn);
    paged_free(&ctx->ino_reclaimed, free_fn);
    paged_free(&ctx->ino_link_disk, free_fn);
    paged_free(&ctx->ino_link_calc, free_fn);
    paged_free(&ctx->gd_csum_bad, free_fn);
    free_fn(ctx->blk_buf);
    free_fn(ctx->blk_buf2);
    free_fn(ctx);
    return EXT4_FSCK_ERR_NOMEM;
  }

  int rc = pass1_scan_inodes(ctx);
  if (rc == 0) rc = pass2_validate_dirs(ctx);
  if (rc == 0) rc = pass3_check_links(ctx);
  if (rc == 0) rc = pass4_reconcile(ctx);

  int ret;
  if (rc < 0) {
    ret = rc;
  } else if (ctx->stats.issues_unfixed > 0) {
    ret = EXT4_FSCK_UNFIXED;
  } else if (ctx->stats.issues_fixed > 0 || ctx->stats.txns_replayed > 0 ||
             ctx->stats.used_backup_sb) {
    ret = EXT4_FSCK_FIXED;
  } else {
    ret = EXT4_FSCK_OK;
  }

  if (out) *out = ctx->stats;

  paged_free(&ctx->blk_seen, free_fn);
  paged_free(&ctx->blk_dup, free_fn);
  paged_free(&ctx->ino_seen, free_fn);
  paged_free(&ctx->ino_dir, free_fn);
  paged_free(&ctx->ino_ftype, free_fn);
  paged_free(&ctx->ino_orphan_list, free_fn);
  paged_free(&ctx->ino_reclaimed, free_fn);
  paged_free(&ctx->ino_link_disk, free_fn);
  paged_free(&ctx->ino_link_calc, free_fn);
  paged_free(&ctx->gd_csum_bad, free_fn);
  free_fn(ctx->blk_buf);
  free_fn(ctx->blk_buf2);
  free_fn(ctx);
  return ret;
}

/* ---- Lightweight ESP FAT16 Boot Check --------------------------------- */

int fat16_boot_fsck_bpb(const struct ext2_dev *dev,
                        void (*log_fn)(const char *)) {
  if (!dev || !dev->read || dev->nsectors < 4u) return -1;

  uint8_t sec0[512];
  if (dev->read(dev->ctx, 0u, sec0, 1u) != 0) {
    emit_log(log_fn, "[FSCK] /boot (fat16): failed to read BPB sector");
    return -1;
  }

  if (sec0[510] != 0x55u || sec0[511] != 0xAAu) {
    emit_log(log_fn, "[FSCK] /boot (fat16): missing 0x55AA boot signature");
    return -1;
  }
  if (!((sec0[0] == 0xEBu && sec0[2] == 0x90u) || sec0[0] == 0xE9u)) {
    emit_log(log_fn, "[FSCK] /boot (fat16): invalid BPB jump instruction");
    return -1;
  }

  uint16_t bps = rd16(sec0 + 11);
  uint8_t spc = sec0[13];
  uint16_t rsvd = rd16(sec0 + 14);
  uint8_t nfats = sec0[16];
  uint16_t root_ent = rd16(sec0 + 17);
  uint16_t spf = rd16(sec0 + 22);
  uint32_t ts16 = rd16(sec0 + 19);
  uint32_t ts32 = rd32(sec0 + 32);
  uint32_t total = ts16 ? ts16 : ts32;

  if (bps != 512u || spc == 0 || (spc & (spc - 1u)) != 0 || rsvd == 0 ||
      nfats == 0 || nfats > 4u || root_ent == 0 || spf == 0 || total == 0) {
    emit_log(log_fn, "[FSCK] /boot (fat16): invalid BPB geometry");
    return -1;
  }

  uint32_t root_secs = ((uint32_t)root_ent * 32u + 511u) / 512u;
  uint32_t min_secs = (uint32_t)rsvd + (uint32_t)nfats * (uint32_t)spf +
                      root_secs + (uint32_t)spc;
  if (total < min_secs || (uint64_t)total > dev->nsectors) {
    emit_log(log_fn, "[FSCK] /boot (fat16): volume sector count out of bounds");
    return -1;
  }

  int warnings = 0;
  uint32_t data_secs = total - ((uint32_t)rsvd + (uint32_t)nfats * spf + root_secs);
  uint32_t clusters = data_secs / (uint32_t)spc;
  if (clusters < 4085u || clusters >= 65525u) {
    emit_log(log_fn, "[FSCK] /boot (fat16): warning: cluster count outside FAT16 range");
    warnings++;
  }

  /* Verify FAT media byte & dual-FAT consistency */
  uint8_t fat1[512], fat2[512];
  for (uint32_t s = 0; s < spf; s++) {
    if (dev->read(dev->ctx, (uint64_t)rsvd + s, fat1, 1u) != 0) {
      emit_log(log_fn, "[FSCK] /boot (fat16): failed reading FAT1");
      return -1;
    }
    if (s == 0) {
      if (fat1[0] != sec0[21] || fat1[1] != 0xFFu) {
        emit_log(log_fn, "[FSCK] /boot (fat16): warning: FAT[0] media signature mismatch");
        warnings++;
      }
    }
    if (nfats >= 2u) {
      if (dev->read(dev->ctx, (uint64_t)rsvd + (uint64_t)spf + s, fat2, 1u) != 0) {
        emit_log(log_fn, "[FSCK] /boot (fat16): failed reading FAT2");
        return -1;
      }
      int diff = 0;
      for (int i = 0; i < 512; i++) {
        if (fat1[i] != fat2[i]) {
          diff = 1;
          break;
        }
      }
      if (diff) {
        struct log_buf lb;
        lb_init(&lb);
        lb_str(&lb, "[FSCK] /boot (fat16): warning: dual-FAT mismatch at FAT sector ");
        lb_u64(&lb, s);
        emit_log(log_fn, lb.data);
        warnings++;
        break;
      }
    }
  }

  if (warnings == 0) {
    emit_log(log_fn, "[FSCK] /boot (fat16): BPB and dual-FAT clean");
  }
  return warnings > 0 ? 1 : 0;
}
