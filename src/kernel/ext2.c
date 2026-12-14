/*
 * ext2.c - read/write ext2 (rev 0/1) and ext4 filesystem core.
 * Contract: src/include/ext2.h.
 *
 * Kernel constraints: freestanding, -mgeneral-regs-only (no FP/SIMD),
 * every on-disk integer assembled byte-wise (rd16/rd32/wr16/wr32), no packed
 * struct reads, no int<->pointer casts.  The same TU is linked into the
 * ARM64/x86_64 kernel, userland FSCKEXT4.BIN, and host golden tests.
 *
 * Layout of this file:
 *   1. byte helpers, checksums, canonical paths
 *   2. block cache (write-back across operations; ext2_flush commits via
 *      JBD2 when active or the 8-phase ordered commit on ext2)
 *   3. superblock / 64-bit group descriptors / bitmaps / allocation
 *   4. inodes (with EXTRA_ISIZE & CRC32C) and block map (extents + indirect)
 *   5. regular-file read / write / truncate
 *   6. directories (with ext4_dir_entry_tail CRC32C)
 *   7. namespace operations (create, mkdir, symlink, link, unlink, rmdir,
 *      rename) and path resolution
 *   8. mount, umount, flush, statfs, open references, describe
 */

#include "ext2.h"
#include "crc32c.h"
#include "jbd2.h"
#include "errno.h"

extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);

/* ======================================================================== */
/* 1. helpers & checksums                                                   */
/* ======================================================================== */

static inline uint32_t rd16(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}
static inline uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static inline void wr16(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}
static inline void wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static int e2_strlen(const char *s) {
  int n = 0;
  while (s[n]) n++;
  return n;
}

static uint32_t e2_now(struct ext2_fs *fs) { return fs->now ? fs->now() : 0; }

#define S_ISDIR_(m) (((m) & EXT2_S_IFMT) == EXT2_S_IFDIR)
#define S_ISREG_(m) (((m) & EXT2_S_IFMT) == EXT2_S_IFREG)
#define S_ISLNK_(m) (((m) & EXT2_S_IFMT) == EXT2_S_IFLNK)

static uint8_t mode_to_ft(uint32_t mode) {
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

/* Standard CRC16-IBM (0xA001 reflected) for legacy GDT_CSUM (uninit_bg). */
static uint16_t e2_crc16(uint16_t crc, const uint8_t *buf, size_t len) {
  for (size_t i = 0; i < len; i++) {
    crc ^= buf[i];
    for (int b = 0; b < 8; b++)
      crc = (crc & 1u) ? (uint16_t)((crc >> 1) ^ 0xA001u)
                       : (uint16_t)(crc >> 1);
  }
  return crc;
}

/* Canonicalise an absolute or relative-to-root path. */
static int e2_canon(const char *in, char *out, int cap) {
  uint16_t starts[EXT2_PATH_MAX / 2];
  int top = 0, pos = 1;
  if (cap < 2) return -ENAMETOOLONG;
  out[0] = '/';
  const char *p = in;
  for (;;) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *c = p;
    while (*p && *p != '/') p++;
    int n = (int)(p - c);
    if (n == 1 && c[0] == '.') continue;
    if (n == 2 && c[0] == '.' && c[1] == '.') {
      if (top > 0) pos = starts[--top];
      continue;
    }
    if (top >= (int)(sizeof starts / sizeof starts[0])) return -ENAMETOOLONG;
    int at = pos;
    if (pos > 1) {
      if (pos >= cap - 1) return -ENAMETOOLONG;
      out[pos++] = '/';
    }
    starts[top++] = (uint16_t)at;
    if (pos + n >= cap) return -ENAMETOOLONG;
    for (int i = 0; i < n; i++) out[pos++] = c[i];
  }
  out[pos] = '\0';
  return pos;
}

static int e2_under(const char *mnt, const char *path) {
  int i = 0;
  while (mnt[i]) {
    if (path[i] != mnt[i]) return 0;
    i++;
  }
  return path[i] == '\0' || path[i] == '/';
}

/* ======================================================================== */
/* 2. block cache                                                           */
/* ======================================================================== */

#define BG_READ 1   /* fill from the device */
#define BG_ZERO 2   /* fresh block: zero-filled, never read (marked dirty) */
#define BG_NOREAD 4 /* the caller overwrites the whole block: no read, no zero */

#define K_OTHER 0 /* existing metadata: directory, indirect, extent, xattr */
#define K_DATA 1  /* regular-file contents, slow-symlink text */
#define K_BBM 2   /* block bitmap (aux = group) */
#define K_IBM 3   /* inode bitmap (aux = group) */
#define K_ITAB 4  /* inode-table block (aux = its first inode number) */
#define K_GDT 5   /* group-descriptor block */

static int ext2_commit(struct ext2_fs *fs);
static int writeback_evictable(struct ext2_fs *fs);

static int valid_blk(const struct ext2_fs *fs, uint64_t b) {
  return b >= fs->first_data_block && b < fs->blocks_count && b != 0;
}

static int corrupt(struct ext2_fs *fs) {
  fs->corrupt = 1;
  return -EIO;
}

/* One device call for `n` consecutive blocks starting at `blk`. */
static int dev_run(struct ext2_fs *fs, uint64_t blk, void *const *bufs,
                   uint32_t n, int wr) {
  if (wr)
    fs->st_dev_writes += n;
  else
    fs->st_dev_reads += n;
  uint64_t sec = blk * fs->spb;
  if (fs->dev.rwv) {
    fs->st_cmds++;
    return fs->dev.rwv(fs->dev.ctx, sec, bufs, n, fs->spb, wr) == 0 ? 0 : -EIO;
  }
  for (uint32_t i = 0; i < n; i++) {
    fs->st_cmds++;
    int r = wr ? fs->dev.write(fs->dev.ctx, sec + (uint64_t)i * fs->spb,
                               bufs[i], fs->spb)
               : fs->dev.read(fs->dev.ctx, sec + (uint64_t)i * fs->spb,
                              bufs[i], fs->spb);
    if (r != 0) return -EIO;
  }
  return 0;
}

static int dev_rd(struct ext2_fs *fs, uint64_t blk, void *buf) {
  void *b[1] = {buf};
  return dev_run(fs, blk, b, 1, 0);
}

int ext2_dev_read_blk(struct ext2_fs *fs, uint64_t blk, void *buf) {
  if (!fs || !buf || !valid_blk(fs, blk)) return -EINVAL;
  return dev_rd(fs, blk, buf);
}

int ext2_dev_write_blk(struct ext2_fs *fs, uint64_t blk, const void *buf) {
  if (!fs || !buf || !valid_blk(fs, blk)) return -EINVAL;
  fs->st_dev_writes++;
  fs->st_cmds++;
  return fs->dev.write(fs->dev.ctx, blk * fs->spb, buf, fs->spb) == 0 ? 0
                                                                       : -EIO;
}

static uint32_t hidx(uint64_t blk) {
  uint32_t x = (uint32_t)(blk ^ (blk >> 32));
  return (x * 2654435761u) >> 20; /* 12 bits: EXT2_HASH_N == 4096 */
}

static struct ext2_cbuf *cache_find(struct ext2_fs *fs, uint64_t blk) {
  int32_t i = fs->hash[hidx(blk)];
  while (i >= 0) {
    struct ext2_cbuf *c = &fs->cache[i];
    if (c->valid && c->blk == blk) return c;
    i = c->hnext;
  }
  return 0;
}

static void hash_remove(struct ext2_fs *fs, int32_t slot) {
  struct ext2_cbuf *c = &fs->cache[slot];
  int32_t *pp = &fs->hash[hidx(c->blk)];
  while (*pp >= 0) {
    if (*pp == slot) {
      *pp = c->hnext;
      c->hnext = -1;
      return;
    }
    pp = &fs->cache[*pp].hnext;
  }
}

/* ---- pre-images (committed images of bitmap / inode-table blocks) ------ */

static uint8_t *pre_get(struct ext2_fs *fs) {
  if (fs->npre_free) return fs->prepool[--fs->npre_free];
  if (fs->npre_total >= fs->cache_cap) return 0;
  uint8_t *p = (uint8_t *)fs->alloc_buf(4096);
  if (p) fs->npre_total++;
  return p;
}

static void pre_put(struct ext2_fs *fs, struct ext2_cbuf *c) {
  if (!c->pre) return;
  if (fs->npre_free < EXT2_CACHE_MAX) fs->prepool[fs->npre_free++] = c->pre;
  c->pre = 0;
}

static void mark_dirty(struct ext2_fs *fs, struct ext2_cbuf *c) {
  if (!c->dirty) {
    c->dirty = 1;
    fs->ndirty++;
  }
}

static void mark_clean(struct ext2_fs *fs, struct ext2_cbuf *c) {
  if (c->dirty) {
    c->dirty = 0;
    if (fs->ndirty) fs->ndirty--;
  }
  pre_put(fs, c);
}

static void bmod(struct ext2_fs *fs, struct ext2_cbuf *c, int kind,
                 uint32_t aux) {
  c->kind = (uint8_t)kind;
  c->aux = aux;
  if ((kind == K_BBM || kind == K_IBM || kind == K_ITAB) && !c->dirty &&
      !c->pre) {
    uint8_t *p = pre_get(fs);
    if (p) {
      memcpy(p, c->data, fs->bs);
      c->pre = p;
    } else {
      fs->st_nopre++;
    }
  }
  mark_dirty(fs, c);
}

static struct ext2_cbuf *gd_cached(struct ext2_fs *fs, uint32_t g,
                                   uint32_t *off) {
  uint64_t byte = (uint64_t)g * fs->desc_size;
  *off = (uint32_t)(byte & (fs->bs - 1));
  return cache_find(fs, fs->gdt_block + (byte >> fs->log_bs));
}

static struct ext2_cbuf *bbm_cached(struct ext2_fs *fs, uint32_t g, int inode) {
  if (g >= fs->groups) return 0;
  uint32_t off;
  struct ext2_cbuf *gd = gd_cached(fs, g, &off);
  if (!gd) return 0;
  const uint8_t *p = gd->data + off;
  uint64_t b = rd32(p + (inode ? 4 : 0));
  if (fs->is_64bit) b |= (uint64_t)rd32(p + (inode ? 0x24 : 0x20)) << 32;
  return valid_blk(fs, b) ? cache_find(fs, b) : 0;
}

static int blk_is_new(struct ext2_fs *fs, uint64_t blk) {
  if (!fs->ordered || blk < fs->first_data_block) return 0;
  uint32_t g = (uint32_t)((blk - fs->first_data_block) / fs->bpg);
  uint32_t bit = (uint32_t)((blk - fs->first_data_block) % fs->bpg);
  struct ext2_cbuf *bm = bbm_cached(fs, g, 0);
  if (!bm || !bm->pre) return 0;
  return !(bm->pre[bit >> 3] & (1u << (bit & 7)));
}

static int early_ok(struct ext2_fs *fs, struct ext2_cbuf *c) {
  if (c->kind == K_DATA) return 1;
  if (c->kind == K_OTHER) return blk_is_new(fs, c->blk);
  return 0;
}

static int32_t clock_victim(struct ext2_fs *fs) {
  for (uint32_t n = 0; n < 2 * fs->ncache; n++) {
    uint32_t i = fs->clock;
    fs->clock = (fs->clock + 1) % fs->ncache;
    struct ext2_cbuf *v = &fs->cache[i];
    if (v->pin) continue;
    if (!v->valid) return (int32_t)i;
    if (v->dirty) continue;
    if (v->ref) {
      v->ref = 0;
      continue;
    }
    return (int32_t)i;
  }
  return -1;
}

static int32_t free_slot(struct ext2_fs *fs, int *err) {
  if (fs->ncache < fs->cache_cap) {
    uint8_t *d = (uint8_t *)fs->alloc_buf(4096);
    if (d) {
      int32_t slot = (int32_t)fs->ncache++;
      struct ext2_cbuf *c = &fs->cache[slot];
      c->data = d;
      c->valid = 0;
      c->dirty = 0;
      c->pin = 0;
      c->pre = 0;
      c->hnext = -1;
      return slot;
    }
  }
  int32_t slot = clock_victim(fs);
  if (slot < 0 && writeback_evictable(fs) > 0) slot = clock_victim(fs);
  if (slot < 0 && !fs->in_commit) {
    fs->st_midop++;
    if (ext2_commit(fs) != 0) {
      *err = -EIO;
      return -1;
    }
    slot = clock_victim(fs);
  }
  if (slot < 0) {
    *err = -ENOMEM;
    return -1;
  }
  struct ext2_cbuf *v = &fs->cache[slot];
  if (v->valid) {
    hash_remove(fs, slot);
    mark_clean(fs, v);
    v->valid = 0;
  }
  return slot;
}

static void slot_publish(struct ext2_fs *fs, int32_t slot, uint64_t blk) {
  struct ext2_cbuf *c = &fs->cache[slot];
  c->blk = blk;
  c->valid = 1;
  c->dirty = 0;
  c->kind = K_OTHER;
  c->aux = 0;
  c->ref = 1;
  c->pin = 1;
  c->pre = 0;
  uint32_t h = hidx(blk);
  c->hnext = fs->hash[h];
  fs->hash[h] = slot;
}

static struct ext2_cbuf *bget(struct ext2_fs *fs, uint64_t blk, int how,
                              int *err) {
  if (!valid_blk(fs, blk)) {
    *err = corrupt(fs);
    return 0;
  }
  struct ext2_cbuf *c = cache_find(fs, blk);
  if (c) {
    fs->st_hits++;
    c->pin++;
    c->ref = 1;
    if (how & BG_ZERO) {
      memset(c->data, 0, fs->bs);
      mark_dirty(fs, c);
    }
    return c;
  }
  int32_t slot = free_slot(fs, err);
  if (slot < 0) return 0;
  c = &fs->cache[slot];
  if (how & BG_ZERO) {
    memset(c->data, 0, fs->bs);
  } else if (!(how & BG_NOREAD) && dev_rd(fs, blk, c->data) != 0) {
    *err = -EIO;
    return 0;
  }
  slot_publish(fs, slot, blk);
  if (how & BG_ZERO) mark_dirty(fs, c);
  return c;
}

static void brelse(struct ext2_cbuf *c) {
  if (c && c->pin) c->pin--;
}

static void binval(struct ext2_fs *fs, uint64_t blk) {
  struct ext2_cbuf *c = cache_find(fs, blk);
  if (!c) return;
  int32_t slot = (int32_t)(c - fs->cache);
  mark_clean(fs, c);
  if (c->pin) return;
  hash_remove(fs, slot);
  c->valid = 0;
}

int ext2_inval_block(struct ext2_fs *fs, uint64_t blk) {
  if (!fs) return -EINVAL;
  binval(fs, blk);
  return 0;
}

void ext2_inval_cache(struct ext2_fs *fs) {
  if (!fs) return;
  for (uint32_t i = 0; i < EXT2_HASH_N; i++) fs->hash[i] = -1;
  for (uint32_t i = 0; i < fs->ncache; i++) {
    struct ext2_cbuf *c = &fs->cache[i];
    pre_put(fs, c);
    c->valid = 0;
    c->dirty = 0;
    c->pin = 0;
    c->hnext = -1;
    c->kind = K_OTHER;
    c->ref = 0;
  }
  fs->ndirty = 0;
  fs->ordered = 0;
}

/* ---- sorted runs -------------------------------------------------------- */

static void sort_slots(struct ext2_fs *fs, uint32_t *v, uint32_t n) {
  if (n < 2) return;
  for (uint32_t s = n / 2; s-- > 0;) {
    uint32_t r = s;
    for (;;) {
      uint32_t ch = 2 * r + 1;
      if (ch >= n) break;
      if (ch + 1 < n && fs->cache[v[ch + 1]].blk > fs->cache[v[ch]].blk) ch++;
      if (fs->cache[v[r]].blk >= fs->cache[v[ch]].blk) break;
      uint32_t t = v[r];
      v[r] = v[ch];
      v[ch] = t;
      r = ch;
    }
  }
  for (uint32_t end = n - 1; end > 0; end--) {
    uint32_t t = v[0];
    v[0] = v[end];
    v[end] = t;
    uint32_t r = 0;
    for (;;) {
      uint32_t ch = 2 * r + 1;
      if (ch >= end) break;
      if (ch + 1 < end && fs->cache[v[ch + 1]].blk > fs->cache[v[ch]].blk) ch++;
      if (fs->cache[v[r]].blk >= fs->cache[v[ch]].blk) break;
      t = v[r];
      v[r] = v[ch];
      v[ch] = t;
      r = ch;
    }
  }
}

static int write_runs(struct ext2_fs *fs, const uint32_t *v, uint32_t n,
                      int pre) {
  void *bufs[EXT2_RUN_MAX];
  uint32_t i = 0;
  while (i < n) {
    struct ext2_cbuf *c0 = &fs->cache[v[i]];
    uint32_t k = 0;
    while (i + k < n && k < EXT2_RUN_MAX) {
      struct ext2_cbuf *c = &fs->cache[v[i + k]];
      if (c->blk != c0->blk + k) break;
      bufs[k] = (pre && c->pre) ? c->pre : c->data;
      k++;
    }
    if (dev_run(fs, c0->blk, bufs, k, 1) != 0) return -EIO;
    i += k;
  }
  return 0;
}

static int writeback_evictable(struct ext2_fs *fs) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < fs->ncache; i++) {
    struct ext2_cbuf *c = &fs->cache[i];
    if (c->valid && c->dirty && !c->pin && early_ok(fs, c)) fs->ordv2[n++] = i;
  }
  if (n == 0) return 0;
  fs->st_evict_wb++;
  sort_slots(fs, fs->ordv2, n);
  if (write_runs(fs, fs->ordv2, n, 0) != 0) return 0;
  for (uint32_t k = 0; k < n; k++) mark_clean(fs, &fs->cache[fs->ordv2[k]]);
  return (int)n;
}

/* ======================================================================== */
/* 3. superblock, 64-bit group descriptors, bitmaps, allocation             */
/* ======================================================================== */

void ext2_sb_update_csum(struct ext2_fs *fs) {
  if (!fs || !fs->has_csum) return;
  uint32_t c = ext4_crc32c(~0u, fs->sb_raw, 0x3FCu);
  wr32(fs->sb_raw + 0x3FCu, c);
}

int ext2_write_sb(struct ext2_fs *fs) {
  if (!fs || !fs->dev.write) return -EINVAL;
  ext2_sb_update_csum(fs);
  fs->st_dev_writes++;
  fs->st_cmds++;
  return fs->dev.write(fs->dev.ctx, 2, fs->sb_raw, 2) == 0 ? 0 : -EIO;
}

struct gdv {
  uint64_t bbitmap, ibitmap, itable;
  uint32_t free_b, free_i, dirs, itable_unused;
  uint16_t flags;
};

static int gd_locate(struct ext2_fs *fs, uint32_t g, uint64_t *blk,
                     uint32_t *off) {
  if (g >= fs->groups) return corrupt(fs);
  uint64_t byte = (uint64_t)g * fs->desc_size;
  *blk = fs->gdt_block + (byte >> fs->log_bs);
  *off = (uint32_t)(byte & (fs->bs - 1));
  return 0;
}

static uint16_t gd_csum_calc(const struct ext2_fs *fs, uint32_t g,
                             const uint8_t *p) {
  uint8_t g_le[4];
  wr32(g_le, g);
  if (fs->has_csum) {
    static const uint8_t zero2[2] = {0, 0};
    uint32_t crc = ext4_crc32c(fs->csum_seed, g_le, 4);
    crc = ext4_crc32c(crc, p, 0x1Eu);
    crc = ext4_crc32c(crc, zero2, 2);
    if (fs->desc_size > 0x20u)
      crc = ext4_crc32c(crc, p + 0x20u, fs->desc_size - 0x20u);
    return (uint16_t)(crc & 0xFFFFu);
  }
  if (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_GDT_CSUM) {
    uint16_t crc = e2_crc16(0xFFFFu, fs->sb_raw + 0x68u, 16);
    crc = e2_crc16(crc, g_le, 4);
    crc = e2_crc16(crc, p, 0x1Eu);
    if (fs->desc_size > 0x20u)
      crc = e2_crc16(crc, p + 0x20u, fs->desc_size - 0x20u);
    return crc;
  }
  return 0;
}

static void gd_write_csum(const struct ext2_fs *fs, uint32_t g, uint8_t *p) {
  if (fs->has_csum || (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_GDT_CSUM))
    wr16(p + 0x1Eu, gd_csum_calc(fs, g, p));
}

static int gd_read(struct ext2_fs *fs, uint32_t g, struct gdv *v) {
  uint64_t blk;
  uint32_t off;
  int err = gd_locate(fs, g, &blk, &off);
  if (err) return err;
  struct ext2_cbuf *c = bget(fs, blk, BG_READ, &err);
  if (!c) return err;
  const uint8_t *p = c->data + off;
  v->bbitmap = rd32(p + 0);
  v->ibitmap = rd32(p + 4);
  v->itable = rd32(p + 8);
  v->free_b = rd16(p + 12);
  v->free_i = rd16(p + 14);
  v->dirs = rd16(p + 16);
  v->flags = (uint16_t)rd16(p + 18);
  v->itable_unused = rd16(p + 0x1Cu);
  if (fs->is_64bit) {
    v->bbitmap |= (uint64_t)rd32(p + 0x20u) << 32;
    v->ibitmap |= (uint64_t)rd32(p + 0x24u) << 32;
    v->itable |= (uint64_t)rd32(p + 0x28u) << 32;
    v->free_b |= rd16(p + 0x2Cu) << 16;
    v->free_i |= rd16(p + 0x2Eu) << 16;
    v->dirs |= rd16(p + 0x30u) << 16;
    v->itable_unused |= rd16(p + 0x32u) << 16;
  }
  brelse(c);
  if (!valid_blk(fs, v->bbitmap) || !valid_blk(fs, v->ibitmap) ||
      !valid_blk(fs, v->itable) ||
      v->itable + fs->itb_per_group > fs->blocks_count)
    return corrupt(fs);
  return 0;
}

static int gd_adjust(struct ext2_fs *fs, uint32_t g, int dfb, int dfi,
                     int ddirs) {
  uint64_t blk;
  uint32_t off;
  int err = gd_locate(fs, g, &blk, &off);
  if (err) return err;
  struct ext2_cbuf *c = bget(fs, blk, BG_READ, &err);
  if (!c) return err;
  uint8_t *p = c->data + off;
  bmod(fs, c, K_GDT, 0);

  uint32_t fb = rd16(p + 12) | (fs->is_64bit ? (rd16(p + 0x2Cu) << 16) : 0u);
  uint32_t fi = rd16(p + 14) | (fs->is_64bit ? (rd16(p + 0x2Eu) << 16) : 0u);
  uint32_t dr = rd16(p + 16) | (fs->is_64bit ? (rd16(p + 0x30u) << 16) : 0u);

  fb = (uint32_t)((int64_t)fb + dfb);
  fi = (uint32_t)((int64_t)fi + dfi);
  dr = (uint32_t)((int64_t)dr + ddirs);

  wr16(p + 12, fb & 0xFFFFu);
  wr16(p + 14, fi & 0xFFFFu);
  wr16(p + 16, dr & 0xFFFFu);
  if (fs->is_64bit) {
    wr16(p + 0x2Cu, fb >> 16);
    wr16(p + 0x2Eu, fi >> 16);
    wr16(p + 0x30u, dr >> 16);
  }
  gd_write_csum(fs, g, p);
  brelse(c);
  return 0;
}

static int gd_set_flags_unused(struct ext2_fs *fs, uint32_t g, uint16_t flags,
                               int update_unused, uint32_t unused) {
  uint64_t blk;
  uint32_t off;
  int err = gd_locate(fs, g, &blk, &off);
  if (err) return err;
  struct ext2_cbuf *c = bget(fs, blk, BG_READ, &err);
  if (!c) return err;
  uint8_t *p = c->data + off;
  bmod(fs, c, K_GDT, 0);
  wr16(p + 18, flags);
  if (update_unused) {
    wr16(p + 0x1Cu, unused & 0xFFFFu);
    if (fs->is_64bit) wr16(p + 0x32u, unused >> 16);
  }
  gd_write_csum(fs, g, p);
  brelse(c);
  return 0;
}

static int gd_update_bm_csum(struct ext2_fs *fs, uint32_t g, int is_inode,
                             const uint8_t *bm_data) {
  if (!fs->has_csum || g >= fs->groups) return 0;
  uint32_t nbytes = (is_inode ? fs->ipg : fs->bpg) >> 3;
  uint32_t csum = ext4_crc32c(fs->csum_seed, bm_data, nbytes);
  uint64_t blk;
  uint32_t off;
  int err = gd_locate(fs, g, &blk, &off);
  if (err) return err;
  struct ext2_cbuf *c = bget(fs, blk, BG_READ, &err);
  if (!c) return err;
  uint8_t *p = c->data + off;
  bmod(fs, c, K_GDT, 0);
  if (is_inode) {
    wr16(p + 0x1Au, csum & 0xFFFFu);
    if (fs->is_64bit) wr16(p + 0x3Au, csum >> 16);
  } else {
    wr16(p + 0x18u, csum & 0xFFFFu);
    if (fs->is_64bit) wr16(p + 0x38u, csum >> 16);
  }
  gd_write_csum(fs, g, p);
  brelse(c);
  return 0;
}

static uint64_t group_first_block(const struct ext2_fs *fs, uint32_t g) {
  return (uint64_t)fs->first_data_block + (uint64_t)g * fs->bpg;
}

static uint32_t group_nblocks(const struct ext2_fs *fs, uint32_t g) {
  uint64_t start = group_first_block(fs, g);
  uint64_t left = fs->blocks_count - start;
  return left < fs->bpg ? (uint32_t)left : fs->bpg;
}

static int is_power_of(uint32_t x, uint32_t base) {
  if (x < base) return x == 1;
  while (x % base == 0) x /= base;
  return x == 1;
}

static int bg_has_super(const struct ext2_fs *fs, uint32_t g) {
  if (g == 0) return 1;
  if (fs->feat_compat & EXT4_FEATURE_COMPAT_SPARSE_SUPER2) {
    return g == rd32(fs->sb_raw + 0x268u) || g == rd32(fs->sb_raw + 0x26Cu);
  }
  if (fs->feat_ro & EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER) {
    return g == 1 || is_power_of(g, 3) || is_power_of(g, 5) ||
           is_power_of(g, 7);
  }
  return 1;
}

static void bm_set_bit(uint8_t *bm, uint32_t bit) {
  bm[bit >> 3] |= (uint8_t)(1u << (bit & 7));
}

/* Initialize an uninitialized block bitmap (EXT4_BG_BLOCK_UNINIT) in memory
 * and clear the flag on the group descriptor. */
static int ensure_bbm_init(struct ext2_fs *fs, uint32_t g, struct ext2_cbuf *c,
                           struct gdv *v) {
  if (!(v->flags & EXT4_BG_BLOCK_UNINIT)) return 0;
  uint32_t nbits = group_nblocks(fs, g);
  uint64_t gstart = group_first_block(fs, g);
  uint64_t gend = gstart + nbits;
  bmod(fs, c, K_BBM, g);
  memset(c->data, 0, fs->bs);

  if (bg_has_super(fs, g)) {
    uint64_t gdt_blks =
        ((uint64_t)fs->groups * fs->desc_size + fs->bs - 1u) >> fs->log_bs;
    uint32_t rsvd = (fs->feat_compat & EXT2_FEATURE_COMPAT_RESIZE_INODE)
                        ? rd16(fs->sb_raw + 0xCEu)
                        : 0u;
    uint64_t sb_meta = 1u + gdt_blks + rsvd;
    for (uint64_t i = 0; i < sb_meta && i < nbits; i++)
      bm_set_bit(c->data, (uint32_t)i);
  }

  for (uint32_t h = 0; h < fs->groups; h++) {
    struct gdv hv;
    if (h == g) {
      hv = *v;
    } else {
      int err = gd_read(fs, h, &hv);
      if (err) return err;
    }
    if (hv.bbitmap >= gstart && hv.bbitmap < gend)
      bm_set_bit(c->data, (uint32_t)(hv.bbitmap - gstart));
    if (hv.ibitmap >= gstart && hv.ibitmap < gend)
      bm_set_bit(c->data, (uint32_t)(hv.ibitmap - gstart));
    for (uint32_t t = 0; t < fs->itb_per_group; t++) {
      uint64_t tb = hv.itable + t;
      if (tb >= gstart && tb < gend) bm_set_bit(c->data, (uint32_t)(tb - gstart));
    }
  }

  for (uint32_t b = nbits; b < 8u * fs->bs; b++) bm_set_bit(c->data, b);

  v->flags &= ~(uint16_t)EXT4_BG_BLOCK_UNINIT;
  return gd_set_flags_unused(fs, g, v->flags, 0, 0);
}

static int ensure_ibm_init(struct ext2_fs *fs, uint32_t g, struct ext2_cbuf *c,
                           struct gdv *v, int *was_uninit) {
  *was_uninit = 0;
  if (!(v->flags & EXT4_BG_INODE_UNINIT)) return 0;
  *was_uninit = 1;
  bmod(fs, c, K_IBM, g);
  memset(c->data, 0, fs->bs);
  if (g == 0) {
    for (uint32_t b = 0; b + 1 < fs->first_ino && b < fs->ipg; b++)
      bm_set_bit(c->data, b);
  }
  for (uint32_t b = fs->ipg; b < 8u * fs->bs; b++) bm_set_bit(c->data, b);

  v->flags &= ~(uint16_t)EXT4_BG_INODE_UNINIT;
  if (v->itable_unused > fs->ipg) v->itable_unused = fs->ipg;
  return gd_set_flags_unused(fs, g, v->flags, 0, 0);
}

static int64_t find_zero(const uint8_t *bm, const uint8_t *pre, uint32_t nbits,
                         uint32_t start) {
  for (uint32_t i = start; i < nbits;) {
    uint8_t m = bm[i >> 3] | (pre ? pre[i >> 3] : 0);
    if ((i & 7) == 0 && m == 0xFF) {
      i += 8;
      continue;
    }
    if (!(m & (1u << (i & 7)))) return i;
    i++;
  }
  return -1;
}

static int pending_frees(struct ext2_fs *fs, int inode) {
  for (uint32_t i = 0; i < fs->ncache; i++) {
    struct ext2_cbuf *c = &fs->cache[i];
    if (c->valid && c->pre && c->kind == (inode ? K_IBM : K_BBM)) return 1;
  }
  return 0;
}

static int balloc1(struct ext2_fs *fs, uint64_t goal, uint64_t *out) {
  if (fs->free_blocks == 0) return -ENOSPC;
  uint32_t g0 = 0, bit0 = 0;
  if (goal >= fs->first_data_block && goal < fs->blocks_count) {
    g0 = (uint32_t)((goal - fs->first_data_block) / fs->bpg);
    bit0 = (uint32_t)((goal - fs->first_data_block) % fs->bpg);
  }
  for (uint32_t i = 0; i <= fs->groups; i++) {
    uint32_t g = (g0 + i) % fs->groups;
    struct gdv v;
    int err = gd_read(fs, g, &v);
    if (err) return err;
    if (v.free_b == 0) continue;
    uint32_t nbits = group_nblocks(fs, g);
    struct ext2_cbuf *c = bget(fs, v.bbitmap, BG_READ, &err);
    if (!c) return err;
    err = ensure_bbm_init(fs, g, c, &v);
    if (err) {
      brelse(c);
      return err;
    }
    uint32_t start = (i == 0) ? bit0 : 0;
    int64_t bit = find_zero(c->data, c->pre, nbits, start);
    if (bit < 0 && start) bit = find_zero(c->data, c->pre, nbits, 0);
    if (bit < 0) {
      brelse(c);
      continue;
    }
    uint64_t blk = group_first_block(fs, g) + (uint64_t)bit;
    if (!valid_blk(fs, blk) || blk == v.bbitmap || blk == v.ibitmap ||
        (blk >= v.itable && blk < v.itable + fs->itb_per_group)) {
      brelse(c);
      return corrupt(fs);
    }
    bmod(fs, c, K_BBM, g);
    c->data[bit >> 3] |= (uint8_t)(1u << (bit & 7));
    brelse(c);
    err = gd_adjust(fs, g, -1, 0, 0);
    if (err) return err;
    fs->free_blocks--;
    fs->sb_dirty = 1;
    fs->alloc_hint = blk + 1;
    *out = blk;
    return 0;
  }
  return -ENOSPC;
}

static int balloc(struct ext2_fs *fs, uint64_t goal, uint64_t *out) {
  int rc = balloc1(fs, goal, out);
  if (rc == -ENOSPC && !fs->in_commit && pending_frees(fs, 0)) {
    fs->st_midop++;
    if (ext2_commit(fs) != 0) return -EIO;
    rc = balloc1(fs, goal, out);
  }
  return rc;
}

static int bfree(struct ext2_fs *fs, uint64_t blk) {
  if (!valid_blk(fs, blk)) return corrupt(fs);
  uint32_t g = (uint32_t)((blk - fs->first_data_block) / fs->bpg);
  uint32_t bit = (uint32_t)((blk - fs->first_data_block) % fs->bpg);
  struct gdv v;
  int err = gd_read(fs, g, &v);
  if (err) return err;
  struct ext2_cbuf *c = bget(fs, v.bbitmap, BG_READ, &err);
  if (!c) return err;
  err = ensure_bbm_init(fs, g, c, &v);
  if (err) {
    brelse(c);
    return err;
  }
  if (!(c->data[bit >> 3] & (1u << (bit & 7)))) {
    brelse(c);
    return corrupt(fs);
  }
  bmod(fs, c, K_BBM, g);
  c->data[bit >> 3] &= (uint8_t)~(1u << (bit & 7));
  brelse(c);
  binval(fs, blk);
  err = gd_adjust(fs, g, 1, 0, 0);
  if (err) return err;
  fs->free_blocks++;
  fs->sb_dirty = 1;
  return 0;
}

static int ialloc1(struct ext2_fs *fs, uint32_t pgroup, int is_dir,
                   uint32_t *out) {
  if (fs->free_inodes == 0) return -ENOSPC;
  uint32_t start = pgroup < fs->groups ? pgroup : 0;
  if (is_dir) {
    uint32_t best = 0xFFFFFFFFu, best_free = 0;
    for (uint32_t g = 0; g < fs->groups; g++) {
      struct gdv v;
      int err = gd_read(fs, g, &v);
      if (err) return err;
      if (v.free_i == 0) continue;
      if (best == 0xFFFFFFFFu || v.free_b > best_free) {
        best = g;
        best_free = v.free_b;
      }
    }
    if (best != 0xFFFFFFFFu) start = best;
  }
  for (uint32_t i = 0; i < fs->groups; i++) {
    uint32_t g = (start + i) % fs->groups;
    struct gdv v;
    int err = gd_read(fs, g, &v);
    if (err) return err;
    if (v.free_i == 0) continue;
    uint32_t base = g * fs->ipg;
    uint32_t minbit = fs->first_ino - 1 > base ? fs->first_ino - 1 - base : 0;
    if (minbit >= fs->ipg) continue;
    struct ext2_cbuf *c = bget(fs, v.ibitmap, BG_READ, &err);
    if (!c) return err;
    int was_uninit = 0;
    err = ensure_ibm_init(fs, g, c, &v, &was_uninit);
    if (err) {
      brelse(c);
      return err;
    }
    int64_t bit = find_zero(c->data, c->pre, fs->ipg, minbit);
    if (bit < 0) {
      brelse(c);
      continue;
    }
    bmod(fs, c, K_IBM, g);
    c->data[bit >> 3] |= (uint8_t)(1u << (bit & 7));
    brelse(c);

    uint32_t old_limit =
        (v.itable_unused <= fs->ipg) ? (fs->ipg - v.itable_unused) : fs->ipg;
    if (was_uninit || (uint32_t)bit >= old_limit) {
      if (was_uninit || !(v.flags & EXT4_BG_INODE_ZEROED)) {
        uint32_t per_blk = fs->bs / fs->inode_size;
        uint32_t start_tb = (old_limit + per_blk - 1u) / per_blk;
        uint32_t end_tb = (uint32_t)bit / per_blk;
        for (uint32_t tb = start_tb;
             tb <= end_tb && tb < fs->itb_per_group; tb++) {
          struct ext2_cbuf *ic = bget(fs, v.itable + tb, BG_ZERO, &err);
          if (!ic) return err;
          bmod(fs, ic, K_ITAB, g * fs->ipg + tb * per_blk + 1u);
          brelse(ic);
        }
      }
      if ((uint32_t)bit >= old_limit) {
        uint32_t new_unused = fs->ipg - ((uint32_t)bit + 1u);
        err = gd_set_flags_unused(fs, g, v.flags, 1, new_unused);
        if (err) return err;
      }
    }

    err = gd_adjust(fs, g, 0, -1, is_dir ? 1 : 0);
    if (err) return err;
    fs->free_inodes--;
    fs->sb_dirty = 1;
    *out = base + (uint32_t)bit + 1;
    return 0;
  }
  return -ENOSPC;
}

static int ialloc(struct ext2_fs *fs, uint32_t pgroup, int is_dir,
                  uint32_t *out) {
  int rc = ialloc1(fs, pgroup, is_dir, out);
  if (rc == -ENOSPC && !fs->in_commit && pending_frees(fs, 1)) {
    fs->st_midop++;
    if (ext2_commit(fs) != 0) return -EIO;
    rc = ialloc1(fs, pgroup, is_dir, out);
  }
  return rc;
}

static int ifree_bitmap(struct ext2_fs *fs, uint32_t ino, int is_dir) {
  if (ino < 1 || ino > fs->inodes_count) return corrupt(fs);
  uint32_t g = (ino - 1) / fs->ipg, bit = (ino - 1) % fs->ipg;
  struct gdv v;
  int err = gd_read(fs, g, &v);
  if (err) return err;
  struct ext2_cbuf *c = bget(fs, v.ibitmap, BG_READ, &err);
  if (!c) return err;
  int was_uninit = 0;
  err = ensure_ibm_init(fs, g, c, &v, &was_uninit);
  if (err) {
    brelse(c);
    return err;
  }
  if (!(c->data[bit >> 3] & (1u << (bit & 7)))) {
    brelse(c);
    return corrupt(fs);
  }
  bmod(fs, c, K_IBM, g);
  c->data[bit >> 3] &= (uint8_t)~(1u << (bit & 7));
  brelse(c);
  err = gd_adjust(fs, g, 0, 1, is_dir ? -1 : 0);
  if (err) return err;
  fs->free_inodes++;
  fs->sb_dirty = 1;
  return 0;
}

/* ======================================================================== */
/* 4. inodes (with EXTRA_ISIZE & CRC32C) and block map (extents + indirect) */
/* ======================================================================== */

struct e2i {
  uint32_t mode, links, uid, gid;
  uint64_t size;
  uint32_t atime, ctime, mtime, dtime;
  uint64_t blocks; /* 512-byte units */
  uint32_t flags;
  uint32_t block[15];
  uint64_t file_acl;
  uint32_t generation;
  uint16_t extra_isize;
  uint32_t crtime;
};

static int iloc(struct ext2_fs *fs, uint32_t ino, uint64_t *blk,
                uint32_t *off) {
  if (ino < 1 || ino > fs->inodes_count) return corrupt(fs);
  uint32_t g = (ino - 1) / fs->ipg, idx = (ino - 1) % fs->ipg;
  struct gdv v;
  int err = gd_read(fs, g, &v);
  if (err) return err;
  uint64_t byte = (uint64_t)idx * fs->inode_size;
  *blk = v.itable + (byte >> fs->log_bs);
  *off = (uint32_t)(byte & (fs->bs - 1));
  return 0;
}

static uint32_t inode_csum_calc(const struct ext2_fs *fs, uint32_t ino,
                                const uint8_t *raw) {
  static const uint8_t zero2[2] = {0, 0};
  uint8_t ino_le[4];
  wr32(ino_le, ino);
  uint32_t crc = ext4_crc32c(fs->csum_seed, ino_le, 4);
  crc = ext4_crc32c(crc, raw + 0x64u, 4); /* i_generation */
  crc = ext4_crc32c(crc, raw, 0x7Cu);
  crc = ext4_crc32c(crc, zero2, 2); /* i_checksum_lo */
  crc = ext4_crc32c(crc, raw + 0x7Eu, 2);
  if (fs->inode_size > 128u) {
    uint16_t eis = (uint16_t)rd16(raw + 0x80u);
    if (eis >= 4u) {
      crc = ext4_crc32c(crc, raw + 0x80u, 2);
      crc = ext4_crc32c(crc, zero2, 2); /* i_checksum_hi */
      if (fs->inode_size > 0x84u)
        crc = ext4_crc32c(crc, raw + 0x84u, fs->inode_size - 0x84u);
    } else {
      crc = ext4_crc32c(crc, raw + 0x80u, fs->inode_size - 0x80u);
    }
  }
  return crc;
}

static void inode_csum_set(const struct ext2_fs *fs, uint32_t ino,
                           uint8_t *raw) {
  if (!fs->has_csum) return;
  uint32_t c = inode_csum_calc(fs, ino, raw);
  wr16(raw + 0x7Cu, c & 0xFFFFu);
  if (fs->inode_size > 128u && rd16(raw + 0x80u) >= 4u)
    wr16(raw + 0x82u, c >> 16);
}

static int iread(struct ext2_fs *fs, uint32_t ino, struct e2i *in) {
  uint64_t blk;
  uint32_t off;
  int err = iloc(fs, ino, &blk, &off);
  if (err) return err;
  struct ext2_cbuf *c = bget(fs, blk, BG_READ, &err);
  if (!c) return err;
  const uint8_t *p = c->data + off;
  in->mode = rd16(p + 0);
  in->uid = rd16(p + 2) | (rd16(p + 120) << 16);
  in->size = rd32(p + 4);
  in->atime = rd32(p + 8);
  in->ctime = rd32(p + 12);
  in->mtime = rd32(p + 16);
  in->dtime = rd32(p + 20);
  in->gid = rd16(p + 24) | (rd16(p + 122) << 16);
  in->links = rd16(p + 26);
  in->flags = rd32(p + 32);
  in->blocks = rd32(p + 28);
  if (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_HUGE_FILE) {
    in->blocks |= (uint64_t)rd16(p + 0x74u) << 32;
    if (in->flags & EXT4_HUGE_FILE_FL) in->blocks *= fs->spb;
  }
  for (int i = 0; i < 15; i++) in->block[i] = rd32(p + 40 + 4 * i);
  in->generation = rd32(p + 0x64u);
  in->file_acl = rd32(p + 104);
  if (fs->is_64bit || fs->is_ext4)
    in->file_acl |= (uint64_t)rd16(p + 0x76u) << 32;
  if (S_ISREG_(in->mode) && fs->rev >= 1)
    in->size |= (uint64_t)rd32(p + 108) << 32;
  if (fs->inode_size > 128u) {
    in->extra_isize = (uint16_t)rd16(p + 0x80u);
    in->crtime = (in->extra_isize >= 20u && fs->inode_size >= 148u)
                     ? rd32(p + 0x90u)
                     : 0u;
  } else {
    in->extra_isize = 0;
    in->crtime = 0;
  }
  brelse(c);
  return 0;
}

static int iwrite(struct ext2_fs *fs, uint32_t ino, const struct e2i *in) {
  uint64_t blk;
  uint32_t off;
  int err = iloc(fs, ino, &blk, &off);
  if (err) return err;
  struct ext2_cbuf *c = bget(fs, blk, BG_READ, &err);
  if (!c) return err;
  uint8_t *p = c->data + off;
  bmod(fs, c, K_ITAB, ino - off / fs->inode_size);
  wr16(p + 0, in->mode);
  wr16(p + 2, in->uid & 0xFFFFu);
  wr16(p + 120, in->uid >> 16);
  wr32(p + 4, (uint32_t)in->size);
  wr32(p + 8, in->atime);
  wr32(p + 12, in->ctime);
  wr32(p + 16, in->mtime);
  wr32(p + 20, in->dtime);
  wr16(p + 24, in->gid & 0xFFFFu);
  wr16(p + 122, in->gid >> 16);
  wr16(p + 26, in->links);
  uint64_t blk_units = in->blocks;
  uint32_t wflags = in->flags;
  if (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_HUGE_FILE) {
    if (blk_units > 0xFFFFFFFFFFFFull) {
      wflags |= EXT4_HUGE_FILE_FL;
      blk_units = (blk_units + fs->spb - 1u) / fs->spb;
    } else if (wflags & EXT4_HUGE_FILE_FL) {
      blk_units /= fs->spb;
    }
    wr16(p + 0x74u, (uint32_t)(blk_units >> 32));
  }
  wr32(p + 28, (uint32_t)blk_units);
  wr32(p + 32, wflags);
  for (int i = 0; i < 15; i++) wr32(p + 40 + 4 * i, in->block[i]);
  wr32(p + 0x64u, in->generation);
  wr32(p + 104, (uint32_t)in->file_acl);
  if (fs->is_64bit || fs->is_ext4)
    wr16(p + 0x76u, (uint32_t)(in->file_acl >> 32));
  if (S_ISREG_(in->mode)) wr32(p + 108, (uint32_t)(in->size >> 32));
  if (fs->inode_size > 128u) {
    wr16(p + 0x80u, in->extra_isize);
    if (in->extra_isize >= 20u && fs->inode_size >= 148u && in->crtime)
      wr32(p + 0x90u, in->crtime);
  }
  inode_csum_set(fs, ino, p);
  brelse(c);
  return 0;
}

static int izero(struct ext2_fs *fs, uint32_t ino) {
  uint64_t blk;
  uint32_t off;
  int err = iloc(fs, ino, &blk, &off);
  if (err) return err;
  struct ext2_cbuf *c = bget(fs, blk, BG_READ, &err);
  if (!c) return err;
  bmod(fs, c, K_ITAB, ino - off / fs->inode_size);
  memset(c->data + off, 0, fs->inode_size);
  brelse(c);
  return 0;
}

static uint32_t ino_group(const struct ext2_fs *fs, uint32_t ino) {
  return (ino - 1) / fs->ipg;
}

static uint64_t max_file_size(const struct ext2_fs *fs, const struct e2i *in) {
  if (in->flags & EXT4_EXTENTS_FL) {
    uint64_t tree = 0xFFFFFFFFull << fs->log_bs;
    if (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_HUGE_FILE) return tree;
    uint64_t iblk = (0xFFFFFFFFull * 512ull) - ((uint64_t)fs->bs * 4096u);
    return tree < iblk ? tree : iblk;
  }
  uint64_t p = fs->ppb;
  uint64_t nblk = 12 + p + p * p + p * p * p;
  uint64_t tree = nblk << fs->log_bs;
  uint64_t iblk = (0xFFFFFFFFull * 512ull) - ((uint64_t)fs->bs * 4096u);
  if (fs->rev == 0) return 0x7FFFFFFFull;
  return tree < iblk ? tree : iblk;
}

/* ---- ext4 extent tree (read-write) ------------------------------------- */

static uint16_t ext_block_max(const struct ext2_fs *fs) {
  return (uint16_t)((fs->bs - 12u - (fs->has_csum ? 4u : 0u)) / 12u);
}

static void ext_init_root(struct e2i *in) {
  uint8_t root_raw[60];
  memset(root_raw, 0, sizeof root_raw);
  wr16(root_raw + 0, EXT4_EXT_MAGIC);
  wr16(root_raw + 2, 0);
  wr16(root_raw + 4, 4);
  wr16(root_raw + 6, 0);
  wr32(root_raw + 8, 0);
  for (int i = 0; i < 15; i++) in->block[i] = rd32(root_raw + 4 * i);
}

static void ext_tail_csum_set(const struct ext2_fs *fs, uint32_t ino,
                              uint32_t gen, uint8_t *blk) {
  if (!fs->has_csum) return;
  uint16_t max_ent = (uint16_t)rd16(blk + 4);
  uint32_t tail_off = 12u + (uint32_t)max_ent * 12u;
  if (tail_off + 4u > fs->bs) tail_off = fs->bs - 4u;
  uint8_t le[8];
  wr32(le + 0, ino);
  wr32(le + 4, gen);
  uint32_t crc = ext4_crc32c(fs->csum_seed, le, 8);
  crc = ext4_crc32c(crc, blk, tail_off);
  wr32(blk + tail_off, crc);
}

static void ext_root_load(const struct e2i *in, uint8_t root_raw[60]) {
  for (int i = 0; i < 15; i++) wr32(root_raw + 4 * i, in->block[i]);
}

static void ext_root_store(struct e2i *in, const uint8_t root_raw[60]) {
  for (int i = 0; i < 15; i++) in->block[i] = rd32(root_raw + 4 * i);
}

struct ext_leaf_ent {
  uint32_t ee_block;
  uint16_t ee_len_raw;
  uint64_t ee_start;
};

static void ext_read_leaf(const uint8_t *e, struct ext_leaf_ent *out) {
  out->ee_block = rd32(e + 0);
  out->ee_len_raw = (uint16_t)rd16(e + 4);
  out->ee_start = (uint64_t)rd32(e + 8) | ((uint64_t)rd16(e + 6) << 32);
}

static void ext_write_leaf(uint8_t *e, uint32_t ee_block, uint16_t ee_len_raw,
                           uint64_t start) {
  wr32(e + 0, ee_block);
  wr16(e + 4, ee_len_raw);
  wr16(e + 6, (uint32_t)(start >> 32));
  wr32(e + 8, (uint32_t)start);
}

static void ext_write_idx(uint8_t *e, uint32_t ei_block, uint64_t child) {
  wr32(e + 0, ei_block);
  wr32(e + 4, (uint32_t)child);
  wr16(e + 8, (uint32_t)(child >> 32));
  wr16(e + 10, 0);
}

static int ext_bsearch(const uint8_t *node, uint16_t entries, uint32_t target) {
  int lo = 0, hi = (int)entries - 1, found = -1;
  while (lo <= hi) {
    int mid = lo + (hi - lo) / 2;
    uint32_t k = rd32(node + 12u + (uint32_t)mid * 12u);
    if (k <= target) {
      found = mid;
      lo = mid + 1;
    } else {
      hi = mid - 1;
    }
  }
  return found;
}

struct ext_hop {
  uint64_t blk; /* 0 = root */
  uint16_t entries;
  uint16_t max_ent;
  uint16_t depth;
  int idx; /* selected child index in this node */
};

static int ext_walk_path(struct ext2_fs *fs, const struct e2i *in,
                         uint32_t target, struct ext_hop path[6],
                         int *out_depth) {
  uint8_t root_raw[60];
  ext_root_load(in, root_raw);

  uint64_t cur_blk = 0;
  int depth_expected = -1;
  uint16_t max_cap = 4;

  for (int hop = 0; hop < 6; hop++) {
    struct ext2_cbuf *c = 0;
    const uint8_t *node;
    if (hop == 0) {
      node = root_raw;
    } else {
      int err = 0;
      c = bget(fs, cur_blk, BG_READ, &err);
      if (!c) return err;
      node = c->data;
      max_cap = (uint16_t)((fs->bs - 12u) / 12u);
    }

    uint16_t magic = (uint16_t)rd16(node + 0);
    uint16_t entries = (uint16_t)rd16(node + 2);
    uint16_t max_ent = (uint16_t)rd16(node + 4);
    uint16_t depth = (uint16_t)rd16(node + 6);

    if (magic != EXT4_EXT_MAGIC || max_ent > max_cap || entries > max_ent) {
      if (c) brelse(c);
      return corrupt(fs);
    }
    if (hop == 0) {
      if (depth > 5u) {
        return corrupt(fs);
      }
      depth_expected = (int)depth;
    } else if ((int)depth != depth_expected) {
      brelse(c);
      return corrupt(fs);
    }

    int found = ext_bsearch(node, entries, target);
    path[hop].blk = cur_blk;
    path[hop].entries = entries;
    path[hop].max_ent = max_ent;
    path[hop].depth = depth;
    path[hop].idx = found;

    if (depth == 0) {
      if (c) brelse(c);
      *out_depth = hop;
      return 0;
    }

    if (entries == 0) {
      if (c) brelse(c);
      return corrupt(fs);
    }
    int child_idx = (found >= 0) ? found : 0;
    path[hop].idx = child_idx;
    const uint8_t *e = node + 12u + (uint32_t)child_idx * 12u;
    uint64_t child = (uint64_t)rd32(e + 4) | ((uint64_t)rd16(e + 8) << 32);
    if (c) brelse(c);
    if (!valid_blk(fs, child)) return corrupt(fs);
    cur_blk = child;
    depth_expected = (int)depth - 1;
  }
  return corrupt(fs);
}

/* Update ei_block upward when index 0 of a child node changed its first key. */
static int ext_fix_idx_keys(struct ext2_fs *fs, struct e2i *in, uint32_t ino,
                            const struct ext_hop path[6], int leaf_hop,
                            uint32_t new_first, int *idirty) {
  for (int h = leaf_hop - 1; h >= 0; h--) {
    if (path[h].blk == 0) {
      uint8_t root_raw[60];
      ext_root_load(in, root_raw);
      uint8_t *e = root_raw + 12u + (uint32_t)path[h].idx * 12u;
      wr32(e + 0, new_first);
      ext_root_store(in, root_raw);
      *idirty = 1;
    } else {
      int err = 0;
      struct ext2_cbuf *c = bget(fs, path[h].blk, BG_READ, &err);
      if (!c) return err;
      bmod(fs, c, K_OTHER, 0);
      uint8_t *e = c->data + 12u + (uint32_t)path[h].idx * 12u;
      wr32(e + 0, new_first);
      ext_tail_csum_set(fs, ino, in->generation, c->data);
      brelse(c);
    }
    if (path[h].idx != 0) break;
  }
  return 0;
}

/* Grow tree depth by 1 at the inode root. */
static int ext_grow_depth(struct ext2_fs *fs, struct e2i *in, uint32_t ino,
                          uint64_t new_blk, int *idirty) {
  int err = 0;
  struct ext2_cbuf *c = bget(fs, new_blk, BG_ZERO, &err);
  if (!c) return err;
  bmod(fs, c, K_OTHER, 0);

  uint8_t root_raw[60];
  ext_root_load(in, root_raw);
  uint16_t entries = (uint16_t)rd16(root_raw + 2);
  uint16_t depth = (uint16_t)rd16(root_raw + 6);

  wr16(c->data + 0, EXT4_EXT_MAGIC);
  wr16(c->data + 2, entries);
  wr16(c->data + 4, ext_block_max(fs));
  wr16(c->data + 6, depth);
  wr32(c->data + 8, 0);
  if (entries > 0) memcpy(c->data + 12u, root_raw + 12u, (size_t)entries * 12u);
  ext_tail_csum_set(fs, ino, in->generation, c->data);
  uint32_t first_key = (entries > 0) ? rd32(root_raw + 12u) : 0u;
  brelse(c);

  memset(root_raw, 0, sizeof root_raw);
  wr16(root_raw + 0, EXT4_EXT_MAGIC);
  wr16(root_raw + 2, 1);
  wr16(root_raw + 4, 4);
  wr16(root_raw + 6, depth + 1u);
  wr32(root_raw + 8, 0);
  ext_write_idx(root_raw + 12u, first_key, new_blk);
  ext_root_store(in, root_raw);

  in->blocks += fs->spb;
  *idirty = 1;
  return 0;
}

/* Insert a 12-byte entry (leaf extent or index) into the node at path[lvl],
 * shifting entries [ins_idx .. entries-1] right by 1. Node MUST have room. */
static int ext_node_insert_room(struct ext2_fs *fs, struct e2i *in,
                                uint32_t ino, const struct ext_hop path[6],
                                int lvl, int ins_idx, const uint8_t ent[12],
                                int *idirty) {
  if (path[lvl].blk == 0) {
    uint8_t root_raw[60];
    ext_root_load(in, root_raw);
    uint16_t n = (uint16_t)rd16(root_raw + 2);
    for (int i = (int)n; i > ins_idx; i--)
      memcpy(root_raw + 12u + (uint32_t)i * 12u,
             root_raw + 12u + (uint32_t)(i - 1) * 12u, 12);
    memcpy(root_raw + 12u + (uint32_t)ins_idx * 12u, ent, 12);
    wr16(root_raw + 2, n + 1u);
    ext_root_store(in, root_raw);
    *idirty = 1;
  } else {
    int err = 0;
    struct ext2_cbuf *c = bget(fs, path[lvl].blk, BG_READ, &err);
    if (!c) return err;
    bmod(fs, c, K_OTHER, 0);
    uint16_t n = (uint16_t)rd16(c->data + 2);
    for (int i = (int)n; i > ins_idx; i--)
      memcpy(c->data + 12u + (uint32_t)i * 12u,
             c->data + 12u + (uint32_t)(i - 1) * 12u, 12);
    memcpy(c->data + 12u + (uint32_t)ins_idx * 12u, ent, 12);
    wr16(c->data + 2, n + 1u);
    ext_tail_csum_set(fs, ino, in->generation, c->data);
    brelse(c);
  }
  if (ins_idx == 0) {
    uint32_t key = rd32(ent);
    return ext_fix_idx_keys(fs, in, ino, path, lvl, key, idirty);
  }
  return 0;
}

/* Split full node at path[lvl] using pre-allocated right block `rblk`,
 * inserting `ins_ent` at `ins_idx`. Returns the new index entry for `rblk`
 * in `parent_ent` (to be inserted into path[lvl - 1] at path[lvl - 1].idx + 1).
 */
static int ext_split_node(struct ext2_fs *fs, struct e2i *in, uint32_t ino,
                          const struct ext_hop path[6], int lvl, int ins_idx,
                          const uint8_t ins_ent[12], uint64_t rblk,
                          uint8_t parent_ent[12], int *idirty) {
  int err = 0;
  struct ext2_cbuf *lc = bget(fs, path[lvl].blk, BG_READ, &err);
  if (!lc) return err;
  struct ext2_cbuf *rc = bget(fs, rblk, BG_ZERO, &err);
  if (!rc) {
    brelse(lc);
    return err;
  }
  bmod(fs, lc, K_OTHER, 0);
  bmod(fs, rc, K_OTHER, 0);

  uint16_t n = (uint16_t)rd16(lc->data + 2);
  uint16_t depth = (uint16_t)rd16(lc->data + 6);
  uint32_t total = (uint32_t)n + 1u;
  uint32_t left_n = total / 2u;
  uint32_t right_n = total - left_n;

  /* Build split in place: copy right_n items (from virtual array of size total)
   * into rc->data, and leave left_n items in lc->data. */
  uint32_t r_pos = 0;
  for (uint32_t vi = left_n; vi < total; vi++) {
    const uint8_t *src;
    if ((int)vi < ins_idx)
      src = lc->data + 12u + vi * 12u;
    else if ((int)vi == ins_idx)
      src = ins_ent;
    else
      src = lc->data + 12u + (vi - 1u) * 12u;
    memcpy(rc->data + 12u + r_pos * 12u, src, 12);
    r_pos++;
  }
  if (ins_idx < (int)left_n) {
    for (int i = (int)left_n - 1; i > ins_idx; i--)
      memcpy(lc->data + 12u + (uint32_t)i * 12u,
             lc->data + 12u + (uint32_t)(i - 1) * 12u, 12);
    memcpy(lc->data + 12u + (uint32_t)ins_idx * 12u, ins_ent, 12);
  }

  wr16(lc->data + 2, left_n);
  ext_tail_csum_set(fs, ino, in->generation, lc->data);

  wr16(rc->data + 0, EXT4_EXT_MAGIC);
  wr16(rc->data + 2, right_n);
  wr16(rc->data + 4, ext_block_max(fs));
  wr16(rc->data + 6, depth);
  wr32(rc->data + 8, 0);
  ext_tail_csum_set(fs, ino, in->generation, rc->data);

  uint32_t left_first = rd32(lc->data + 12u);
  uint32_t right_first = rd32(rc->data + 12u);
  brelse(lc);
  brelse(rc);

  in->blocks += fs->spb;
  *idirty = 1;

  ext_write_idx(parent_ent, right_first, rblk);

  if (ins_idx == 0) {
    err = ext_fix_idx_keys(fs, in, ino, path, lvl, left_first, idirty);
    if (err) return err;
  }
  return 0;
}

static int ext_alloc_meta(struct ext2_fs *fs, uint64_t goal,
                          uint64_t *resv, int *nresv, uint64_t *out) {
  if (resv && nresv && *nresv > 0) {
    *out = resv[--(*nresv)];
    return 0;
  }
  return balloc(fs, goal, out);
}

/* Insert extent [ee_block, ee_len_raw, start] into `in`'s extent tree,
 * coalescing with adjacent written extents where possible and splitting full
 * nodes up to depth 5.  Optional pre-allocated blocks in `resv[0..*nresv)` are
 * consumed before calling balloc() so multi-insert splits stay atomic on
 * ENOSPC. */
static int ext_insert_extent_resv(struct ext2_fs *fs, struct e2i *in,
                                  uint32_t ino, uint32_t ee_block,
                                  uint16_t ee_len_raw, uint64_t start,
                                  int allow_coalesce, uint64_t *resv,
                                  int *nresv, int *idirty) {
  struct ext_hop path[6];
  int leaf_hop = 0;
  int err = ext_walk_path(fs, in, ee_block, path, &leaf_hop);
  if (err) return err;

  /* Check coalescing with left or right neighbor in leaf (written only). */
  if (allow_coalesce && ee_len_raw <= EXT4_EXT_MAX_LEN) {
    struct ext2_cbuf *lc = 0;
    uint8_t root_raw[60];
    uint8_t *node;
    if (path[leaf_hop].blk == 0) {
      ext_root_load(in, root_raw);
      node = root_raw;
    } else {
      lc = bget(fs, path[leaf_hop].blk, BG_READ, &err);
      if (!lc) return err;
      node = lc->data;
    }
    uint16_t n = (uint16_t)rd16(node + 2);
    int found = path[leaf_hop].idx;

    /* Try left neighbor at `found`. */
    if (found >= 0) {
      uint8_t *le = node + 12u + (uint32_t)found * 12u;
      struct ext_leaf_ent L;
      ext_read_leaf(le, &L);
      if (L.ee_len_raw <= EXT4_EXT_MAX_LEN &&
          (uint64_t)L.ee_block + L.ee_len_raw == ee_block &&
          L.ee_start + L.ee_len_raw == start &&
          (uint32_t)L.ee_len_raw + ee_len_raw <= EXT4_EXT_MAX_LEN) {
        uint16_t merged_len = (uint16_t)(L.ee_len_raw + ee_len_raw);
        wr16(le + 4, merged_len);
        /* Also check if merged extent now meets right neighbor `found + 1`. */
        if (found + 1 < (int)n) {
          uint8_t *re = node + 12u + (uint32_t)(found + 1) * 12u;
          struct ext_leaf_ent R;
          ext_read_leaf(re, &R);
          if (R.ee_len_raw <= EXT4_EXT_MAX_LEN &&
              (uint64_t)L.ee_block + merged_len == R.ee_block &&
              L.ee_start + merged_len == R.ee_start &&
              (uint32_t)merged_len + R.ee_len_raw <= EXT4_EXT_MAX_LEN) {
            wr16(le + 4, (uint16_t)(merged_len + R.ee_len_raw));
            for (int i = found + 1; i + 1 < (int)n; i++)
              memcpy(node + 12u + (uint32_t)i * 12u,
                     node + 12u + (uint32_t)(i + 1) * 12u, 12);
            wr16(node + 2, n - 1u);
          }
        }
        if (lc) {
          bmod(fs, lc, K_OTHER, 0);
          ext_tail_csum_set(fs, ino, in->generation, lc->data);
          brelse(lc);
        } else {
          ext_root_store(in, root_raw);
          *idirty = 1;
        }
        return 0;
      }
    }

    /* Try right neighbor at `found + 1`. */
    int ridx = found + 1;
    if (ridx < (int)n) {
      uint8_t *re = node + 12u + (uint32_t)ridx * 12u;
      struct ext_leaf_ent R;
      ext_read_leaf(re, &R);
      if (R.ee_len_raw <= EXT4_EXT_MAX_LEN &&
          (uint64_t)ee_block + ee_len_raw == R.ee_block &&
          start + ee_len_raw == R.ee_start &&
          (uint32_t)ee_len_raw + R.ee_len_raw <= EXT4_EXT_MAX_LEN) {
        ext_write_leaf(re, ee_block, (uint16_t)(ee_len_raw + R.ee_len_raw),
                       start);
        if (lc) {
          bmod(fs, lc, K_OTHER, 0);
          ext_tail_csum_set(fs, ino, in->generation, lc->data);
          brelse(lc);
        } else {
          ext_root_store(in, root_raw);
          *idirty = 1;
        }
        if (ridx == 0) {
          err = ext_fix_idx_keys(fs, in, ino, path, leaf_hop, ee_block, idirty);
          if (err) return err;
        }
        return 0;
      }
    }
    if (lc) brelse(lc);
  }

  /* Find lowest ancestor with room; pre-allocate ALL metadata blocks (depth
   * growth + splits) before mutating any node so ENOSPC leaves the tree
   * untouched. */
  int room_lvl = -1;
  for (int h = leaf_hop; h >= 0; h--) {
    if (path[h].entries < path[h].max_ent) {
      room_lvl = h;
      break;
    }
  }
  uint64_t goal = fs->alloc_hint;
  if (!valid_blk(fs, goal)) goal = group_first_block(fs, ino_group(fs, ino));

  uint64_t split_blks[6];
  int npre_splits = 0;

  if (room_lvl < 0) {
    if (path[0].depth >= 5u) return -ENOSPC;
    int need_total = 1 + leaf_hop;
    uint64_t pre[7];
    for (int s = 0; s < need_total; s++) {
      err = ext_alloc_meta(fs, goal + (uint64_t)s, resv, nresv, &pre[s]);
      if (err) {
        for (int k = 0; k < s; k++) (void)bfree(fs, pre[k]);
        return err;
      }
    }
    err = ext_grow_depth(fs, in, ino, pre[0], idirty);
    if (err) {
      for (int k = 0; k < need_total; k++) (void)bfree(fs, pre[k]);
      return err;
    }
    for (int s = 1; s < need_total; s++) split_blks[npre_splits++] = pre[s];

    err = ext_walk_path(fs, in, ee_block, path, &leaf_hop);
    if (err) {
      for (int k = 0; k < npre_splits; k++) (void)bfree(fs, split_blks[k]);
      return err;
    }
    room_lvl = -1;
    for (int h = leaf_hop; h >= 0; h--) {
      if (path[h].entries < path[h].max_ent) {
        room_lvl = h;
        break;
      }
    }
    if (room_lvl < 0) {
      for (int k = 0; k < npre_splits; k++) (void)bfree(fs, split_blks[k]);
      return corrupt(fs);
    }
  }

  int ins_idx = path[leaf_hop].idx + 1;
  uint8_t cur_ent[12];
  ext_write_leaf(cur_ent, ee_block, ee_len_raw, start);

  if (room_lvl == leaf_hop) {
    for (int k = 0; k < npre_splits; k++) (void)bfree(fs, split_blks[k]);
    return ext_node_insert_room(fs, in, ino, path, leaf_hop, ins_idx, cur_ent,
                                idirty);
  }

  int nsplits = leaf_hop - room_lvl;
  if (nsplits > 6) {
    for (int k = 0; k < npre_splits; k++) (void)bfree(fs, split_blks[k]);
    return corrupt(fs);
  }
  for (int s = npre_splits; s < nsplits; s++) {
    err = ext_alloc_meta(fs, goal + (uint64_t)s, resv, nresv, &split_blks[s]);
    if (err) {
      for (int k = 0; k < s; k++) (void)bfree(fs, split_blks[k]);
      return err;
    }
  }
  for (int k = nsplits; k < npre_splits; k++) (void)bfree(fs, split_blks[k]);

  int cur_ins = ins_idx;
  for (int lvl = leaf_hop; lvl > room_lvl; lvl--) {
    uint8_t next_ent[12];
    err = ext_split_node(fs, in, ino, path, lvl, cur_ins, cur_ent,
                         split_blks[leaf_hop - lvl], next_ent, idirty);
    if (err) return err;
    memcpy(cur_ent, next_ent, 12);
    cur_ins = path[lvl - 1].idx + 1;
  }
  return ext_node_insert_room(fs, in, ino, path, room_lvl, cur_ins, cur_ent,
                              idirty);
}

static int ext_insert_extent(struct ext2_fs *fs, struct e2i *in, uint32_t ino,
                             uint32_t ee_block, uint16_t ee_len_raw,
                             uint64_t start, int allow_coalesce, int *idirty) {
  return ext_insert_extent_resv(fs, in, ino, ee_block, ee_len_raw, start,
                                allow_coalesce, 0, 0, idirty);
}

/* Read/write extent-tree block mapper. */
static int bmap_extents_alloc(struct ext2_fs *fs, struct e2i *in, uint32_t ino,
                              uint64_t lblk, int alloc, uint64_t *pblk,
                              int *fresh, int *idirty) {
  *pblk = 0;
  *fresh = 0;
  if (lblk > 0xFFFFFFFFull) return alloc ? -EFBIG : 0;
  uint32_t target = (uint32_t)lblk;

  struct ext_hop path[6];
  int leaf_hop = 0;
  int err = ext_walk_path(fs, in, target, path, &leaf_hop);
  if (err) return err;

  /* Inspect leaf entry at path[leaf_hop].idx. */
  uint64_t leaf_blk = path[leaf_hop].blk;
  int found = path[leaf_hop].idx;

  if (found >= 0) {
    struct ext_leaf_ent L;
    if (leaf_blk == 0) {
      uint8_t root_raw[60];
      ext_root_load(in, root_raw);
      ext_read_leaf(root_raw + 12u + (uint32_t)found * 12u, &L);
    } else {
      struct ext2_cbuf *c = bget(fs, leaf_blk, BG_READ, &err);
      if (!c) return err;
      ext_read_leaf(c->data + 12u + (uint32_t)found * 12u, &L);
      brelse(c);
    }
    int unwritten = (L.ee_len_raw > EXT4_EXT_MAX_LEN);
    uint32_t ee_len = unwritten ? (L.ee_len_raw - EXT4_EXT_MAX_LEN) : L.ee_len_raw;
    if (ee_len > 0 && (uint64_t)(target - L.ee_block) < ee_len) {
      uint64_t phys = L.ee_start + (uint64_t)(target - L.ee_block);
      if (!valid_blk(fs, phys)) return corrupt(fs);
      if (!alloc) {
        *pblk = unwritten ? 0 : phys;
        return 0;
      }
      if (!unwritten) {
        *pblk = phys;
        return 0;
      }
      /* Convert/split unwritten extent on write. */
      uint32_t left_len = target - L.ee_block;
      uint32_t right_len = (L.ee_block + ee_len) - (target + 1u);
      if (left_len == 0 && right_len == 0) {
        if (leaf_blk == 0) {
          uint8_t root_raw[60];
          ext_root_load(in, root_raw);
          wr16(root_raw + 12u + (uint32_t)found * 12u + 4u, 1u);
          ext_root_store(in, root_raw);
          *idirty = 1;
        } else {
          struct ext2_cbuf *c = bget(fs, leaf_blk, BG_READ, &err);
          if (!c) return err;
          bmod(fs, c, K_OTHER, 0);
          wr16(c->data + 12u + (uint32_t)found * 12u + 4u, 1u);
          ext_tail_csum_set(fs, ino, in->generation, c->data);
          brelse(c);
        }
      } else {
        /* Pre-allocate worst-case metadata blocks BEFORE mutating the existing
         * unwritten extent so ENOSPC never leaks a block or leaves a stale
         * parent index key. */
        uint16_t need_slots = (left_len > 0 && right_len > 0) ? 2u : 1u;
        int need_blks = 0;
        if ((uint32_t)path[leaf_hop].entries + need_slots >
            (uint32_t)path[leaf_hop].max_ent) {
          int anc_room = -1;
          for (int h = leaf_hop - 1; h >= 0; h--) {
            if (path[h].entries < path[h].max_ent) {
              anc_room = h;
              break;
            }
          }
          if (anc_room >= 0) {
            need_blks = leaf_hop - anc_room;
          } else {
            if (path[0].depth >= 5u) return -ENOSPC;
            need_blks = 1 + leaf_hop;
          }
        }
        uint64_t resv[8];
        int nresv = 0;
        if (need_blks > 0) {
          uint64_t rgoal = fs->alloc_hint;
          if (!valid_blk(fs, rgoal))
            rgoal = group_first_block(fs, ino_group(fs, ino));
          for (int s = 0; s < need_blks; s++) {
            err = balloc(fs, rgoal + (uint64_t)s, &resv[nresv]);
            if (err) {
              for (int k = 0; k < nresv; k++) (void)bfree(fs, resv[k]);
              return err;
            }
            nresv++;
          }
        }

        uint32_t keep_blk = (left_len > 0) ? L.ee_block : (target + 1u);
        uint32_t keep_len = (left_len > 0) ? left_len : right_len;
        uint64_t keep_start = (left_len > 0) ? L.ee_start : (phys + 1u);
        if (leaf_blk == 0) {
          uint8_t root_raw[60];
          ext_root_load(in, root_raw);
          ext_write_leaf(root_raw + 12u + (uint32_t)found * 12u, keep_blk,
                         (uint16_t)(EXT4_EXT_MAX_LEN + keep_len), keep_start);
          ext_root_store(in, root_raw);
          *idirty = 1;
        } else {
          struct ext2_cbuf *c = bget(fs, leaf_blk, BG_READ, &err);
          if (!c) {
            for (int k = 0; k < nresv; k++) (void)bfree(fs, resv[k]);
            return err;
          }
          bmod(fs, c, K_OTHER, 0);
          ext_write_leaf(c->data + 12u + (uint32_t)found * 12u, keep_blk,
                         (uint16_t)(EXT4_EXT_MAX_LEN + keep_len), keep_start);
          ext_tail_csum_set(fs, ino, in->generation, c->data);
          brelse(c);
        }
        if (left_len > 0 && right_len > 0) {
          err = ext_insert_extent_resv(fs, in, ino, target + 1u,
                                       (uint16_t)(EXT4_EXT_MAX_LEN + right_len),
                                       phys + 1u, 0, resv, &nresv, idirty);
          if (err) {
            for (int k = 0; k < nresv; k++) (void)bfree(fs, resv[k]);
            return err;
          }
        }
        err = ext_insert_extent_resv(fs, in, ino, target, 1u, phys, 1, resv,
                                     &nresv, idirty);
        for (int k = 0; k < nresv; k++) (void)bfree(fs, resv[k]);
        if (err) return err;
      }
      *pblk = phys;
      *fresh = 1;
      return 0;
    }
  }

  if (!alloc) {
    *pblk = 0;
    return 0;
  }

  /* Choose contiguous allocation goal from previous extent if possible. */
  uint64_t goal = fs->alloc_hint;
  if (found >= 0) {
    struct ext_leaf_ent L;
    if (leaf_blk == 0) {
      uint8_t root_raw[60];
      ext_root_load(in, root_raw);
      ext_read_leaf(root_raw + 12u + (uint32_t)found * 12u, &L);
    } else {
      struct ext2_cbuf *c = bget(fs, leaf_blk, BG_READ, &err);
      if (!c) return err;
      ext_read_leaf(c->data + 12u + (uint32_t)found * 12u, &L);
      brelse(c);
    }
    uint32_t len_l = (L.ee_len_raw > EXT4_EXT_MAX_LEN)
                         ? (L.ee_len_raw - EXT4_EXT_MAX_LEN)
                         : L.ee_len_raw;
    if (valid_blk(fs, L.ee_start + len_l)) goal = L.ee_start + len_l;
  }
  if (!valid_blk(fs, goal)) goal = group_first_block(fs, ino_group(fs, ino));

  uint64_t new_pblk = 0;
  err = balloc(fs, goal, &new_pblk);
  if (err) return err;

  err = ext_insert_extent(fs, in, ino, target, 1u, new_pblk, 1, idirty);
  if (err) {
    (void)bfree(fs, new_pblk);
    return err;
  }
  in->blocks += fs->spb;
  *idirty = 1;
  *pblk = new_pblk;
  *fresh = 1;
  return 0;
}

static void ext_drop_blocks(struct e2i *in, uint64_t units) {
  if (in->blocks >= units)
    in->blocks -= units;
  else
    in->blocks = 0;
}

/* Recursively truncate extent subtree rooted at `node_blk` (0 = inode root)
 * at logical block `cut`. Sets `*emptied = 1` if an external node became empty
 * and was freed. */
static int ext_trunc_node(struct ext2_fs *fs, struct e2i *in, uint32_t ino,
                          uint64_t node_blk, uint64_t cut, int *emptied) {
  *emptied = 0;
  uint8_t root_raw[60];
  uint16_t entries, depth;
  if (node_blk == 0) {
    ext_root_load(in, root_raw);
    if (rd16(root_raw + 0) != EXT4_EXT_MAGIC) return corrupt(fs);
    entries = (uint16_t)rd16(root_raw + 2);
    depth = (uint16_t)rd16(root_raw + 6);
  } else {
    int err = 0;
    struct ext2_cbuf *c = bget(fs, node_blk, BG_READ, &err);
    if (!c) return err;
    if (rd16(c->data + 0) != EXT4_EXT_MAGIC) {
      brelse(c);
      return corrupt(fs);
    }
    entries = (uint16_t)rd16(c->data + 2);
    depth = (uint16_t)rd16(c->data + 6);
    brelse(c);
  }

  if (entries == 0) {
    if (node_blk != 0) {
      int r = bfree(fs, node_blk);
      ext_drop_blocks(in, fs->spb);
      *emptied = 1;
      return r;
    }
    return 0;
  }

  int rc = 0;
  int mod = 0;
  uint16_t cur_entries = entries;

  if (depth == 0) {
    struct ext2_cbuf *c = 0;
    uint8_t *node;
    if (node_blk == 0) {
      node = root_raw;
    } else {
      int err = 0;
      c = bget(fs, node_blk, BG_READ, &err);
      if (!c) return err;
      node = c->data;
    }
    for (int i = (int)entries - 1; i >= 0; i--) {
      uint8_t *e = node + 12u + (uint32_t)i * 12u;
      struct ext_leaf_ent L;
      ext_read_leaf(e, &L);
      int unwritten = (L.ee_len_raw > EXT4_EXT_MAX_LEN);
      uint32_t ee_len =
          unwritten ? (L.ee_len_raw - EXT4_EXT_MAX_LEN) : L.ee_len_raw;
      uint64_t ee_end = (uint64_t)L.ee_block + ee_len;
      if (ee_end <= cut) break;
      if ((uint64_t)L.ee_block >= cut) {
        for (uint32_t k = 0; k < ee_len; k++) {
          int r = bfree(fs, L.ee_start + k);
          if (r && !rc) rc = r;
          ext_drop_blocks(in, fs->spb);
        }
        cur_entries--;
        mod = 1;
      } else {
        uint32_t keep = (uint32_t)(cut - L.ee_block);
        uint32_t drop = ee_len - keep;
        for (uint32_t k = 0; k < drop; k++) {
          int r = bfree(fs, L.ee_start + keep + k);
          if (r && !rc) rc = r;
          ext_drop_blocks(in, fs->spb);
        }
        wr16(e + 4, unwritten ? (EXT4_EXT_MAX_LEN + keep) : keep);
        mod = 1;
        break;
      }
    }
    if (mod) {
      if (node_blk == 0) {
        wr16(root_raw + 2, cur_entries);
        ext_root_store(in, root_raw);
      } else if (cur_entries == 0) {
        brelse(c);
        c = 0;
        int r = bfree(fs, node_blk);
        if (r && !rc) rc = r;
        ext_drop_blocks(in, fs->spb);
        *emptied = 1;
      } else {
        bmod(fs, c, K_OTHER, 0);
        wr16(c->data + 2, cur_entries);
        ext_tail_csum_set(fs, ino, in->generation, c->data);
      }
    }
    if (c) brelse(c);
    return rc;
  }

  /* Internal index node: iterate children right-to-left. */
  for (int i = (int)entries - 1; i >= 0; i--) {
    uint64_t child_blk = 0;
    uint32_t next_blk_key = 0;
    int has_next = (i + 1 < (int)cur_entries);
    if (node_blk == 0) {
      const uint8_t *e = root_raw + 12u + (uint32_t)i * 12u;
      child_blk = (uint64_t)rd32(e + 4) | ((uint64_t)rd16(e + 8) << 32);
      if (has_next)
        next_blk_key = rd32(root_raw + 12u + (uint32_t)(i + 1) * 12u);
    } else {
      int err = 0;
      struct ext2_cbuf *c = bget(fs, node_blk, BG_READ, &err);
      if (!c) return rc ? rc : err;
      const uint8_t *e = c->data + 12u + (uint32_t)i * 12u;
      child_blk = (uint64_t)rd32(e + 4) | ((uint64_t)rd16(e + 8) << 32);
      if (has_next)
        next_blk_key = rd32(c->data + 12u + (uint32_t)(i + 1) * 12u);
      brelse(c);
    }
    if (!valid_blk(fs, child_blk)) {
      if (!rc) rc = corrupt(fs);
      continue;
    }
    if (has_next && (uint64_t)next_blk_key <= cut) break;

    int child_emp = 0;
    int r = ext_trunc_node(fs, in, ino, child_blk, cut, &child_emp);
    if (r && !rc) rc = r;
    if (child_emp) {
      if (node_blk == 0) {
        for (int k = i; k + 1 < (int)cur_entries; k++)
          memcpy(root_raw + 12u + (uint32_t)k * 12u,
                 root_raw + 12u + (uint32_t)(k + 1) * 12u, 12);
        cur_entries--;
        mod = 1;
      } else {
        int err = 0;
        struct ext2_cbuf *c = bget(fs, node_blk, BG_READ, &err);
        if (!c) return rc ? rc : err;
        bmod(fs, c, K_OTHER, 0);
        for (int k = i; k + 1 < (int)cur_entries; k++)
          memcpy(c->data + 12u + (uint32_t)k * 12u,
                 c->data + 12u + (uint32_t)(k + 1) * 12u, 12);
        cur_entries--;
        wr16(c->data + 2, cur_entries);
        ext_tail_csum_set(fs, ino, in->generation, c->data);
        brelse(c);
      }
    }
  }

  if (node_blk == 0 && mod) {
    wr16(root_raw + 2, cur_entries);
    if (cur_entries == 0) wr16(root_raw + 6, 0);
    ext_root_store(in, root_raw);
  } else if (node_blk != 0 && cur_entries == 0) {
    int r = bfree(fs, node_blk);
    if (r && !rc) rc = r;
    ext_drop_blocks(in, fs->spb);
    *emptied = 1;
  }
  return rc;
}

static int extent_truncate(struct ext2_fs *fs, struct e2i *in, uint32_t ino,
                           uint64_t cut) {
  if (cut > 0xFFFFFFFFull) return 0;
  int emp = 0;
  return ext_trunc_node(fs, in, ino, 0, cut, &emp);
}

/* Map logical block `lblk` of `in`. */
static int bmap(struct ext2_fs *fs, struct e2i *in, uint32_t ino,
                uint64_t lblk, int alloc, uint64_t *pblk, int *fresh,
                int *idirty) {
  *fresh = 0;
  if (in->flags & EXT4_EXTENTS_FL)
    return bmap_extents_alloc(fs, in, ino, lblk, alloc, pblk, fresh, idirty);

  uint32_t idx[3];
  int depth;
  int slot;
  uint64_t p = fs->ppb;
  if (lblk < 12) {
    depth = 0;
    slot = (int)lblk;
  } else if ((lblk -= 12) < p) {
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
    return -EFBIG;
  }
  uint64_t goal = fs->alloc_hint;
  if (!valid_blk(fs, goal)) goal = group_first_block(fs, ino_group(fs, ino));
  int err;
  uint64_t cur = in->block[slot];
  if (cur && !valid_blk(fs, cur)) return corrupt(fs);
  if (!cur) {
    if (!alloc) {
      *pblk = 0;
      return 0;
    }
    err = balloc(fs, goal, &cur);
    if (err) return err;
    if (cur > 0xFFFFFFFFull) {
      (void)bfree(fs, cur);
      return -EFBIG;
    }
    if (depth > 0) {
      struct ext2_cbuf *z = bget(fs, cur, BG_ZERO, &err);
      if (!z) return err;
      brelse(z);
    } else {
      *fresh = 1;
    }
    in->block[slot] = (uint32_t)cur;
    in->blocks += fs->spb;
    *idirty = 1;
  }
  for (int level = 0; level < depth; level++) {
    struct ext2_cbuf *c = bget(fs, cur, BG_READ, &err);
    if (!c) return err;
    uint8_t *e = c->data + idx[level] * 4u;
    uint64_t nxt = rd32(e);
    if (nxt && !valid_blk(fs, nxt)) {
      brelse(c);
      return corrupt(fs);
    }
    if (!nxt) {
      if (!alloc) {
        brelse(c);
        *pblk = 0;
        return 0;
      }
      err = balloc(fs, cur + 1, &nxt);
      if (err) {
        brelse(c);
        return err;
      }
      if (nxt > 0xFFFFFFFFull) {
        brelse(c);
        (void)bfree(fs, nxt);
        return -EFBIG;
      }
      wr32(e, (uint32_t)nxt);
      bmod(fs, c, K_OTHER, 0);
      in->blocks += fs->spb;
      *idirty = 1;
      if (level < depth - 1) {
        struct ext2_cbuf *z = bget(fs, nxt, BG_ZERO, &err);
        if (!z) {
          brelse(c);
          return err;
        }
        brelse(z);
      } else {
        *fresh = 1;
      }
    }
    brelse(c);
    cur = nxt;
  }
  *pblk = cur;
  return 0;
}

int ext2_bmap_blk(struct ext2_fs *fs, uint32_t ino, uint64_t lblk,
                  uint64_t *pblk) {
  if (!fs || !pblk) return -EINVAL;
  *pblk = 0;
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  int fresh = 0, idirty = 0;
  return bmap(fs, &in, ino, lblk, 0, pblk, &fresh, &idirty);
}

/* ---- freeing trees (truncate, delete) ---------------------------------- */

static uint64_t span_of(const struct ext2_fs *fs, int depth) {
  uint64_t s = 1;
  for (int i = 0; i < depth; i++) s *= fs->ppb;
  return s;
}

static void drop_blocks(struct ext2_fs *fs, struct e2i *in) {
  if (in->blocks >= fs->spb)
    in->blocks -= fs->spb;
  else
    in->blocks = 0;
}

static int free_tree(struct ext2_fs *fs, uint32_t blk, int depth,
                     struct e2i *in) {
  if (!valid_blk(fs, blk)) return corrupt(fs);
  int rc = 0;
  if (depth > 0) {
    int err;
    struct ext2_cbuf *c = bget(fs, blk, BG_READ, &err);
    if (!c) return err;
    for (uint32_t i = 0; i < fs->ppb; i++) {
      uint32_t ch = rd32(c->data + 4 * i);
      if (!ch) continue;
      int r = free_tree(fs, ch, depth - 1, in);
      if (r && !rc) rc = r;
    }
    brelse(c);
  }
  int r = bfree(fs, blk);
  if (r && !rc) rc = r;
  drop_blocks(fs, in);
  return rc;
}

static int trunc_tree(struct ext2_fs *fs, uint32_t *ptr, int depth,
                      uint64_t base, uint64_t cut, struct e2i *in) {
  uint32_t blk = *ptr;
  if (!blk) return 0;
  if (!valid_blk(fs, blk)) return corrupt(fs);
  uint64_t span = span_of(fs, depth);
  if (base >= cut) {
    int r = free_tree(fs, blk, depth, in);
    *ptr = 0;
    return r;
  }
  if (depth == 0 || base + span <= cut) return 0;
  int err;
  struct ext2_cbuf *c = bget(fs, blk, BG_READ, &err);
  if (!c) return err;
  uint64_t cspan = span_of(fs, depth - 1);
  int any = 0, rc = 0;
  for (uint32_t i = 0; i < fs->ppb; i++) {
    uint32_t ch = rd32(c->data + 4 * i);
    if (!ch) continue;
    uint64_t cbase = base + (uint64_t)i * cspan;
    if (cbase + cspan <= cut) {
      any = 1;
      continue;
    }
    uint32_t nc = ch;
    int r = trunc_tree(fs, &nc, depth - 1, cbase, cut, in);
    if (r && !rc) rc = r;
    if (nc != ch) {
      wr32(c->data + 4 * i, nc);
      bmod(fs, c, K_OTHER, 0);
    }
    if (nc) any = 1;
  }
  brelse(c);
  if (!any) {
    int r = bfree(fs, blk);
    if (r && !rc) rc = r;
    drop_blocks(fs, in);
    *ptr = 0;
  }
  return rc;
}

static int fast_symlink(const struct ext2_fs *fs, const struct e2i *in) {
  uint32_t acl = in->file_acl ? fs->spb : 0;
  return S_ISLNK_(in->mode) && !(in->flags & EXT4_EXTENTS_FL) &&
         in->blocks <= acl;
}

static int trunc_blocks(struct ext2_fs *fs, struct e2i *in, uint32_t ino,
                        uint64_t cut) {
  if (fast_symlink(fs, in)) return 0;
  if (in->flags & EXT4_EXTENTS_FL) return extent_truncate(fs, in, ino, cut);
  uint64_t p = fs->ppb;
  int rc = 0, r;
  for (int i = 0; i < 12; i++) {
    r = trunc_tree(fs, &in->block[i], 0, (uint64_t)i, cut, in);
    if (r && !rc) rc = r;
  }
  r = trunc_tree(fs, &in->block[12], 1, 12, cut, in);
  if (r && !rc) rc = r;
  r = trunc_tree(fs, &in->block[13], 2, 12 + p, cut, in);
  if (r && !rc) rc = r;
  r = trunc_tree(fs, &in->block[14], 3, 12 + p + p * p, cut, in);
  if (r && !rc) rc = r;
  return rc;
}

static int zero_tail(struct ext2_fs *fs, struct e2i *in, uint32_t ino,
                     uint64_t from) {
  uint32_t boff = (uint32_t)(from & (fs->bs - 1));
  if (boff == 0) return 0;
  uint64_t pblk;
  int fresh, idirty = 0;
  int err = bmap(fs, in, ino, from >> fs->log_bs, 0, &pblk, &fresh, &idirty);
  if (err || !pblk) return err;
  struct ext2_cbuf *c = bget(fs, pblk, BG_READ, &err);
  if (!c) return err;
  bmod(fs, c, K_DATA, 0);
  memset(c->data + boff, 0, fs->bs - boff);
  brelse(c);
  return 0;
}

static void xattr_blk_csum_set(const struct ext2_fs *fs, uint64_t blk,
                               uint8_t *data) {
  if (!fs->has_csum) return;
  static const uint8_t zero4[4] = {0, 0, 0, 0};
  uint8_t blk_le[8];
  wr32(blk_le + 0, (uint32_t)blk);
  wr32(blk_le + 4, (uint32_t)(blk >> 32));
  uint32_t crc = ext4_crc32c(fs->csum_seed, blk_le, 8);
  crc = ext4_crc32c(crc, data, 0x10u);
  crc = ext4_crc32c(crc, zero4, 4);
  if (fs->bs > 0x14u)
    crc = ext4_crc32c(crc, data + 0x14u, fs->bs - 0x14u);
  wr32(data + 0x10u, crc);
}

static int free_xattr(struct ext2_fs *fs, struct e2i *in) {
  uint64_t b = in->file_acl;
  if (!b) return 0;
  in->file_acl = 0;
  if (!valid_blk(fs, b)) return corrupt(fs);
  int err;
  struct ext2_cbuf *c = bget(fs, b, BG_READ, &err);
  if (!c) return err;
  if (rd32(c->data) != 0xEA020000u) {
    brelse(c);
    return corrupt(fs);
  }
  uint32_t refs = rd32(c->data + 4);
  if (refs > 1) {
    wr32(c->data + 4, refs - 1);
    xattr_blk_csum_set(fs, b, c->data);
    bmod(fs, c, K_OTHER, 0);
    brelse(c);
    return 0;
  }
  brelse(c);
  drop_blocks(fs, in);
  return bfree(fs, b);
}

static int is_open(const struct ext2_fs *fs, uint32_t ino) {
  for (uint32_t i = 0; i < fs->open_hi; i++)
    if (fs->open[i].ino == ino && fs->open[i].refs) return 1;
  return 0;
}

static int inode_delete(struct ext2_fs *fs, uint32_t ino) {
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  int is_dir = S_ISDIR_(in.mode);
  int rc = trunc_blocks(fs, &in, ino, 0);
  int r = free_xattr(fs, &in);
  if (r && !rc) rc = r;
  in.size = 0;
  in.blocks = 0;
  in.links = 0;
  in.dtime = e2_now(fs);
  if (!in.dtime) in.dtime = 1;
  if (!fast_symlink(fs, &in)) {
    if (in.flags & EXT4_EXTENTS_FL)
      ext_init_root(&in);
    else
      for (int i = 0; i < 15; i++) in.block[i] = 0;
  }
  r = iwrite(fs, ino, &in);
  if (r && !rc) rc = r;
  r = ifree_bitmap(fs, ino, is_dir);
  if (r && !rc) rc = r;
  return rc;
}

static int maybe_delete(struct ext2_fs *fs, uint32_t ino) {
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  if (in.links != 0 || is_open(fs, ino)) return 0;
  return inode_delete(fs, ino);
}

/* ======================================================================== */
/* 5. regular-file data                                                     */
/* ======================================================================== */

int ext2_file_size(struct ext2_fs *fs, uint32_t ino, uint64_t *size) {
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  *size = in.size;
  return 0;
}

#define EXT2_RA_BLOCKS 32

static void read_ahead(struct ext2_fs *fs, struct e2i *in, uint32_t ino,
                       uint64_t lblk, uint32_t n) {
  void *bufs[EXT2_RA_BLOCKS];
  struct ext2_cbuf *cs[EXT2_RA_BLOCKS];
  uint64_t first = 0;
  uint32_t k = 0;
  if (n > EXT2_RA_BLOCKS) n = EXT2_RA_BLOCKS;
  while (k < n) {
    uint64_t pblk;
    int fresh, idirty = 0;
    if (bmap(fs, in, ino, lblk + k, 0, &pblk, &fresh, &idirty) || !pblk) break;
    if (k == 0) first = pblk;
    else if (pblk != first + k) break;
    if (cache_find(fs, pblk)) break;
    int err;
    struct ext2_cbuf *c = bget(fs, pblk, BG_NOREAD, &err);
    if (!c) break;
    c->valid = 0;
    cs[k] = c;
    bufs[k] = c->data;
    k++;
  }
  if (k == 0) return;
  int rc = dev_run(fs, first, bufs, k, 0);
  for (uint32_t i = 0; i < k; i++) {
    brelse(cs[i]);
    if (rc == 0) {
      cs[i]->valid = 1;
      cs[i]->ref = 0;
    } else {
      hash_remove(fs, (int32_t)(cs[i] - fs->cache));
    }
  }
  if (rc == 0) fs->st_ra += k;
}

int64_t ext2_read(struct ext2_fs *fs, uint32_t ino, uint64_t off, void *buf,
                  uint64_t len) {
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  if (S_ISDIR_(in.mode)) return -EISDIR;
  if (!S_ISREG_(in.mode)) return -EINVAL;
  if (off >= in.size || len == 0) return 0;
  if (len > in.size - off) len = in.size - off;
  uint8_t *dst = (uint8_t *)buf;
  uint64_t done = 0;
  uint64_t last_lblk = (in.size - 1) >> fs->log_bs;
  while (done < len) {
    uint64_t pos = off + done;
    uint64_t lblk = pos >> fs->log_bs;
    uint32_t boff = (uint32_t)(pos & (fs->bs - 1));
    uint64_t n = fs->bs - boff;
    if (n > len - done) n = len - done;
    uint64_t pblk;
    int fresh, idirty = 0;
    err = bmap(fs, &in, ino, lblk, 0, &pblk, &fresh, &idirty);
    if (err) return done ? (int64_t)done : err;
    if (!pblk) {
      memset(dst + done, 0, (size_t)n);
    } else if (boff == 0 && n == fs->bs && !cache_find(fs, pblk)) {
      void *bufs[EXT2_RUN_MAX];
      uint32_t k = 1;
      bufs[0] = dst + done;
      while (k < EXT2_RUN_MAX && done + (uint64_t)(k + 1) * fs->bs <= len) {
        uint64_t nb;
        int fr, id2 = 0;
        if (bmap(fs, &in, ino, lblk + k, 0, &nb, &fr, &id2) || nb != pblk + k ||
            cache_find(fs, nb))
          break;
        bufs[k] = dst + done + (uint64_t)k * fs->bs;
        k++;
      }
      if (dev_run(fs, pblk, bufs, k, 0) != 0) return done ? (int64_t)done : -EIO;
      n = (uint64_t)k * fs->bs;
      int seq = fs->ra_ino == ino && fs->ra_next == lblk;
      fs->ra_ino = ino;
      fs->ra_next = lblk + k;
      uint64_t nx = lblk + k;
      if (seq && done + n >= len && nx <= last_lblk)
        read_ahead(fs, &in, ino, nx,
                   (uint32_t)(last_lblk - nx + 1 < EXT2_RA_BLOCKS ? last_lblk - nx + 1
                                                                  : EXT2_RA_BLOCKS));
    } else {
      int seq = !cache_find(fs, pblk) && fs->ra_ino == ino && fs->ra_next == lblk;
      struct ext2_cbuf *c = bget(fs, pblk, BG_READ, &err);
      if (!c) return done ? (int64_t)done : err;
      memcpy(dst + done, c->data + boff, (size_t)n);
      brelse(c);
      fs->ra_ino = ino;
      fs->ra_next = lblk + 1;
      if (seq && lblk < last_lblk)
        read_ahead(fs, &in, ino, lblk + 1,
                   (uint32_t)(last_lblk - lblk < EXT2_RA_BLOCKS ? last_lblk - lblk
                                                                : EXT2_RA_BLOCKS));
    }
    done += n;
  }
  return (int64_t)done;
}

static void note_size(struct ext2_fs *fs, uint64_t size) {
  if (size > 0x7FFFFFFFull &&
      !(fs->feat_ro & EXT2_FEATURE_RO_COMPAT_LARGE_FILE)) {
    fs->feat_ro |= EXT2_FEATURE_RO_COMPAT_LARGE_FILE;
    fs->sb_dirty = 1;
  }
}

int64_t ext2_write(struct ext2_fs *fs, uint32_t ino, uint64_t off,
                   const void *buf, uint64_t len) {
  if (fs->ro) return -EROFS;
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  if (in.dtime != 0 || (in.links == 0 && !is_open(fs, ino))) return -ENOENT;
  if (S_ISDIR_(in.mode)) return -EISDIR;
  if (!S_ISREG_(in.mode)) return -EINVAL;
  if (len == 0) return 0;
  uint64_t maxsz = max_file_size(fs, &in);
  if (off >= maxsz) return -EFBIG;
  if (len > maxsz - off) len = maxsz - off;
  int idirty = 0;
  if (off > in.size) {
    err = zero_tail(fs, &in, ino, in.size);
    if (err) return err;
  }
  const uint8_t *src = (const uint8_t *)buf;
  uint64_t done = 0;
  int rc = 0;
  while (done < len) {
    uint64_t pos = off + done;
    uint64_t lblk = pos >> fs->log_bs;
    uint32_t boff = (uint32_t)(pos & (fs->bs - 1));
    uint64_t n = fs->bs - boff;
    if (n > len - done) n = len - done;
    uint64_t pblk;
    int fresh;
    rc = bmap(fs, &in, ino, lblk, 1, &pblk, &fresh, &idirty);
    if (rc) break;
    {
      int how = (boff == 0 && n == fs->bs) ? BG_NOREAD
                                           : (fresh ? BG_ZERO : BG_READ);
      struct ext2_cbuf *c = bget(fs, pblk, how, &rc);
      if (!c) break;
      bmod(fs, c, K_DATA, 0);
      memcpy(c->data + boff, src + done, (size_t)n);
      brelse(c);
    }
    done += n;
  }
  if (off + done > in.size) {
    in.size = off + done;
    note_size(fs, in.size);
  }
  if (done) {
    uint32_t t = e2_now(fs);
    in.mtime = in.ctime = t;
    idirty = 1;
  }
  if (idirty) {
    int r = iwrite(fs, ino, &in);
    if (r && !rc) rc = r;
  }
  if (done) return (int64_t)done;
  return rc ? rc : 0;
}

int ext2_truncate(struct ext2_fs *fs, uint32_t ino, uint64_t size) {
  if (fs->ro) return -EROFS;
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  if (in.dtime != 0 || (in.links == 0 && !is_open(fs, ino))) return -ENOENT;
  if (S_ISDIR_(in.mode)) return -EISDIR;
  if (!S_ISREG_(in.mode)) return -EINVAL;
  if (size > max_file_size(fs, &in)) return -EFBIG;
  int rc = 0;
  if (size < in.size) {
    uint64_t cut = (size + fs->bs - 1) >> fs->log_bs;
    rc = trunc_blocks(fs, &in, ino, cut);
    int r = zero_tail(fs, &in, ino, size);
    if (r && !rc) rc = r;
  } else if (size > in.size) {
    rc = zero_tail(fs, &in, ino, in.size);
  }
  in.size = size;
  note_size(fs, size);
  in.mtime = in.ctime = e2_now(fs);
  int r = iwrite(fs, ino, &in);
  return rc ? rc : r;
}

/* ======================================================================== */
/* 6. directories (with ext4_dir_entry_tail CRC32C)                         */
/* ======================================================================== */

struct dent {
  uint32_t ino;
  uint32_t rec_len;
  uint32_t name_len;
  uint32_t type;
  const uint8_t *name;
};

static int dent_at(struct ext2_fs *fs, const uint8_t *blk, uint32_t off,
                   struct dent *d) {
  if (off + 8 > fs->bs) return corrupt(fs);
  const uint8_t *p = blk + off;
  d->ino = rd32(p);
  d->rec_len = rd16(p + 4);
  d->name_len = p[6];
  if (fs->filetype) {
    d->type = p[7];
  } else {
    d->type = EXT2_FT_UNKNOWN;
    if (p[7] != 0 && d->ino) return corrupt(fs);
  }
  d->name = p + 8;
  if (d->rec_len < 8 || (d->rec_len & 3) || off + d->rec_len > fs->bs)
    return corrupt(fs);
  if (d->ino) {
    if (d->name_len == 0 || 8 + d->name_len > d->rec_len ||
        d->ino > fs->inodes_count)
      return corrupt(fs);
  }
  return 0;
}

static uint32_t dent_need(uint32_t name_len) { return (8 + name_len + 3) & ~3u; }

static void dent_put(struct ext2_fs *fs, uint8_t *p, uint32_t ino,
                     uint32_t rec_len, const char *name, int len,
                     uint8_t ftype) {
  wr32(p, ino);
  wr16(p + 4, rec_len);
  p[6] = (uint8_t)len;
  p[7] = fs->filetype ? ftype : 0;
  for (int i = 0; i < len; i++) p[8 + i] = (uint8_t)name[i];
}

static int dir_has_tail(const struct ext2_fs *fs, const uint8_t *blk) {
  const uint8_t *t = blk + fs->bs - 12u;
  return rd32(t + 0) == 0u && rd16(t + 4) == 12u && t[6] == 0u &&
         t[7] == EXT4_FT_DIR_CSUM;
}

static void dir_tail_csum_set(const struct ext2_fs *fs, uint32_t dino,
                              uint32_t gen, uint8_t *blk) {
  if (!fs->has_csum) return;
  uint8_t *t = blk + fs->bs - 12u;
  wr32(t + 0, 0u);
  wr16(t + 4, 12u);
  t[6] = 0u;
  t[7] = EXT4_FT_DIR_CSUM;
  uint8_t le[8];
  wr32(le + 0, dino);
  wr32(le + 4, gen);
  uint32_t crc = ext4_crc32c(fs->csum_seed, le, 8);
  crc = ext4_crc32c(crc, blk, fs->bs - 12u);
  wr32(t + 8, crc);
}

struct dloc {
  uint32_t ino, type;
  uint64_t pblk;
  uint32_t off;
  int64_t prev;
};

static int name_eq(const struct dent *d, const char *name, int len) {
  if ((int)d->name_len != len) return 0;
  for (int i = 0; i < len; i++)
    if (d->name[i] != (uint8_t)name[i]) return 0;
  return 1;
}

static int dir_find(struct ext2_fs *fs, uint32_t dino, const struct e2i *din,
                    const char *name, int len, struct dloc *loc) {
  uint64_t nblk = din->size >> fs->log_bs;
  struct e2i tmp = *din;
  for (uint64_t lb = 0; lb < nblk; lb++) {
    uint64_t pblk;
    int fresh, idirty = 0;
    int err = bmap(fs, &tmp, dino, lb, 0, &pblk, &fresh, &idirty);
    if (err) return err;
    if (!pblk) continue;
    struct ext2_cbuf *c = bget(fs, pblk, BG_READ, &err);
    if (!c) return err;
    int64_t prev = -1;
    for (uint32_t off = 0; off < fs->bs;) {
      struct dent d;
      err = dent_at(fs, c->data, off, &d);
      if (err) {
        brelse(c);
        return err;
      }
      if (d.ino && name_eq(&d, name, len)) {
        loc->ino = d.ino;
        loc->type = d.type;
        loc->pblk = pblk;
        loc->off = off;
        loc->prev = prev;
        brelse(c);
        return 0;
      }
      prev = off;
      off += d.rec_len;
    }
    brelse(c);
  }
  return -ENOENT;
}

static int dir_inode(struct ext2_fs *fs, uint32_t dino, struct e2i *din) {
  int err = iread(fs, dino, din);
  if (err) return err;
  if (!S_ISDIR_(din->mode)) return -ENOTDIR;
  return 0;
}

/* Clear EXT2_INDEX_FL before mutating a directory; on METADATA_CSUM fs,
 * ensure every block in the directory (notably block 0, the former dx_root)
 * ends with a valid 12-byte ext4_dir_entry_tail. */
static int dir_linearize(struct ext2_fs *fs, uint32_t dino, struct e2i *din) {
  if (!(din->flags & EXT2_INDEX_FL)) return 0;
  din->flags &= ~(uint32_t)EXT2_INDEX_FL;
  if (!fs->has_csum) return 0;

  uint64_t nblk = din->size >> fs->log_bs;
  for (uint64_t lb = 0; lb < nblk; lb++) {
    uint64_t pblk = 0;
    int fresh = 0, idirty = 0;
    int err = bmap(fs, din, dino, lb, 0, &pblk, &fresh, &idirty);
    if (err) return err;
    if (!pblk) continue;
    struct ext2_cbuf *c = bget(fs, pblk, BG_READ, &err);
    if (!c) return err;
    if (!dir_has_tail(fs, c->data)) {
      uint32_t last_off = 0;
      struct dent last_d;
      memset(&last_d, 0, sizeof last_d);
      for (uint32_t off = 0; off < fs->bs;) {
        err = dent_at(fs, c->data, off, &last_d);
        if (err) {
          brelse(c);
          return err;
        }
        last_off = off;
        off += last_d.rec_len;
      }
      uint32_t used = last_d.ino ? dent_need(last_d.name_len) : 8u;
      if (last_off + used > fs->bs - 12u || last_d.rec_len < 12u) {
        brelse(c);
        return corrupt(fs);
      }
      bmod(fs, c, K_OTHER, 0);
      wr16(c->data + last_off + 4u, last_d.rec_len - 12u);
      dir_tail_csum_set(fs, dino, din->generation, c->data);
    }
    brelse(c);
  }
  return 0;
}

static void dir_touch(struct ext2_fs *fs, struct e2i *din) {
  din->flags &= ~(uint32_t)EXT2_INDEX_FL;
  din->mtime = din->ctime = e2_now(fs);
}

static int dir_add(struct ext2_fs *fs, uint32_t dino, const char *name,
                   int len, uint32_t ino, uint8_t ftype) {
  struct e2i din;
  int err = dir_inode(fs, dino, &din);
  if (err) return err;
  err = dir_linearize(fs, dino, &din);
  if (err) return err;

  uint32_t need = dent_need((uint32_t)len);
  uint64_t nblk = din.size >> fs->log_bs;
  uint32_t dir_limit = fs->has_csum ? (fs->bs - 12u) : fs->bs;
  int idirty = 0;

  for (uint64_t lb = 0; lb < nblk; lb++) {
    uint64_t pblk;
    int fresh;
    err = bmap(fs, &din, dino, lb, 0, &pblk, &fresh, &idirty);
    if (err) return err;
    if (!pblk) continue;
    struct ext2_cbuf *c = bget(fs, pblk, BG_READ, &err);
    if (!c) return err;
    for (uint32_t off = 0; off < dir_limit;) {
      struct dent d;
      err = dent_at(fs, c->data, off, &d);
      if (err) {
        brelse(c);
        return err;
      }
      uint32_t avail =
          (off + d.rec_len > dir_limit) ? (dir_limit - off) : d.rec_len;
      uint32_t used = d.ino ? dent_need(d.name_len) : 0;
      if (avail >= used + need) {
        bmod(fs, c, K_OTHER, 0);
        if (d.ino) {
          wr16(c->data + off + 4, used);
          dent_put(fs, c->data + off + used, ino, avail - used, name, len,
                   ftype);
        } else {
          dent_put(fs, c->data + off, ino, avail, name, len, ftype);
        }
        dir_tail_csum_set(fs, dino, din.generation, c->data);
        brelse(c);
        dir_touch(fs, &din);
        return iwrite(fs, dino, &din);
      }
      off += d.rec_len;
    }
    brelse(c);
  }

  if ((din.size >> fs->log_bs) >= 0xFFFFFFFFull) return -EFBIG;
  uint64_t pblk;
  int fresh;
  err = bmap(fs, &din, dino, nblk, 1, &pblk, &fresh, &idirty);
  if (err) {
    if (idirty) (void)iwrite(fs, dino, &din);
    return err;
  }
  struct ext2_cbuf *c = bget(fs, pblk, BG_ZERO, &err);
  if (!c) return err;
  bmod(fs, c, K_OTHER, 0);
  dent_put(fs, c->data, ino, dir_limit, name, len, ftype);
  dir_tail_csum_set(fs, dino, din.generation, c->data);
  brelse(c);
  din.size += fs->bs;
  dir_touch(fs, &din);
  return iwrite(fs, dino, &din);
}

static int dir_remove(struct ext2_fs *fs, uint32_t dino,
                      const struct dloc *loc) {
  struct e2i din;
  int err = dir_inode(fs, dino, &din);
  if (err) return err;
  err = dir_linearize(fs, dino, &din);
  if (err) return err;

  struct ext2_cbuf *c = bget(fs, loc->pblk, BG_READ, &err);
  if (!c) return err;
  struct dent d;
  err = dent_at(fs, c->data, loc->off, &d);
  if (err) {
    brelse(c);
    return err;
  }
  bmod(fs, c, K_OTHER, 0);
  if (loc->prev >= 0) {
    uint8_t *pp = c->data + loc->prev;
    wr16(pp + 4, rd16(pp + 4) + d.rec_len);
  } else {
    wr32(c->data + loc->off, 0);
  }
  dir_tail_csum_set(fs, dino, din.generation, c->data);
  brelse(c);
  dir_touch(fs, &din);
  return iwrite(fs, dino, &din);
}

static int dir_retarget(struct ext2_fs *fs, uint32_t dino,
                        const struct dloc *loc, uint32_t ino, uint8_t ftype) {
  struct e2i din;
  int err = dir_inode(fs, dino, &din);
  if (err) return err;
  err = dir_linearize(fs, dino, &din);
  if (err) return err;

  struct ext2_cbuf *c = bget(fs, loc->pblk, BG_READ, &err);
  if (!c) return err;
  bmod(fs, c, K_OTHER, 0);
  wr32(c->data + loc->off, ino);
  if (fs->filetype) c->data[loc->off + 7] = ftype;
  dir_tail_csum_set(fs, dino, din.generation, c->data);
  brelse(c);
  dir_touch(fs, &din);
  return iwrite(fs, dino, &din);
}

static int dir_is_empty(struct ext2_fs *fs, uint32_t dino) {
  struct e2i din;
  int err = dir_inode(fs, dino, &din);
  if (err) return err;
  uint64_t nblk = din.size >> fs->log_bs;
  for (uint64_t lb = 0; lb < nblk; lb++) {
    uint64_t pblk;
    int fresh, idirty = 0;
    err = bmap(fs, &din, dino, lb, 0, &pblk, &fresh, &idirty);
    if (err) return err;
    if (!pblk) continue;
    struct ext2_cbuf *c = bget(fs, pblk, BG_READ, &err);
    if (!c) return err;
    for (uint32_t off = 0; off < fs->bs;) {
      struct dent d;
      err = dent_at(fs, c->data, off, &d);
      if (err) {
        brelse(c);
        return err;
      }
      if (d.ino && !name_eq(&d, ".", 1) && !name_eq(&d, "..", 2)) {
        brelse(c);
        return 0;
      }
      off += d.rec_len;
    }
    brelse(c);
  }
  return 1;
}

int ext2_lookup(struct ext2_fs *fs, uint32_t dir, const char *name, int len,
                uint32_t *ino) {
  if (len <= 0) return -ENOENT;
  if (len > EXT2_NAME_MAX) return -ENAMETOOLONG;
  struct e2i din;
  int err = dir_inode(fs, dir, &din);
  if (err) return err;
  struct dloc loc;
  err = dir_find(fs, dir, &din, name, len, &loc);
  if (err) return err;
  *ino = loc.ino;
  return 0;
}

int ext2_readdir(struct ext2_fs *fs, uint32_t dir, uint64_t *pos,
                 uint32_t *ino, uint8_t *ftype, char *name, int *name_len) {
  struct e2i din;
  int err = dir_inode(fs, dir, &din);
  if (err) return err;
  uint64_t nblk = din.size >> fs->log_bs;
  for (;;) {
    uint64_t lb = *pos >> fs->log_bs;
    uint32_t want = (uint32_t)(*pos & (fs->bs - 1));
    if (lb >= nblk) return 0;
    uint64_t pblk;
    int fresh, idirty = 0;
    err = bmap(fs, &din, dir, lb, 0, &pblk, &fresh, &idirty);
    if (err) return err;
    if (pblk) {
      struct ext2_cbuf *c = bget(fs, pblk, BG_READ, &err);
      if (!c) return err;
      for (uint32_t off = 0; off < fs->bs;) {
        struct dent d;
        err = dent_at(fs, c->data, off, &d);
        if (err) {
          brelse(c);
          return err;
        }
        if (off >= want && d.ino) {
          *ino = d.ino;
          for (uint32_t i = 0; i < d.name_len; i++) name[i] = (char)d.name[i];
          name[d.name_len] = '\0';
          *name_len = (int)d.name_len;
          uint8_t t = (uint8_t)d.type;
          brelse(c);
          if (!fs->filetype || t == EXT2_FT_UNKNOWN || t > EXT2_FT_SYMLINK) {
            struct e2i ci;
            t = (iread(fs, *ino, &ci) == 0) ? mode_to_ft(ci.mode)
                                            : EXT2_FT_UNKNOWN;
          }
          *ftype = t;
          *pos = (lb << fs->log_bs) + off + d.rec_len;
          return 1;
        }
        off += d.rec_len;
      }
      brelse(c);
    }
    *pos = (lb + 1) << fs->log_bs;
  }
}

/* ======================================================================== */
/* 7. namespace operations                                                  */
/* ======================================================================== */

static int name_check(const char *name, int len) {
  if (len <= 0) return -ENOENT;
  if (len > EXT2_NAME_MAX) return -ENAMETOOLONG;
  for (int i = 0; i < len; i++)
    if (name[i] == '/' || name[i] == '\0') return -EINVAL;
  if ((len == 1 && name[0] == '.') ||
      (len == 2 && name[0] == '.' && name[1] == '.'))
    return -EEXIST;
  return 0;
}

static int create_prep(struct ext2_fs *fs, uint32_t dir, const char *name,
                       int len) {
  if (fs->ro) return -EROFS;
  int err = name_check(name, len);
  if (err) return err;
  struct e2i din;
  err = dir_inode(fs, dir, &din);
  if (err) return err;
  if (din.links == 0) return -ENOENT;
  struct dloc loc;
  err = dir_find(fs, dir, &din, name, len, &loc);
  if (err == 0) return -EEXIST;
  if (err != -ENOENT) return err;
  return 0;
}

static int new_inode(struct ext2_fs *fs, uint32_t dir, uint32_t mode,
                     uint32_t *ino, struct e2i *in) {
  int err = ialloc(fs, ino_group(fs, dir), S_ISDIR_(mode), ino);
  if (err) return err;
  err = izero(fs, *ino);
  if (err) return err;
  memset(in, 0, sizeof *in);
  in->mode = mode;
  in->links = 1;
  uint32_t t = e2_now(fs);
  in->atime = in->ctime = in->mtime = in->crtime = t;
  in->generation = 1u;
  if (fs->inode_size >= 160u) {
    uint32_t eis = fs->want_extra_isize ? fs->want_extra_isize : 32u;
    if (128u + eis > fs->inode_size) eis = fs->inode_size - 128u;
    in->extra_isize = (uint16_t)eis;
  }
  if ((fs->feat_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) &&
      (S_ISREG_(mode) || S_ISDIR_(mode))) {
    in->flags |= EXT4_EXTENTS_FL;
    ext_init_root(in);
  }
  return 0;
}

int ext2_create(struct ext2_fs *fs, uint32_t dir, const char *name, int len,
                uint16_t perm, uint32_t *ino) {
  return ext2_mknod(fs, dir, name, len, EXT2_S_IFREG | (perm & 07777), ino);
}

int ext2_mknod(struct ext2_fs *fs, uint32_t dir, const char *name, int len,
               uint16_t mode, uint32_t *ino) {
  uint16_t fmt = mode & EXT2_S_IFMT;
  if (fmt != EXT2_S_IFREG && fmt != EXT2_S_IFIFO && fmt != EXT2_S_IFSOCK)
    return -EPERM;
  int err = create_prep(fs, dir, name, len);
  if (err) return err;
  struct e2i in;
  err = new_inode(fs, dir, fmt | (mode & 07777), ino, &in);
  if (err) return err;
  err = iwrite(fs, *ino, &in);
  if (!err) err = dir_add(fs, dir, name, len, *ino, mode_to_ft(fmt));
  if (err) {
    (void)inode_delete(fs, *ino);
    return err;
  }
  return 0;
}

int ext2_mkdir(struct ext2_fs *fs, uint32_t dir, const char *name, int len,
               uint16_t perm, uint32_t *ino) {
  int err = create_prep(fs, dir, name, len);
  if (err) return err;
  struct e2i pin;
  err = dir_inode(fs, dir, &pin);
  if (err) return err;
  int dir_nlink = (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_DIR_NLINK) != 0;
  if (!dir_nlink && pin.links >= 65000u) return -EMLINK;
  struct e2i in;
  err = new_inode(fs, dir, EXT2_S_IFDIR | (perm & 07777), ino, &in);
  if (err) return err;

  uint64_t blk = 0;
  int fresh = 0, idirty = 0;
  err = bmap(fs, &in, *ino, 0, 1, &blk, &fresh, &idirty);
  if (err) {
    (void)ifree_bitmap(fs, *ino, 1);
    return err;
  }
  struct ext2_cbuf *c = bget(fs, blk, BG_ZERO, &err);
  if (!c) {
    (void)trunc_blocks(fs, &in, *ino, 0);
    (void)ifree_bitmap(fs, *ino, 1);
    return err;
  }
  uint32_t dotdot_rec = fs->has_csum ? (fs->bs - 24u) : (fs->bs - 12u);
  bmod(fs, c, K_OTHER, 0);
  dent_put(fs, c->data, *ino, 12, ".", 1, EXT2_FT_DIR);
  dent_put(fs, c->data + 12, dir, dotdot_rec, "..", 2, EXT2_FT_DIR);
  dir_tail_csum_set(fs, *ino, in.generation, c->data);
  brelse(c);

  in.links = 2;
  in.size = fs->bs;
  err = iwrite(fs, *ino, &in);
  if (!err) err = dir_add(fs, dir, name, len, *ino, EXT2_FT_DIR);
  if (err) {
    in.links = 0;
    (void)iwrite(fs, *ino, &in);
    (void)inode_delete(fs, *ino);
    return err;
  }
  err = dir_inode(fs, dir, &pin);
  if (err) return err;
  if (pin.links >= 65000u && dir_nlink)
    pin.links = 1u;
  else if (!(dir_nlink && pin.links == 1u))
    pin.links++;
  err = iwrite(fs, dir, &pin);
  if (!err && !fs->in_commit) err = ext2_commit(fs);
  return err;
}

int ext2_symlink(struct ext2_fs *fs, uint32_t dir, const char *name, int len,
                 const char *target, int tlen, uint32_t *ino) {
  if (tlen <= 0) return -ENOENT;
  if (tlen > EXT2_SYMLINK_MAX || (uint32_t)tlen >= fs->bs) return -ENAMETOOLONG;
  int err = create_prep(fs, dir, name, len);
  if (err) return err;
  struct e2i in;
  err = new_inode(fs, dir, EXT2_S_IFLNK | 0777, ino, &in);
  if (err) return err;
  in.size = (uint64_t)tlen;
  if (tlen < 60) {
    uint8_t raw[60];
    memset(raw, 0, sizeof raw);
    for (int i = 0; i < tlen; i++) raw[i] = (uint8_t)target[i];
    for (int i = 0; i < 15; i++) in.block[i] = rd32(raw + 4 * i);
  } else {
    if (fs->feat_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) {
      in.flags |= EXT4_EXTENTS_FL;
      ext_init_root(&in);
    }
    uint64_t blk = 0;
    int fresh = 0, idirty = 0;
    err = bmap(fs, &in, *ino, 0, 1, &blk, &fresh, &idirty);
    if (err) {
      (void)ifree_bitmap(fs, *ino, 0);
      return err;
    }
    struct ext2_cbuf *c = bget(fs, blk, BG_ZERO, &err);
    if (!c) {
      (void)trunc_blocks(fs, &in, *ino, 0);
      (void)ifree_bitmap(fs, *ino, 0);
      return err;
    }
    for (int i = 0; i < tlen; i++) c->data[i] = (uint8_t)target[i];
    bmod(fs, c, K_DATA, 0);
    brelse(c);
  }
  err = iwrite(fs, *ino, &in);
  if (!err) err = dir_add(fs, dir, name, len, *ino, EXT2_FT_SYMLINK);
  if (err) {
    in.links = 0;
    (void)iwrite(fs, *ino, &in);
    (void)inode_delete(fs, *ino);
    return err;
  }
  return 0;
}

int ext2_readlink(struct ext2_fs *fs, uint32_t ino, char *buf, int cap) {
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  if (!S_ISLNK_(in.mode)) return -EINVAL;
  if (in.size == 0 || in.size > EXT2_SYMLINK_MAX || in.size >= fs->bs)
    return corrupt(fs);
  int n = (int)in.size;
  if (fast_symlink(fs, &in)) {
    if (n >= 60) return corrupt(fs);
    uint8_t raw[60];
    for (int i = 0; i < 15; i++) wr32(raw + 4 * i, in.block[i]);
    if (n > cap) n = cap;
    for (int i = 0; i < n; i++) buf[i] = (char)raw[i];
    return n;
  }
  uint64_t pblk;
  int fresh, idirty = 0;
  err = bmap(fs, &in, ino, 0, 0, &pblk, &fresh, &idirty);
  if (err) return err;
  if (!pblk) return corrupt(fs);
  struct ext2_cbuf *c = bget(fs, pblk, BG_READ, &err);
  if (!c) return err;
  if (n > cap) n = cap;
  for (int i = 0; i < n; i++) buf[i] = (char)c->data[i];
  brelse(c);
  return n;
}

int ext2_link(struct ext2_fs *fs, uint32_t ino, uint32_t dir, const char *name,
              int len) {
  int err = create_prep(fs, dir, name, len);
  if (err) return err;
  struct e2i in;
  err = iread(fs, ino, &in);
  if (err) return err;
  if (S_ISDIR_(in.mode)) return -EPERM;
  if (in.links == 0) return -ENOENT;
  if (in.links >= 65000) return -EMLINK;
  err = dir_add(fs, dir, name, len, ino, mode_to_ft(in.mode));
  if (err) return err;
  err = iread(fs, ino, &in);
  if (err) return err;
  in.links++;
  in.ctime = e2_now(fs);
  return iwrite(fs, ino, &in);
}

static int drop_link(struct ext2_fs *fs, uint32_t ino, int is_dir) {
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  if (is_dir)
    in.links = 0;
  else if (in.links > 0)
    in.links--;
  in.ctime = e2_now(fs);
  err = iwrite(fs, ino, &in);
  if (err) return err;
  return maybe_delete(fs, ino);
}

static int adjust_links(struct ext2_fs *fs, uint32_t ino, int delta) {
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  int dir_nlink = (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_DIR_NLINK) != 0;
  if (S_ISDIR_(in.mode) && dir_nlink) {
    if (in.links == 1u && delta != 0) {
      in.ctime = e2_now(fs);
      return iwrite(fs, ino, &in);
    }
    if (delta > 0 && in.links + (uint32_t)delta >= 65000u) {
      in.links = 1u;
      in.ctime = e2_now(fs);
      return iwrite(fs, ino, &in);
    }
  }
  int v = (int)in.links + delta;
  in.links = v < 0 ? 0 : (uint32_t)v;
  in.ctime = e2_now(fs);
  return iwrite(fs, ino, &in);
}

int ext2_unlink(struct ext2_fs *fs, uint32_t dir, const char *name, int len) {
  if (fs->ro) return -EROFS;
  if (len <= 0) return -ENOENT;
  if (len > EXT2_NAME_MAX) return -ENAMETOOLONG;
  struct e2i din;
  int err = dir_inode(fs, dir, &din);
  if (err) return err;
  struct dloc loc;
  err = dir_find(fs, dir, &din, name, len, &loc);
  if (err) return err;
  struct e2i in;
  err = iread(fs, loc.ino, &in);
  if (err) return err;
  if (S_ISDIR_(in.mode)) return -EISDIR;
  err = dir_remove(fs, dir, &loc);
  if (err) return err;
  return drop_link(fs, loc.ino, 0);
}

int ext2_rmdir(struct ext2_fs *fs, uint32_t dir, const char *name, int len) {
  if (fs->ro) return -EROFS;
  if (len == 1 && name[0] == '.') return -EINVAL;
  if (len == 2 && name[0] == '.' && name[1] == '.') return -ENOTEMPTY;
  if (len <= 0) return -ENOENT;
  if (len > EXT2_NAME_MAX) return -ENAMETOOLONG;
  struct e2i din;
  int err = dir_inode(fs, dir, &din);
  if (err) return err;
  struct dloc loc;
  err = dir_find(fs, dir, &din, name, len, &loc);
  if (err) return err;
  struct e2i in;
  err = iread(fs, loc.ino, &in);
  if (err) return err;
  if (!S_ISDIR_(in.mode)) return -ENOTDIR;
  if (loc.ino == EXT2_ROOT_INO) return -EBUSY;
  int e = dir_is_empty(fs, loc.ino);
  if (e < 0) return e;
  if (!e) return -ENOTEMPTY;
  err = dir_remove(fs, dir, &loc);
  if (err) return err;
  err = adjust_links(fs, dir, -1);
  if (err) return err;
  return drop_link(fs, loc.ino, 1);
}

static int is_ancestor(struct ext2_fs *fs, uint32_t anc, uint32_t start) {
  uint32_t cur = start;
  for (int steps = 0; steps < 4096; steps++) {
    if (cur == anc) return 1;
    if (cur == EXT2_ROOT_INO) return 0;
    uint32_t up;
    int err = ext2_lookup(fs, cur, "..", 2, &up);
    if (err) return err;
    if (up == cur) return 0;
    cur = up;
  }
  return corrupt(fs);
}

static int set_dotdot(struct ext2_fs *fs, uint32_t dino, uint32_t parent) {
  struct e2i din;
  int err = dir_inode(fs, dino, &din);
  if (err) return err;
  err = dir_linearize(fs, dino, &din);
  if (err) return err;
  struct dloc loc;
  err = dir_find(fs, dino, &din, "..", 2, &loc);
  if (err) return err == -ENOENT ? corrupt(fs) : err;
  int err2;
  struct ext2_cbuf *c = bget(fs, loc.pblk, BG_READ, &err2);
  if (!c) return err2;
  bmod(fs, c, K_OTHER, 0);
  wr32(c->data + loc.off, parent);
  dir_tail_csum_set(fs, dino, din.generation, c->data);
  brelse(c);
  return 0;
}

int ext2_rename(struct ext2_fs *fs, uint32_t odir, const char *oname, int olen,
                uint32_t ndir, const char *nname, int nlen) {
  if (fs->ro) return -EROFS;
  if (olen <= 0 || nlen <= 0) return -ENOENT;
  if (olen > EXT2_NAME_MAX || nlen > EXT2_NAME_MAX) return -ENAMETOOLONG;
  if ((olen == 1 && oname[0] == '.') ||
      (olen == 2 && oname[0] == '.' && oname[1] == '.'))
    return -EINVAL;
  int err = name_check(nname, nlen);
  if (err) return err == -EEXIST ? -EINVAL : err;
  struct e2i od, nd;
  err = dir_inode(fs, odir, &od);
  if (err) return err;
  err = dir_inode(fs, ndir, &nd);
  if (err) return err;
  if (nd.links == 0) return -ENOENT;
  struct dloc oloc;
  err = dir_find(fs, odir, &od, oname, olen, &oloc);
  if (err) return err;
  uint32_t oino = oloc.ino;
  struct e2i oi;
  err = iread(fs, oino, &oi);
  if (err) return err;
  int odir_is = S_ISDIR_(oi.mode);
  uint8_t oft = mode_to_ft(oi.mode);
  if (odir_is && odir != ndir) {
    int a = is_ancestor(fs, oino, ndir);
    if (a < 0) return a;
    if (a) return -EINVAL;
  }
  struct dloc nloc;
  err = dir_find(fs, ndir, &nd, nname, nlen, &nloc);
  int replaced_dir = 0;
  uint32_t victim = 0;
  if (err == 0) {
    if (nloc.ino == oino) return 0;
    struct e2i ni;
    err = iread(fs, nloc.ino, &ni);
    if (err) return err;
    if (odir_is) {
      if (!S_ISDIR_(ni.mode)) return -ENOTDIR;
      int e = dir_is_empty(fs, nloc.ino);
      if (e < 0) return e;
      if (!e) return -ENOTEMPTY;
      replaced_dir = 1;
    } else if (S_ISDIR_(ni.mode)) {
      return -EISDIR;
    }
    victim = nloc.ino;
    err = dir_retarget(fs, ndir, &nloc, oino, oft);
    if (err) return err;
  } else if (err == -ENOENT) {
    int dir_nlink = (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_DIR_NLINK) != 0;
    if (odir_is && odir != ndir && !dir_nlink && nd.links >= 65000u)
      return -EMLINK;
    err = dir_add(fs, ndir, nname, nlen, oino, oft);
    if (err) return err;
  } else {
    return err;
  }
  err = dir_inode(fs, odir, &od);
  if (err) return err;
  err = dir_find(fs, odir, &od, oname, olen, &oloc);
  if (err) return err == -ENOENT ? corrupt(fs) : err;
  err = dir_remove(fs, odir, &oloc);
  if (err) return err;
  if (odir_is && odir != ndir) {
    err = set_dotdot(fs, oino, ndir);
    if (err) return err;
    err = adjust_links(fs, odir, -1);
    if (err) return err;
    if (!replaced_dir) {
      err = adjust_links(fs, ndir, +1);
      if (err) return err;
    }
  } else if (replaced_dir) {
    err = adjust_links(fs, ndir, -1);
    if (err) return err;
  }
  err = adjust_links(fs, oino, 0);
  if (err) return err;
  if (victim) return drop_link(fs, victim, replaced_dir);
  return 0;
}

int ext2_stat(struct ext2_fs *fs, uint32_t ino, struct ext2_stat *st) {
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  st->ino = ino;
  st->mode = (uint16_t)in.mode;
  st->nlink = (uint16_t)in.links;
  st->uid = in.uid;
  st->gid = in.gid;
  st->size = in.size;
  st->blocks = in.blocks;
  st->atime = in.atime;
  st->mtime = in.mtime;
  st->ctime = in.ctime;
  st->blksize = fs->bs;
  return 0;
}

static uint32_t clamp_time(int64_t t) {
  if (t > 0x7FFFFFFFLL) t = 0x7FFFFFFFLL;
  if (t < -0x80000000LL) t = -0x80000000LL;
  return (uint32_t)(int32_t)t;
}

int ext2_setattr(struct ext2_fs *fs, uint32_t ino, const struct ext2_attr *a) {
  if (!a) return -EINVAL;
  if (a->valid == 0) return 0;
  if (fs->ro) return -EROFS;
  struct e2i in;
  int err = iread(fs, ino, &in);
  if (err) return err;
  uint32_t now = e2_now(fs);
  if (a->valid & EXT2_ATTR_MODE)
    in.mode = (in.mode & EXT2_S_IFMT) | (a->mode & 07777);
  if (a->valid & (EXT2_ATTR_UID | EXT2_ATTR_GID)) {
    if (a->valid & EXT2_ATTR_UID) in.uid = a->uid;
    if (a->valid & EXT2_ATTR_GID) in.gid = a->gid;
    if (!S_ISDIR_(in.mode)) {
      in.mode &= ~(uint32_t)04000;
      if (in.mode & 00010) in.mode &= ~(uint32_t)02000;
    }
  }
  if (a->valid & EXT2_ATTR_ATIME_NOW) in.atime = now;
  else if (a->valid & EXT2_ATTR_ATIME) in.atime = clamp_time(a->atime);
  if (a->valid & EXT2_ATTR_MTIME_NOW) in.mtime = now;
  else if (a->valid & EXT2_ATTR_MTIME) in.mtime = clamp_time(a->mtime);
  in.ctime = now;
  return iwrite(fs, ino, &in);
}

int ext2_resolve(struct ext2_fs *fs, const char *mnt, const char *abs,
                 int flags, struct ext2_res *res) {
  char path[EXT2_PATH_MAX], tmp[EXT2_PATH_MAX];
  int mlen = e2_strlen(mnt);
  if (e2_canon(abs, path, sizeof path) < 0) return -ENAMETOOLONG;
  for (int hop = 0; hop <= 40; hop++) {
    res->ino = 0;
    res->parent = 0;
    res->mode = 0;
    res->name_len = 0;
    res->name[0] = '\0';
    for (int i = 0, n = e2_strlen(path); i <= n; i++) res->path[i] = path[i];
    if (!e2_under(mnt, path)) return EXT2_EXTERNAL;
    const char *p = path + mlen;
    uint32_t dir = EXT2_ROOT_INO;
    while (*p == '/') p++;
    if (!*p) {
      struct e2i in;
      int err = iread(fs, EXT2_ROOT_INO, &in);
      if (err) return err;
      res->ino = EXT2_ROOT_INO;
      res->parent = EXT2_ROOT_INO;
      res->mode = (uint16_t)in.mode;
      return 0;
    }
    int relinked = 0;
    while (!relinked) {
      const char *comp = p;
      while (*p && *p != '/') p++;
      int clen = (int)(p - comp);
      if (clen > EXT2_NAME_MAX) return -ENAMETOOLONG;
      const char *q = p;
      while (*q == '/') q++;
      int last = (*q == '\0');
      res->parent = dir;
      res->name_len = clen;
      for (int i = 0; i < clen; i++) res->name[i] = comp[i];
      res->name[clen] = '\0';
      uint32_t ino;
      int err = ext2_lookup(fs, dir, comp, clen, &ino);
      if (err == -ENOENT) {
        if (!last) res->parent = 0;
        return -ENOENT;
      }
      if (err) {
        res->parent = 0;
        return err;
      }
      struct e2i in;
      err = iread(fs, ino, &in);
      if (err) return err;
      if (S_ISLNK_(in.mode) && (!last || (flags & EXT2_RES_FOLLOW))) {
        char target[EXT2_PATH_MAX];
        int tl = ext2_readlink(fs, ino, target, sizeof target - 1);
        if (tl < 0) return tl;
        if (tl >= (int)sizeof target - 1) return -ENAMETOOLONG;
        int n = 0;
        if (target[0] != '/') {
          int pre = (int)(comp - path);
          for (int i = 0; i < pre; i++) tmp[n++] = path[i];
          if (n == 0 || tmp[n - 1] != '/') tmp[n++] = '/';
        }
        if (n + tl >= (int)sizeof tmp) return -ENAMETOOLONG;
        for (int i = 0; i < tl; i++) tmp[n++] = target[i];
        int rl = e2_strlen(p);
        if (n + rl + 1 >= (int)sizeof tmp) return -ENAMETOOLONG;
        tmp[n++] = '/';
        for (int i = 0; i <= rl; i++) tmp[n + i] = p[i];
        if (e2_canon(tmp, path, sizeof path) < 0) return -ENAMETOOLONG;
        relinked = 1;
        break;
      }
      if (last) {
        res->ino = ino;
        res->mode = (uint16_t)in.mode;
        return 0;
      }
      if (!S_ISDIR_(in.mode)) {
        res->parent = 0;
        return -ENOTDIR;
      }
      dir = ino;
      p = q;
    }
  }
  return -ELOOP;
}

/* ======================================================================== */
/* 8. mount, umount, flush, statfs, open references, describe               */
/* ======================================================================== */

int ext2_iget(struct ext2_fs *fs, uint32_t ino) {
  int freei = -1;
  for (uint32_t i = 0; i < fs->open_hi; i++) {
    if (fs->open[i].refs && fs->open[i].ino == ino) {
      fs->open[i].refs++;
      return 0;
    }
    if (!fs->open[i].refs && freei < 0) freei = (int)i;
  }
  if (freei < 0) {
    if (fs->open_hi >= EXT2_OPEN_MAX) return -ENFILE;
    freei = (int)fs->open_hi++;
  }
  fs->open[freei].ino = ino;
  fs->open[freei].refs = 1;
  return 0;
}

int ext2_iput(struct ext2_fs *fs, uint32_t ino) {
  for (uint32_t i = 0; i < fs->open_hi; i++) {
    if (fs->open[i].refs && fs->open[i].ino == ino) {
      if (--fs->open[i].refs == 0) {
        fs->open[i].ino = 0;
        while (fs->open_hi && !fs->open[fs->open_hi - 1].refs) fs->open_hi--;
        if (!fs->ro) return maybe_delete(fs, ino);
      }
      return 0;
    }
  }
  return -EINVAL;
}

/* ---- ordered commit (ext2) + JBD2 commit (ext4) ------------------------ */

#define PH_EARLY 1
#define PH_BM 2
#define PH_IT 3
#define PH_META 4
#define PH_GDT 5

#define F_FREED 1
#define F_LINK 2
#define F_DIR 4
#define F_BMFREE 8

#define IMG_CUR 0
#define IMG_BMU 1
#define IMG_H1 2
#define IMG_H2 3
#define IMG_H3 4

static int bytes_differ(const uint8_t *a, const uint8_t *b, uint32_t n) {
  for (uint32_t i = 0; i < n; i++)
    if (a[i] != b[i]) return 1;
  return 0;
}

static int itab_slot_freed(struct ext2_fs *fs, struct ext2_cbuf *ib,
                           uint32_t ino) {
  if (!ib || !ib->pre || ino < 1 || ino > fs->inodes_count) return 0;
  uint32_t bit = (ino - 1) % fs->ipg;
  uint8_t m = (uint8_t)(1u << (bit & 7));
  return (ib->pre[bit >> 3] & m) && !(ib->data[bit >> 3] & m);
}

static struct ext2_cbuf *itab_ibm(struct ext2_fs *fs, struct ext2_cbuf *c) {
  if (c->aux < 1 || c->aux > fs->inodes_count) return 0;
  return bbm_cached(fs, (c->aux - 1) / fs->ipg, 1);
}

static uint8_t itab_flags(struct ext2_fs *fs, struct ext2_cbuf *c) {
  if (!c->pre || c->aux < 1 || c->aux > fs->inodes_count) return 0;
  uint32_t isz = fs->inode_size, per = fs->bs / isz;
  struct ext2_cbuf *ib = itab_ibm(fs, c);
  uint8_t f = 0;
  for (uint32_t k = 0; k < per; k++) {
    const uint8_t *cur = c->data + k * isz, *old = c->pre + k * isz;
    if (!bytes_differ(cur, old, isz)) continue;
    if (itab_slot_freed(fs, ib, c->aux + k)) {
      f |= F_FREED;
      continue;
    }
    if (rd16(old) && rd16(cur + 26) < rd16(old + 26)) f |= F_LINK;
    if (S_ISDIR_(rd16(cur)) || S_ISDIR_(rd16(old))) f |= F_DIR;
  }
  return f;
}

static void make_img(struct ext2_fs *fs, struct ext2_cbuf *c, int img,
                     uint8_t *dst) {
  if (img == IMG_BMU) {
    for (uint32_t i = 0; i < fs->bs; i++)
      dst[i] = (uint8_t)(c->pre[i] | c->data[i]);
    return;
  }
  memcpy(dst, c->data, fs->bs);
  if (img != IMG_H1 && img != IMG_H2 && img != IMG_H3) return;
  uint32_t isz = fs->inode_size, per = fs->bs / isz;
  struct ext2_cbuf *ib = itab_ibm(fs, c);
  for (uint32_t k = 0; k < per; k++) {
    uint8_t *d = dst + k * isz;
    const uint8_t *old = c->pre + k * isz;
    if (itab_slot_freed(fs, ib, c->aux + k)) {
      if (img != IMG_H3) memcpy(d, old, isz);
      continue;
    }
    if (img == IMG_H1 && (S_ISDIR_(rd16(d)) || S_ISDIR_(rd16(old)))) {
      memcpy(d, old, isz);
      continue;
    }
    if (rd16(old) && rd16(d + 26) < rd16(old + 26)) {
      wr16(d + 26, rd16(old + 26));
      inode_csum_set(fs, c->aux + k, d);
    }
  }
}

static int write_imgs(struct ext2_fs *fs, const uint32_t *v, const uint8_t *img,
                      uint32_t n) {
  void *bufs[EXT2_RUN_MAX];
  uint32_t i = 0;
  while (i < n) {
    struct ext2_cbuf *c0 = &fs->cache[v[i]];
    uint32_t k = 0, sc = 0;
    while (i + k < n && k < EXT2_RUN_MAX) {
      struct ext2_cbuf *c = &fs->cache[v[i + k]];
      if (c->blk != c0->blk + k) break;
      if (img[i + k] != IMG_CUR && c->pre) {
        if (sc == fs->nscratch) {
          uint8_t *b = (uint8_t *)fs->alloc_buf(4096);
          if (!b) break;
          fs->scratch[fs->nscratch++] = b;
        }
        make_img(fs, c, img[i + k], fs->scratch[sc]);
        bufs[k] = fs->scratch[sc++];
      } else {
        bufs[k] = c->data;
      }
      k++;
    }
    if (k == 0) return -EIO;
    if (dev_run(fs, c0->blk, bufs, k, 1) != 0) return -EIO;
    i += k;
  }
  return 0;
}

static int pass_img(const struct ext2_cbuf *c, int pass) {
  uint8_t f = c->two;
  int held = (f & (F_FREED | F_LINK)) != 0;
  switch (pass) {
  case 1: return c->ph == PH_EARLY ? IMG_CUR : -1;
  case 2:
    if (c->ph != PH_BM) return -1;
    return (f & F_BMFREE) ? IMG_BMU : IMG_CUR;
  case 3:
    if (c->ph != PH_IT) return -1;
    return (f & F_DIR) ? IMG_H1 : held ? IMG_H2 : IMG_CUR;
  case 4:
    if (c->ph != PH_IT || !(f & F_DIR)) return -1;
    return held ? IMG_H2 : IMG_CUR;
  case 5: return c->ph == PH_META ? IMG_CUR : -1;
  case 6:
    if (c->ph != PH_IT || !(f & F_FREED)) return -1;
    return (f & F_LINK) ? IMG_H3 : IMG_CUR;
  case 7: return (c->ph == PH_IT && (f & F_LINK)) ? IMG_CUR : -1;
  case 8:
    if (c->ph == PH_GDT || (c->ph == PH_BM && (f & F_BMFREE))) return IMG_CUR;
    return -1;
  }
  return -1;
}

static int commit_pass(struct ext2_fs *fs, uint32_t n, int pass) {
  uint32_t m = 0;
  for (uint32_t k = 0; k < n; k++)
    if (pass_img(&fs->cache[fs->ordv[k]], pass) >= 0) fs->ordv2[m++] = fs->ordv[k];
  if (m == 0) return 0;
  sort_slots(fs, fs->ordv2, m);
  for (uint32_t k = 0; k < m; k++)
    fs->imgv[k] = (uint8_t)pass_img(&fs->cache[fs->ordv2[k]], pass);
  return write_imgs(fs, fs->ordv2, fs->imgv, m);
}

static void classify_ordered(struct ext2_fs *fs, uint32_t n) {
  for (uint32_t k = 0; k < n; k++) {
    struct ext2_cbuf *c = &fs->cache[fs->ordv[k]];
    c->two = 0;
    if (!fs->ordered) {
      c->ph = c->kind == K_GDT ? PH_GDT : PH_META;
      continue;
    }
    switch (c->kind) {
    case K_DATA: c->ph = PH_EARLY; break;
    case K_BBM:
    case K_IBM:
      c->ph = PH_BM;
      if (c->pre) {
        for (uint32_t i = 0; i < fs->bs; i++)
          if (c->pre[i] & ~c->data[i]) {
            c->two = F_BMFREE;
            break;
          }
      }
      break;
    case K_ITAB: c->ph = PH_IT; c->two = itab_flags(fs, c); break;
    case K_GDT: c->ph = PH_GDT; break;
    default: c->ph = blk_is_new(fs, c->blk) ? PH_EARLY : PH_META; break;
    }
  }
}

static uint32_t jbd2_max_txn_blks(const struct ext2_fs *fs) {
  if (!fs->j_active || fs->j_maxlen <= fs->j_first + 2u) return 0;
  int has_csum = (fs->j_feat_incompat &
                  (JBD2_FEATURE_INCOMPAT_CSUM_V2 |
                   JBD2_FEATURE_INCOMPAT_CSUM_V3)) != 0;
  int csum_v3 = (fs->j_feat_incompat & JBD2_FEATURE_INCOMPAT_CSUM_V3) != 0;
  int is_64 = (fs->j_feat_incompat & JBD2_FEATURE_INCOMPAT_64BIT) != 0;
  uint32_t tag_sz = csum_v3 ? 16u : (is_64 ? 12u : 8u);
  uint32_t tag_limit = has_csum ? (fs->bs - 4u) : fs->bs;
  if (tag_limit <= 12u) return 0;
  uint32_t tags_per_desc = (tag_limit - 12u) / tag_sz;
  if (tags_per_desc == 0) return 0;
  uint32_t j_avail = fs->j_maxlen - fs->j_first;
  uint32_t usable = j_avail - 1u; /* reserve 1 block for commit header */
  uint32_t full = usable / (tags_per_desc + 1u);
  uint32_t rem = usable % (tags_per_desc + 1u);
  return full * tags_per_desc + (rem > 1u ? (rem - 1u) : 0u);
}

static int write_jbd2_home(struct ext2_fs *fs, uint32_t count) {
  void *bufs[EXT2_RUN_MAX];
  uint32_t i = 0;
  while (i < count) {
    uint64_t b0 = fs->j_blks[i];
    uint32_t k = 0;
    while (i + k < count && k < EXT2_RUN_MAX && fs->j_blks[i + k] == b0 + k) {
      bufs[k] = fs->j_bufs[i + k];
      k++;
    }
    if (dev_run(fs, b0, bufs, k, 1) != 0) return -EIO;
    i += k;
  }
  return 0;
}

/* Commit one ordered phase in JBD2-sized chunks so each chunk fits in the
 * journal without aliasing jbd2.c's scratch[0..1]. */
static int commit_pass_jbd2(struct ext2_fs *fs, uint32_t n, int pass,
                            uint32_t max_chunk) {
  uint32_t m = 0;
  for (uint32_t k = 0; k < n; k++)
    if (pass_img(&fs->cache[fs->ordv[k]], pass) >= 0) fs->ordv2[m++] = fs->ordv[k];
  if (m == 0) return 0;
  sort_slots(fs, fs->ordv2, m);
  for (uint32_t k = 0; k < m; k++)
    fs->imgv[k] = (uint8_t)pass_img(&fs->cache[fs->ordv2[k]], pass);

  if (max_chunk > EXT2_RUN_MAX - 2u) max_chunk = EXT2_RUN_MAX - 2u;
  uint32_t off = 0;
  while (off < m) {
    uint32_t k = 0, sc = 2u; /* reserve scratch[0..1] for jbd2.c */
    while (off + k < m && k < max_chunk) {
      struct ext2_cbuf *c = &fs->cache[fs->ordv2[off + k]];
      uint8_t img = fs->imgv[off + k];
      fs->j_blks[k] = c->blk;
      if (img != IMG_CUR && c->pre) {
        while (fs->nscratch <= sc) {
          uint8_t *b = (uint8_t *)fs->alloc_buf(4096);
          if (!b) break;
          fs->scratch[fs->nscratch++] = b;
        }
        if (fs->nscratch <= sc) break;
        make_img(fs, c, img, fs->scratch[sc]);
        fs->j_bufs[k] = fs->scratch[sc++];
      } else {
        fs->j_bufs[k] = c->data;
      }
      k++;
    }
    if (k == 0) return -EIO;
    int rc = jbd2_commit_blocks(fs, fs->j_blks,
                                (const uint8_t *const *)fs->j_bufs, k);
    if (rc) return rc;
    rc = write_jbd2_home(fs, k);
    if (rc) return rc;
    rc = jbd2_checkpoint_clear(fs);
    if (rc) return rc;
    off += k;
  }
  return 0;
}

static void sb_sync_fields(struct ext2_fs *fs) {
  uint8_t *s = fs->sb_raw;
  wr32(s + 12, (uint32_t)fs->free_blocks);
  if (fs->is_64bit) wr32(s + 0x158u, (uint32_t)(fs->free_blocks >> 32));
  wr32(s + 16, fs->free_inodes);
  uint32_t t = e2_now(fs);
  if (t) wr32(s + 48, t);
  wr32(s + 100, fs->feat_ro);
  wr32(s + 96, fs->feat_incompat);
}

static int ext2_commit_sb(struct ext2_fs *fs, int sb_lazy);
static int ext2_commit(struct ext2_fs *fs) { return ext2_commit_sb(fs, 0); }

static int ext2_commit_sb(struct ext2_fs *fs, int sb_lazy) {
  if (fs->in_commit) return 0;
  uint32_t n = 0;
  for (uint32_t i = 0; i < fs->ncache; i++) {
    struct ext2_cbuf *c = &fs->cache[i];
    if (c->valid && c->dirty) fs->ordv[n++] = i;
  }
  int want_sb = fs->sb_dirty && !fs->ro &&
                (!sb_lazy || fs->feat_ro != fs->feat_ro_disk);
  if (n == 0 && !want_sb) return 0;
  fs->in_commit = 1;
  fs->st_commits++;

  /* Update bitmap checksums in GDT before collecting final dirty GDT blocks. */
  if (fs->has_csum) {
    for (uint32_t k = 0; k < n; k++) {
      struct ext2_cbuf *c = &fs->cache[fs->ordv[k]];
      if (c->kind == K_BBM || c->kind == K_IBM)
        (void)gd_update_bm_csum(fs, c->aux, c->kind == K_IBM, c->data);
    }
    n = 0;
    for (uint32_t i = 0; i < fs->ncache; i++) {
      struct ext2_cbuf *c = &fs->cache[i];
      if (c->valid && c->dirty) fs->ordv[n++] = i;
    }
  }

  int rc = 0;
  if (fs->j_active && !fs->ro) {
    /* Ordered-data JBD2 commit:
     *   1. Write K_DATA blocks to home locations.
     *   2. If all dirty metadata fits in one JBD2 txn: commit atomically,
     *      checkpoint to home locations, clear journal s_start=0.
     *   3. If dirty metadata exceeds single-txn journal capacity: run the
     *      8-phase ordered commit in JBD2-sized chunks (or pure 8-phase
     *      ordered commit if journal capacity < 1 block) -- never unordered
     *      home writes. */
    uint32_t ndata = 0, nmeta = 0;
    for (uint32_t k = 0; k < n; k++) {
      struct ext2_cbuf *c = &fs->cache[fs->ordv[k]];
      if (c->kind == K_DATA)
        fs->ordv2[ndata++] = fs->ordv[k];
      else
        fs->ordv[nmeta++] = fs->ordv[k];
    }
    if (ndata > 0) {
      sort_slots(fs, fs->ordv2, ndata);
      rc = write_runs(fs, fs->ordv2, ndata, 0);
      if (rc == 0) {
        for (uint32_t k = 0; k < ndata; k++)
          mark_clean(fs, &fs->cache[fs->ordv2[k]]);
      }
    }
    if (rc == 0 && nmeta > 0) {
      uint32_t max_txn = jbd2_max_txn_blks(fs);
      if (max_txn >= nmeta) {
        sort_slots(fs, fs->ordv, nmeta);
        for (uint32_t k = 0; k < nmeta; k++) {
          struct ext2_cbuf *c = &fs->cache[fs->ordv[k]];
          fs->j_blks[k] = c->blk;
          fs->j_bufs[k] = c->data;
        }
        rc = jbd2_commit_blocks(fs, fs->j_blks,
                                (const uint8_t *const *)fs->j_bufs, nmeta);
        if (rc == 0) {
          rc = write_runs(fs, fs->ordv, nmeta, 0);
          if (rc == 0) {
            for (uint32_t k = 0; k < nmeta; k++)
              mark_clean(fs, &fs->cache[fs->ordv[k]]);
            rc = jbd2_checkpoint_clear(fs);
          }
        }
      } else if (max_txn > 0) {
        classify_ordered(fs, nmeta);
        for (int pass = 1; pass <= 8 && rc == 0; pass++)
          rc = commit_pass_jbd2(fs, nmeta, pass, max_txn);
        if (rc == 0) {
          for (uint32_t k = 0; k < nmeta; k++)
            mark_clean(fs, &fs->cache[fs->ordv[k]]);
        }
      } else {
        classify_ordered(fs, nmeta);
        for (int pass = 1; pass <= 8 && rc == 0; pass++)
          rc = commit_pass(fs, nmeta, pass);
        if (rc == 0) {
          for (uint32_t k = 0; k < nmeta; k++)
            mark_clean(fs, &fs->cache[fs->ordv[k]]);
        }
      }
    }
  } else {
    classify_ordered(fs, n);
    for (int pass = 1; pass <= 8 && rc == 0; pass++)
      rc = commit_pass(fs, n, pass);
    for (uint32_t k = 0; k < n; k++) {
      struct ext2_cbuf *c = &fs->cache[fs->ordv[k]];
      if (rc == 0) mark_clean(fs, c);
    }
  }

  if (rc == 0 && want_sb) {
    sb_sync_fields(fs);
    if (ext2_write_sb(fs) != 0) {
      rc = -EIO;
    } else {
      fs->sb_dirty = 0;
      fs->feat_ro_disk = fs->feat_ro;
    }
  }
  fs->in_commit = 0;
  return rc;
}

int ext2_flush(struct ext2_fs *fs) { return ext2_commit(fs); }
int ext2_flush_file(struct ext2_fs *fs) { return ext2_commit_sb(fs, 1); }

int ext2_writeback_early(struct ext2_fs *fs) {
  if (fs->in_commit || fs->ro) return 0;
  return writeback_evictable(fs);
}

int ext2_statfs(struct ext2_fs *fs, struct ext2_statfs *st) {
  st->blocks = fs->blocks_count;
  st->bfree = fs->free_blocks;
  st->bavail = fs->free_blocks > fs->r_blocks ? fs->free_blocks - fs->r_blocks
                                              : 0;
  st->files = fs->inodes_count;
  st->ffree = fs->free_inodes;
  st->bsize = fs->bs;
  st->namelen = EXT2_NAME_MAX;
  return 0;
}

static int parse_sb_and_init(struct ext2_fs *fs, const struct ext2_dev *dev,
                             int force_ro, int raw_mode) {
  uint32_t (*now)(void) = fs->now;
  void *(*alloc_buf)(uint32_t) = fs->alloc_buf;
  uint32_t cap = fs->cache_cap;
  uint32_t nkeep = fs->ncache;
  memset(&fs->dev, 0, sizeof fs->dev);
  fs->mounted = 0;
  fs->j_active = 0;
  fs->recover_skipped = 0;
  fs->now = now;
  fs->alloc_buf = alloc_buf;
  fs->cache_cap = (cap == 0 || cap > EXT2_CACHE_MAX) ? 512 : cap;
  if (nkeep > fs->cache_cap) nkeep = fs->cache_cap;
  for (int i = 0; i < EXT2_HASH_N; i++) fs->hash[i] = -1;
  for (uint32_t i = 0; i < nkeep; i++) {
    struct ext2_cbuf *c = &fs->cache[i];
    pre_put(fs, c);
    c->valid = 0;
    c->dirty = 0;
    c->pin = 0;
    c->hnext = -1;
    c->kind = K_OTHER;
    c->ref = 0;
  }
  fs->ncache = nkeep;
  fs->clock = 0;
  fs->ndirty = 0;
  fs->in_commit = 0;
  fs->ordered = 0;
  fs->ra_ino = 0;
  fs->ra_next = 0;
  for (int i = 0; i < EXT2_OPEN_MAX; i++) {
    fs->open[i].ino = 0;
    fs->open[i].refs = 0;
  }
  fs->open_hi = 0;
  fs->corrupt = 0;
  fs->sb_dirty = 0;
  fs->alloc_hint = 0;
  fs->st_dev_reads = fs->st_dev_writes = fs->st_hits = 0;
  fs->st_cmds = fs->st_commits = fs->st_midop = fs->st_evict_wb = 0;
  fs->st_nopre = fs->st_ra = 0;
  if (!dev || !dev->read || !dev->write || !fs->alloc_buf) return -EINVAL;
  fs->dev = *dev;
  if (dev->nsectors < 4) return -EINVAL;
  if (dev->read(dev->ctx, 2, fs->sb_raw, 2) != 0) return -EIO;
  const uint8_t *s = fs->sb_raw;
  if (rd16(s + 56) != 0xEF53) return -EINVAL;
  uint32_t log = rd32(s + 24);
  if (log > 2) return -EINVAL;
  fs->log_bs = 10 + log;
  fs->bs = 1024u << log;
  fs->spb = fs->bs / 512u;
  fs->ppb = fs->bs / 4u;

  fs->inodes_count = rd32(s + 0);
  fs->first_data_block = rd32(s + 20);
  fs->bpg = rd32(s + 32);
  fs->ipg = rd32(s + 40);
  fs->rev = rd32(s + 76);
  if (fs->rev > 1) return -EINVAL;
  if (fs->rev == 0) {
    fs->inode_size = 128;
    fs->first_ino = 11;
    fs->feat_compat = fs->feat_incompat = fs->feat_ro = 0;
  } else {
    fs->inode_size = rd16(s + 88);
    fs->first_ino = rd32(s + 84);
    fs->feat_compat = rd32(s + 92);
    fs->feat_incompat = rd32(s + 96);
    fs->feat_ro = rd32(s + 100);
  }
  fs->feat_ro_disk = fs->feat_ro;
  if (!raw_mode && (fs->feat_incompat & ~(uint32_t)EXT2_INCOMPAT_SUPP))
    return -ENOTSUP;

  uint32_t s_desc = (fs->rev >= 1) ? rd16(s + 0xFEu) : 0u;
  fs->is_64bit =
      (fs->feat_incompat & EXT4_FEATURE_INCOMPAT_64BIT) && (s_desc >= 64u);
  fs->desc_size = fs->is_64bit ? s_desc : 32u;
  if (fs->desc_size < 32u || fs->desc_size > fs->bs ||
      (fs->desc_size & (fs->desc_size - 1u)) != 0)
    return -EINVAL;

  fs->blocks_count = rd32(s + 4);
  fs->r_blocks = rd32(s + 8);
  fs->free_blocks = rd32(s + 12);
  if (fs->feat_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
    fs->blocks_count |= (uint64_t)rd32(s + 0x150u) << 32;
    fs->r_blocks |= (uint64_t)rd32(s + 0x154u) << 32;
    fs->free_blocks |= (uint64_t)rd32(s + 0x158u) << 32;
  }
  fs->free_inodes = rd32(s + 16);

  fs->filetype = (fs->feat_incompat & EXT2_FEATURE_INCOMPAT_FILETYPE) != 0;
  fs->has_csum = (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) != 0;
  fs->has_journal = (fs->feat_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL) != 0;
  fs->is_ext4 =
      ((fs->feat_incompat &
        (EXT4_FEATURE_INCOMPAT_EXTENTS | EXT4_FEATURE_INCOMPAT_64BIT |
         EXT4_FEATURE_INCOMPAT_FLEX_BG | EXT4_FEATURE_INCOMPAT_CSUM_SEED)) != 0) ||
      ((fs->feat_ro &
        (EXT4_FEATURE_RO_COMPAT_HUGE_FILE | EXT4_FEATURE_RO_COMPAT_DIR_NLINK |
         EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE |
         EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)) != 0);

  if (fs->has_csum) {
    if (s[0x175u] != 1u) return -ENOTSUP;
    fs->csum_seed = (fs->feat_incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED)
                        ? rd32(s + 0x270u)
                        : ext4_crc32c(~0u, s + 0x68u, 16);
  } else {
    fs->csum_seed = 0;
  }

  fs->ro =
      raw_mode ? 0 : (force_ro || (fs->feat_ro & ~(uint32_t)EXT2_RO_COMPAT_SUPP) != 0);

  if (fs->inode_size < 128 || fs->inode_size > fs->bs ||
      (fs->inode_size & (fs->inode_size - 1)))
    return -EINVAL;
  if (fs->inode_size >= 160u && fs->rev >= 1) {
    uint32_t w = rd16(s + 0x15Eu);
    fs->want_extra_isize =
        (w >= 4u && 128u + w <= fs->inode_size) ? w : 32u;
  } else {
    fs->want_extra_isize = 0;
  }
  if (fs->first_data_block != (fs->bs == 1024 ? 1u : 0u)) return -EINVAL;
  if (fs->bpg == 0 || fs->bpg > 8 * fs->bs) return -EINVAL;
  if (fs->ipg == 0 || fs->ipg > 8 * fs->bs) return -EINVAL;
  if (fs->blocks_count <= fs->first_data_block + 1) return -EINVAL;
  if (fs->blocks_count * fs->spb > dev->nsectors) return -EINVAL;
  uint64_t g64 = (fs->blocks_count - fs->first_data_block + fs->bpg - 1u) / fs->bpg;
  if (g64 == 0 || g64 > 0xFFFFFFFFull) return -EINVAL;
  fs->groups = (uint32_t)g64;
  if ((uint64_t)fs->groups * fs->ipg != fs->inodes_count) return -EINVAL;
  if (fs->first_ino <= EXT2_ROOT_INO || fs->first_ino > fs->inodes_count)
    return -EINVAL;
  fs->itb_per_group =
      (uint32_t)(((uint64_t)fs->ipg * fs->inode_size + fs->bs - 1) >> fs->log_bs);
  fs->gdt_block = (uint64_t)fs->first_data_block + 1u;
  uint64_t gdt_blocks =
      ((uint64_t)fs->groups * fs->desc_size + fs->bs - 1) >> fs->log_bs;
  if (fs->gdt_block + gdt_blocks > fs->blocks_count) return -EINVAL;
  if (fs->free_blocks > fs->blocks_count) fs->free_blocks = fs->blocks_count;
  if (fs->free_inodes > fs->inodes_count) fs->free_inodes = fs->inodes_count;
  return 0;
}

int ext2_open_raw(struct ext2_fs *fs, const struct ext2_dev *dev) {
  if (!fs) return -EINVAL;
  return parse_sb_and_init(fs, dev, 0, 1);
}

int ext2_mount(struct ext2_fs *fs, const struct ext2_dev *dev, int force_ro) {
  if (!fs) return -EINVAL;
  int err = parse_sb_and_init(fs, dev, force_ro, 0);
  if (err) return err;

  /* Replay journal before checking GDT / root inode if RECOVER is set or
   * journal s_start != 0 on an RW mount.  On a read-only mount, record a
   * clear warning flag (surfaced in ext2_describe) when a dirty journal /
   * INCOMPAT_RECOVER is present and replay is skipped. */
  if (fs->has_journal) {
    struct jbd2_sb jsb;
    int jrc = jbd2_read_sb(fs, &jsb);
    int needs_recover =
        ((fs->feat_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) != 0) ||
        (jrc == 0 && jsb.start != 0);
    if (!fs->ro && jrc == 0 && needs_recover) {
      struct jbd2_replay_stats rstats;
      jrc = jbd2_replay(fs, &rstats);
      if (jrc != 0) return jrc;
      err = parse_sb_and_init(fs, dev, force_ro, 0);
      if (err) return err;
    } else if (fs->ro && needs_recover) {
      fs->recover_skipped = 1;
    }
  }

  for (uint32_t g = 0; g < fs->groups; g++) {
    struct gdv v;
    err = gd_read(fs, g, &v);
    if (err) return err == -EIO && fs->corrupt ? -EINVAL : err;
  }

  uint64_t gdt_blocks =
      ((uint64_t)fs->groups * fs->desc_size + fs->bs - 1) >> fs->log_bs;
  if (gdt_blocks <= fs->cache_cap / 4) {
    for (uint32_t b = 0; b < (uint32_t)gdt_blocks; b++) {
      struct ext2_cbuf *c = bget(fs, fs->gdt_block + b, BG_READ, &err);
      if (!c) return err;
      c->kind = K_GDT;
    }
    fs->ordered = 1;
  }

  struct e2i root;
  err = iread(fs, EXT2_ROOT_INO, &root);
  if (err) return err;
  int dir_nlink = (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_DIR_NLINK) != 0;
  if (!S_ISDIR_(root.mode) || (root.links < 2 && !(dir_nlink && root.links == 1)))
    return -EINVAL;

  fs->mounted = 1;
  if (!fs->ro) {
    uint8_t *w = fs->sb_raw;
    wr16(w + 52, rd16(w + 52) + 1); /* s_mnt_count */
    uint32_t t = e2_now(fs);
    if (t) wr32(w + 44, t); /* s_mtime */
    if (fs->has_journal && jbd2_init(fs) == 0) {
      fs->feat_incompat |= EXT4_FEATURE_INCOMPAT_RECOVER;
      wr32(w + 0x60u, fs->feat_incompat);
      wr16(w + 0x3Au, rd16(w + 0x3Au) & ~(uint32_t)EXT2_VALID_FS);
    }
    fs->sb_dirty = 1;
    if (ext2_flush(fs) != 0) return -EIO;
  }
  return 0;
}

int ext2_umount(struct ext2_fs *fs) {
  if (!fs || !fs->mounted) return 0;
  int rc = 0;
  if (!fs->ro) {
    rc = ext2_flush(fs);
    if (rc == 0) {
      fs->feat_incompat &= ~(uint32_t)EXT4_FEATURE_INCOMPAT_RECOVER;
      uint16_t state = (uint16_t)rd16(fs->sb_raw + 0x3Au);
      state |= EXT2_VALID_FS;
      wr16(fs->sb_raw + 0x3Au, state);
      sb_sync_fields(fs);
      rc = ext2_write_sb(fs);
      if (rc == 0) {
        fs->sb_dirty = 0;
        fs->feat_ro_disk = fs->feat_ro;
      }
    }
  }
  fs->j_active = 0;
  fs->mounted = 0;
  return rc;
}

static int put_s(char *out, int pos, int cap, const char *s) {
  while (*s && pos < cap - 1) out[pos++] = *s++;
  out[pos] = '\0';
  return pos;
}

static int put_u(char *out, int pos, int cap, uint64_t v) {
  char tmp[24];
  int n = 0;
  do {
    tmp[n++] = (char)('0' + v % 10);
    v /= 10;
  } while (v && n < 23);
  while (n > 0 && pos < cap - 1) out[pos++] = tmp[--n];
  out[pos] = '\0';
  return pos;
}

int ext2_describe(const struct ext2_fs *fs, char *out, int cap) {
  int p = 0;
  if (cap <= 0) return 0;
  out[0] = '\0';
  p = put_s(out, p, cap, fs->is_ext4 ? "ext4 " : "ext2 ");
  p = put_s(out, p, cap, "bs=");
  p = put_u(out, p, cap, fs->bs);
  p = put_s(out, p, cap, " blocks=");
  p = put_u(out, p, cap, fs->blocks_count);
  p = put_s(out, p, cap, " free=");
  p = put_u(out, p, cap, fs->free_blocks);
  p = put_s(out, p, cap, " inodes=");
  p = put_u(out, p, cap, fs->inodes_count);
  p = put_s(out, p, cap, " ifree=");
  p = put_u(out, p, cap, fs->free_inodes);
  p = put_s(out, p, cap, " groups=");
  p = put_u(out, p, cap, fs->groups);
  p = put_s(out, p, cap, " isz=");
  p = put_u(out, p, cap, fs->inode_size);
  p = put_s(out, p, cap, fs->ro ? " ro" : " rw");
  p = put_s(out, p, cap, fs->filetype ? " filetype" : "");
  if (fs->feat_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS)
    p = put_s(out, p, cap, " extents");
  if (fs->is_64bit)
    p = put_s(out, p, cap, " 64bit");
  if (fs->feat_incompat & EXT4_FEATURE_INCOMPAT_FLEX_BG)
    p = put_s(out, p, cap, " flex_bg");
  if (fs->has_csum)
    p = put_s(out, p, cap, " metadata_csum");
  if (fs->has_journal)
    p = put_s(out, p, cap, " journal");
  if (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_HUGE_FILE)
    p = put_s(out, p, cap, " huge_file");
  if (fs->feat_ro & EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE)
    p = put_s(out, p, cap, " extra_isize");
  if (fs->feat_compat & EXT2_FEATURE_COMPAT_DIR_INDEX)
    p = put_s(out, p, cap, " dir_index(linearised-on-write)");
  if (fs->feat_ro & EXT2_FEATURE_RO_COMPAT_LARGE_FILE)
    p = put_s(out, p, cap, " large_file");
  if (fs->recover_skipped)
    p = put_s(out, p, cap, " WARNING:dirty-journal-unreplayed");
  return p;
}
