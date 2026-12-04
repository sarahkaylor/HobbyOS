/*
 * ext4_fsck_test.c - Host differential test for src/kernel/ext4_fsck.c.
 *
 * Tests ext4_fsck_run() and fat16_boot_fsck_bpb() both standalone (FAT16 BPB /
 * dual-FAT checks, invalid image handling) and differentially against real
 * mke2fs -t ext4 and e2fsck -fn:
 *   1. Clean ext4 image (fast clean path + forced 4-pass check)
 *   2. Dirty s_state recovery
 *   3. Corrupt primary SB restored from group 1 backup SB
 *   4. GDT/SB free-count drift & leaked bitmap bit repaired -> e2fsck -fn rc=0
 *   5. Bad metadata checksums detected (returns 4)
 *   6. Corrupt extent & corrupt dirent detected (returns 4)
 *   7. JBD2 crash replay -> e2fsck -fn rc=0
 *
 * Needs mke2fs and e2fsck (Linux: e2fsprogs) for the ext4 differential cases.
 * Without them, standalone tests still run and the differential suite prints
 * SKIP and exits 0 (matching src/host/ext2_test.c convention).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "crc32c.h"
#include "ext2.h"
#include "ext4_fsck.h"
#include "jbd2.h"

static int failures = 0;
static int checks = 0;
static char tmpdir[256];
static char mke2fs_bin[128];
static char e2fsck_bin[128];
static int verbose_logs = 0;

#define CHECK(cond, ...)                                                      \
  do {                                                                        \
    checks++;                                                                 \
    if (!(cond)) {                                                            \
      failures++;                                                             \
      printf("FAIL %s:%d  ", __FILE__, __LINE__);                             \
      printf(__VA_ARGS__);                                                    \
      printf("\n");                                                           \
    }                                                                         \
  } while (0)

/* ---- Byte-wise helpers ------------------------------------------------ */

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

/* ---- Block device over host file -------------------------------------- */

struct host_img {
  int fd;
  uint64_t nsectors;
  int read_only;
};

static int img_read(void *ctx, uint64_t sector, void *buf, uint32_t nsec) {
  struct host_img *h = (struct host_img *)ctx;
  if (sector + nsec > h->nsectors) return -1;
  size_t len = (size_t)nsec * 512u;
  ssize_t r = pread(h->fd, buf, len, (off_t)(sector * 512ull));
  return r == (ssize_t)len ? 0 : -1;
}

static int img_write(void *ctx, uint64_t sector, const void *buf,
                     uint32_t nsec) {
  struct host_img *h = (struct host_img *)ctx;
  if (h->read_only || sector + nsec > h->nsectors) return -1;
  size_t len = (size_t)nsec * 512u;
  ssize_t w = pwrite(h->fd, buf, len, (off_t)(sector * 512ull));
  return w == (ssize_t)len ? 0 : -1;
}

static void make_dev(struct host_img *h, struct ext2_dev *dev, int fd, int ro) {
  struct stat st;
  fstat(fd, &st);
  h->fd = fd;
  h->nsectors = (uint64_t)st.st_size / 512ull;
  h->read_only = ro;
  memset(dev, 0, sizeof(*dev));
  dev->ctx = h;
  dev->read = img_read;
  dev->write = ro ? NULL : img_write;
  dev->nsectors = h->nsectors;
}

static void host_log_fn(const char *msg) {
  if (verbose_logs && msg) printf("  %s\n", msg);
}

static void *ext2_host_alloc(uint32_t n) {
  void *p = NULL;
  if (posix_memalign(&p, 4096, n) != 0) return NULL;
  return p;
}

static void free_ext2_fs_host(struct ext2_fs *fs) {
  if (!fs) return;
  for (uint32_t i = 0; i < fs->ncache; i++) {
    free(fs->cache[i].data);
    free(fs->cache[i].pre);
  }
  for (uint32_t i = 0; i < fs->npre_free; i++) free(fs->prepool[i]);
  for (uint32_t i = 0; i < fs->nscratch; i++) free(fs->scratch[i]);
  free(fs);
}

/* ---- Shell / tool helpers --------------------------------------------- */

static int run_cmd(const char *fmt, ...) {
  char cmd[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(cmd, sizeof(cmd), fmt, ap);
  va_end(ap);
  int st = system(cmd);
  if (st == -1 || !WIFEXITED(st)) return 255;
  return WEXITSTATUS(st);
}

static int capture_cmd(char *out, size_t cap, const char *fmt, ...) {
  char cmd[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(cmd, sizeof(cmd), fmt, ap);
  va_end(ap);
  FILE *f = popen(cmd, "r");
  if (!f) return -1;
  size_t n = fread(out, 1, cap - 1, f);
  out[n] = '\0';
  int st = pclose(f);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 255;
}

static int find_tool(char *dst, size_t cap, const char *name) {
  const char *dirs[] = {"/usr/sbin", "/sbin", "/usr/bin", "/bin",
                        "/opt/homebrew/opt/e2fsprogs/sbin",
                        "/usr/local/opt/e2fsprogs/sbin"};
  for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
    snprintf(dst, cap, "%s/%s", dirs[i], name);
    if (access(dst, X_OK) == 0) return 0;
  }
  return -1;
}

static int run_e2fsck_fn(const char *img, const char *what, int expect_clean) {
  char out[16384];
  int rc = capture_cmd(out, sizeof(out), "%s -fn %s 2>&1", e2fsck_bin, img);
  if (expect_clean && rc != 0) {
    printf("---- e2fsck -fn (%s) rc=%d ----\n%s----\n", what, rc, out);
  }
  return rc;
}

static int copy_file(const char *src, const char *dst) {
  int in = open(src, O_RDONLY);
  if (in < 0) return -1;
  int out = open(dst, O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (out < 0) {
    close(in);
    return -1;
  }
  struct stat st;
  fstat(in, &st);
  if (ftruncate(out, st.st_size) != 0) {
    close(in);
    close(out);
    return -1;
  }
  uint8_t buf[65536];
  off_t off = 0;
  while (off < st.st_size) {
    ssize_t r = pread(in, buf, sizeof(buf), off);
    if (r <= 0) break;
    /* Preserve sparseness for zero blocks */
    int nz = 0;
    for (ssize_t i = 0; i < r; i++) {
      if (buf[i] != 0) {
        nz = 1;
        break;
      }
    }
    if (nz) {
      if (pwrite(out, buf, (size_t)r, off) != r) {
        close(in);
        close(out);
        return -1;
      }
    }
    off += r;
  }
  close(in);
  close(out);
  return 0;
}

static void sb_update_csum(uint8_t *sb) {
  uint32_t ro = rd32(sb + 0x64);
  if (ro & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) {
    wr32(sb + 0x3FC, ext4_crc32c(~0u, sb, 0x3FC));
  }
}

static uint32_t sb_csum_seed(const uint8_t *sb) {
  uint32_t incompat = rd32(sb + 0x60);
  if (incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED) return rd32(sb + 0x270);
  return ext4_crc32c(~0u, sb + 0x68, 16);
}

static void gdt_update_csum(const uint8_t *sb, uint32_t g, uint8_t *gd) {
  uint32_t ro = rd32(sb + 0x64);
  if (!(ro & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)) return;
  uint32_t incompat = rd32(sb + 0x60);
  uint32_t s_desc_sz = rd16(sb + 0xFE);
  uint32_t desc_sz =
      ((incompat & EXT4_FEATURE_INCOMPAT_64BIT) && s_desc_sz >= 64u)
          ? s_desc_sz
          : 32u;
  uint32_t seed = sb_csum_seed(sb);
  uint8_t gle[4];
  uint8_t zero2[2] = {0, 0};
  wr32(gle, g);
  uint32_t crc = ext4_crc32c(seed, gle, 4);
  crc = ext4_crc32c(crc, gd, 0x1E);
  crc = ext4_crc32c(crc, zero2, 2);
  if (desc_sz > 0x20u) crc = ext4_crc32c(crc, gd + 0x20, desc_sz - 0x20u);
  wr16(gd + 0x1E, (uint16_t)(crc & 0xFFFFu));
}

/* ---- Standalone tests (run even without e2fsprogs) -------------------- */

struct mem_dev {
  uint8_t *buf;
  uint64_t nsectors;
};

static int mdev_read(void *ctx, uint64_t sector, void *buf, uint32_t nsec) {
  struct mem_dev *m = (struct mem_dev *)ctx;
  if (sector + nsec > m->nsectors) return -1;
  memcpy(buf, m->buf + sector * 512u, (size_t)nsec * 512u);
  return 0;
}

static int mdev_write(void *ctx, uint64_t sector, const void *buf,
                      uint32_t nsec) {
  struct mem_dev *m = (struct mem_dev *)ctx;
  if (sector + nsec > m->nsectors) return -1;
  memcpy(m->buf + sector * 512u, buf, (size_t)nsec * 512u);
  return 0;
}

static void test_fat16_bpb_standalone(void) {
  printf("[TEST] FAT16 ESP BPB & dual-FAT consistency\n");
  const uint32_t total_secs = 16600;
  uint8_t *disk = calloc(total_secs, 512);
  CHECK(disk != NULL, "calloc fat16");
  if (!disk) return;

  /* Construct valid FAT16 BPB */
  uint8_t *b = disk;
  b[0] = 0xEB;
  b[1] = 0x3C;
  b[2] = 0x90;
  wr16(b + 11, 512);  /* bytes/sector */
  b[13] = 4;          /* sectors/cluster -> ~4088 clusters */
  wr16(b + 14, 1);    /* reserved sectors */
  b[16] = 2;          /* num FATs */
  wr16(b + 17, 512);  /* root entries */
  wr16(b + 19, total_secs);
  b[21] = 0xF8;       /* media */
  wr16(b + 22, 16);   /* sectors per FAT */
  b[510] = 0x55;
  b[511] = 0xAA;

  /* Populate identical FAT1 and FAT2 */
  uint8_t *fat1 = disk + 1 * 512;
  uint8_t *fat2 = disk + (1 + 16) * 512;
  fat1[0] = 0xF8;
  fat1[1] = 0xFF;
  fat1[2] = 0xFF;
  fat1[3] = 0xFF;
  memcpy(fat2, fat1, 16 * 512);

  struct mem_dev m = {disk, total_secs};
  struct ext2_dev dev = {&m, mdev_read, NULL, total_secs, NULL};

  CHECK(fat16_boot_fsck_bpb(&dev, host_log_fn) == 0, "valid fat16 clean");

  /* Introduce dual-FAT mismatch */
  fat2[100] = 0x5A;
  CHECK(fat16_boot_fsck_bpb(&dev, host_log_fn) > 0, "dual-FAT mismatch detected");

  /* Corrupt boot signature */
  b[510] = 0x00;
  CHECK(fat16_boot_fsck_bpb(&dev, host_log_fn) < 0, "bad signature rejected");

  free(disk);
}

static void test_invalid_inputs_standalone(void) {
  printf("[TEST] Invalid arguments & zeroed image handling\n");
  CHECK(ext4_fsck_run(NULL, NULL, malloc, free, NULL, NULL) < 0, "null dev");

  uint8_t *zero_img = calloc(4096, 512);
  struct mem_dev m = {zero_img, 4096};
  struct ext2_dev dev = {&m, mdev_read, NULL, 4096, NULL};
  struct ext4_fsck_opts ro_opts = {1, 0, 0, 0, 0};
  CHECK(ext4_fsck_run(&dev, &ro_opts, malloc, free, NULL, NULL) < 0,
        "zeroed image returns < 0");
  free(zero_img);
}

/* ---- Differential ext4 tests ------------------------------------------ */

static int make_base_ext4_image(const char *img_path, uint64_t size_mb,
                                const char *seed_dir) {
  int fd = open(img_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return -1;
  if (ftruncate(fd, (off_t)(size_mb * 1024ull * 1024ull)) != 0) {
    close(fd);
    return -1;
  }
  close(fd);

  const char *feats =
      "filetype,extents,64bit,flex_bg,sparse_super,large_file,huge_file,"
      "dir_nlink,extra_isize,metadata_csum,has_journal,^dir_index,^orphan_file";
  int rc = run_cmd("%s -t ext4 -b 4096 -I 256 -O %s -m 0 -L TESTEXT4 -F -q "
                   "-d %s %s",
                   mke2fs_bin, feats, seed_dir, img_path);
  return rc;
}

static void test_clean_and_force(const char *base_img) {
  printf("[TEST] Clean ext4 fast path & forced 4-pass check\n");
  char img[512];
  snprintf(img, sizeof(img), "%s/t_clean.img", tmpdir);
  CHECK(copy_file(base_img, img) == 0, "copy base");

  int fd = open(img, O_RDWR);
  CHECK(fd >= 0, "open");
  struct host_img hi;
  struct ext2_dev dev;
  make_dev(&hi, &dev, fd, 0);

  struct ext4_fsck_opts fast_opts = {0, 1, 0, 1, 1};
  struct ext4_fsck_stats st;
  int rc = ext4_fsck_run(&dev, &fast_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_OK, "fast path rc=%d (expected 0)", rc);
  CHECK(st.is_ext4 == 1, "is_ext4=%d", st.is_ext4);
  CHECK(st.was_dirty == 0, "was_dirty=%d", st.was_dirty);
  CHECK(st.issues_found == 0, "issues=%u", st.issues_found);
  CHECK(st.inodes_used > 0 && st.blocks_used > 0, "usage populated");

  struct ext4_fsck_opts force_opts = {0, 1, 1, 1, 1};
  rc = ext4_fsck_run(&dev, &force_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_OK, "forced 4-pass rc=%d (expected 0)", rc);
  CHECK(st.issues_found == 0, "forced issues=%u", st.issues_found);
  close(fd);

  CHECK(run_e2fsck_fn(img, "clean", 1) == 0, "e2fsck clean");
}

static void test_dirty_s_state(const char *base_img) {
  printf("[TEST] Dirty s_state recovery\n");
  char img[512];
  snprintf(img, sizeof(img), "%s/t_dirty.img", tmpdir);
  CHECK(copy_file(base_img, img) == 0, "copy base");

  int fd = open(img, O_RDWR);
  uint8_t sb[1024];
  pread(fd, sb, 1024, 1024);
  wr16(sb + 0x3A, 0u); /* clear EXT2_VALID_FS */
  sb_update_csum(sb);
  pwrite(fd, sb, 1024, 1024);

  struct host_img hi;
  struct ext2_dev dev;
  make_dev(&hi, &dev, fd, 0);

  struct ext4_fsck_opts ro_opts = {1, 0, 0, 0, 0};
  struct ext4_fsck_stats st;
  int rc = ext4_fsck_run(&dev, &ro_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_UNFIXED, "check_only dirty rc=%d (expected 4)", rc);
  CHECK(st.was_dirty == 1, "was_dirty=1");

  struct ext4_fsck_opts preen_opts = {0, 1, 0, 0, 1};
  rc = ext4_fsck_run(&dev, &preen_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_FIXED, "preen dirty rc=%d (expected 1)", rc);
  CHECK(st.issues_unfixed == 0, "unfixed=%u", st.issues_unfixed);
  close(fd);

  CHECK(run_e2fsck_fn(img, "dirty_repaired", 1) == 0, "e2fsck after dirty fix");
}

static void test_backup_sb_restore(const char *base_img) {
  printf("[TEST] Corrupt primary SB restored from group 1 backup SB\n");
  char img[512];
  snprintf(img, sizeof(img), "%s/t_backupsb.img", tmpdir);
  CHECK(copy_file(base_img, img) == 0, "copy base");

  /* Case A: corrupt magic + checksum */
  int fd = open(img, O_RDWR);
  uint8_t sb[1024];
  pread(fd, sb, 1024, 1024);
  wr16(sb + 0x38, 0xDEADu);
  wr32(sb + 0x3FC, 0x12345678u);
  pwrite(fd, sb, 1024, 1024);

  struct host_img hi;
  struct ext2_dev dev;
  make_dev(&hi, &dev, fd, 0);

  struct ext4_fsck_opts ro_opts = {1, 0, 0, 0, 0};
  struct ext4_fsck_stats st;
  int rc = ext4_fsck_run(&dev, &ro_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_UNFIXED, "ro backup sb rc=%d (expected 4)", rc);
  CHECK(st.used_backup_sb == 1, "used_backup_sb=1");

  struct ext4_fsck_opts preen_opts = {0, 1, 0, 0, 1};
  rc = ext4_fsck_run(&dev, &preen_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_FIXED, "preen backup sb rc=%d (expected 1)", rc);
  CHECK(st.used_backup_sb == 1 && st.issues_unfixed == 0, "restored clean");
  close(fd);

  CHECK(run_e2fsck_fn(img, "backup_sb_magic", 1) == 0,
        "e2fsck after magic backup restore");

  /* Case B: completely zero out primary SB */
  fd = open(img, O_RDWR);
  memset(sb, 0, 1024);
  pwrite(fd, sb, 1024, 1024);
  make_dev(&hi, &dev, fd, 0);
  rc = ext4_fsck_run(&dev, &preen_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_FIXED, "preen zeroed sb rc=%d (expected 1)", rc);
  CHECK(st.used_backup_sb == 1 && st.issues_unfixed == 0,
        "zeroed sb restored from group 1");
  close(fd);

  CHECK(run_e2fsck_fn(img, "backup_sb_zeroed", 1) == 0,
        "e2fsck after zeroed sb restore");
}

static void test_free_count_drift_and_leak(const char *base_img) {
  printf("[TEST] GDT/SB free-count drift & leaked block repair\n");
  char img[512];
  snprintf(img, sizeof(img), "%s/t_drift.img", tmpdir);
  CHECK(copy_file(base_img, img) == 0, "copy base");

  int fd = open(img, O_RDWR);
  uint8_t sb[1024];
  pread(fd, sb, 1024, 1024);
  uint32_t bs = 1024u << rd32(sb + 0x18);
  uint64_t gdt_blk = rd32(sb + 0x14) + 1u;

  uint8_t gdt[4096];
  pread(fd, gdt, bs, (off_t)(gdt_blk * bs));
  uint32_t bbm_blk = rd32(gdt + 0);

  /* Leak a free block in group 0's block bitmap */
  uint8_t bm[4096];
  pread(fd, bm, bs, (off_t)(bbm_blk * bs));
  uint32_t leaked_bit = 0;
  for (uint32_t b = 100; b < 32768; b++) {
    if (!((bm[b >> 3] >> (b & 7u)) & 1u)) {
      bm[b >> 3] |= (uint8_t)(1u << (b & 7u));
      leaked_bit = b;
      break;
    }
  }
  CHECK(leaked_bit != 0, "found free bit to leak");
  pwrite(fd, bm, bs, (off_t)(bbm_blk * bs));
  uint32_t bbm_csum = ext4_crc32c(sb_csum_seed(sb), bm, bs);
  wr16(gdt + 0x18, (uint16_t)(bbm_csum & 0xFFFFu));
  wr16(gdt + 0x38, (uint16_t)(bbm_csum >> 16));

  /* Drift GDT free counts and dir count, and SB free counts */
  wr16(gdt + 0x0C, rd16(gdt + 0x0C) + 5u);
  wr16(gdt + 0x0E, rd16(gdt + 0x0E) + 3u);
  wr16(gdt + 0x10, rd16(gdt + 0x10) + 2u);
  gdt_update_csum(sb, 0, gdt);
  pwrite(fd, gdt, bs, (off_t)(gdt_blk * bs));

  wr32(sb + 0x0C, rd32(sb + 0x0C) + 5u);
  wr32(sb + 0x10, rd32(sb + 0x10) + 3u);
  sb_update_csum(sb);
  pwrite(fd, sb, 1024, 1024);

  CHECK(run_e2fsck_fn(img, "before_drift_fix", 0) != 0,
        "e2fsck detects drift before repair");

  struct host_img hi;
  struct ext2_dev dev;
  make_dev(&hi, &dev, fd, 0);

  struct ext4_fsck_opts ro_opts = {1, 0, 1, 0, 0};
  struct ext4_fsck_stats st;
  int rc = ext4_fsck_run(&dev, &ro_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_UNFIXED, "ro drift rc=%d (expected 4)", rc);

  struct ext4_fsck_opts preen_opts = {0, 1, 1, 0, 1};
  rc = ext4_fsck_run(&dev, &preen_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_FIXED, "preen drift rc=%d (expected 1)", rc);
  CHECK(st.issues_fixed >= 2 && st.issues_unfixed == 0,
        "fixed=%u unfixed=%u", st.issues_fixed, st.issues_unfixed);
  close(fd);

  CHECK(run_e2fsck_fn(img, "after_drift_fix", 1) == 0,
        "e2fsck clean after drift repair");
}

static void test_bad_metadata_csum(const char *base_img) {
  printf("[TEST] Bad metadata checksum detection\n");
  char img[512];
  snprintf(img, sizeof(img), "%s/t_badcsum.img", tmpdir);
  CHECK(copy_file(base_img, img) == 0, "copy base");

  int fd = open(img, O_RDWR);
  uint8_t sb[1024];
  pread(fd, sb, 1024, 1024);
  uint32_t bs = 1024u << rd32(sb + 0x18);
  uint32_t isz = rd16(sb + 0x58);
  uint64_t gdt_blk = rd32(sb + 0x14) + 1u;
  uint8_t gdt[4096];
  pread(fd, gdt, bs, (off_t)(gdt_blk * bs));
  uint64_t itab_blk = rd32(gdt + 8) | ((uint64_t)rd32(gdt + 0x28) << 32);

  /* Corrupt root inode (ino 2 -> index 1) checksum */
  uint8_t itb[4096];
  pread(fd, itb, bs, (off_t)(itab_blk * bs));
  uint8_t *ino2 = itb + isz;
  wr16(ino2 + 0x7C, rd16(ino2 + 0x7C) ^ 0x55AAu);
  pwrite(fd, itb, bs, (off_t)(itab_blk * bs));

  struct host_img hi;
  struct ext2_dev dev;
  make_dev(&hi, &dev, fd, 0);
  struct ext4_fsck_opts force_opts = {0, 1, 1, 0, 1};
  struct ext4_fsck_stats st;
  int rc = ext4_fsck_run(&dev, &force_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_UNFIXED, "bad inode csum rc=%d (expected 4)", rc);
  CHECK(st.issues_unfixed > 0, "unfixed=%u", st.issues_unfixed);
  close(fd);
}

static void update_inode_csum_host(const uint8_t *sb, uint32_t ino,
                                   uint8_t *raw, uint32_t isz) {
  uint32_t seed = sb_csum_seed(sb);
  uint8_t le_ino[4], le_gen[4], zero2[2] = {0, 0};
  wr32(le_ino, ino);
  wr32(le_gen, rd32(raw + 0x64));
  uint32_t crc = ext4_crc32c(seed, le_ino, 4);
  crc = ext4_crc32c(crc, le_gen, 4);
  crc = ext4_crc32c(crc, raw, 0x7C);
  crc = ext4_crc32c(crc, zero2, 2);
  crc = ext4_crc32c(crc, raw + 0x7E, 2);
  uint16_t extra = rd16(raw + 0x80);
  crc = ext4_crc32c(crc, raw + 0x80, 2);
  if (isz >= 132u && extra >= 4u) {
    crc = ext4_crc32c(crc, zero2, 2);
    crc = ext4_crc32c(crc, raw + 0x84, isz - 0x84u);
    wr16(raw + 0x7C, (uint16_t)(crc & 0xFFFFu));
    wr16(raw + 0x82, (uint16_t)(crc >> 16));
  } else {
    crc = ext4_crc32c(crc, raw + 0x82, isz - 0x82u);
    wr16(raw + 0x7C, (uint16_t)(crc & 0xFFFFu));
  }
}

static void test_corrupt_extent_and_dirent(const char *base_img) {
  printf("[TEST] Corrupt extent tree & corrupt dirent detection\n");
  char img[512];
  snprintf(img, sizeof(img), "%s/t_corrupt_meta.img", tmpdir);

  /* Part A: Corrupt extent magic on root inode (or first file) with valid inode csum */
  CHECK(copy_file(base_img, img) == 0, "copy base A");
  int fd = open(img, O_RDWR);
  uint8_t sb[1024], gdt[4096], itb[4096];
  pread(fd, sb, 1024, 1024);
  uint32_t bs = 1024u << rd32(sb + 0x18);
  uint32_t isz = rd16(sb + 0x58);
  uint64_t gdt_blk = rd32(sb + 0x14) + 1u;
  pread(fd, gdt, bs, (off_t)(gdt_blk * bs));
  uint64_t itab_blk = rd32(gdt + 8) | ((uint64_t)rd32(gdt + 0x28) << 32);
  pread(fd, itb, bs, (off_t)(itab_blk * bs));

  uint8_t *ino2 = itb + isz;
  uint32_t root_blk0 = rd32(ino2 + 0x28 + 12 + 8);
  wr16(ino2 + 0x28, 0xBAD0u); /* corrupt eh_magic */
  update_inode_csum_host(sb, 2, ino2, isz);
  pwrite(fd, itb, bs, (off_t)(itab_blk * bs));

  struct host_img hi;
  struct ext2_dev dev;
  make_dev(&hi, &dev, fd, 0);
  struct ext4_fsck_opts force_opts = {0, 1, 1, 0, 1};
  struct ext4_fsck_stats st;
  int rc = ext4_fsck_run(&dev, &force_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_UNFIXED, "corrupt extent magic rc=%d (expected 4)", rc);
  close(fd);

  /* Part B: Corrupt dirent rec_len in root dir block 0 (with valid dir tail csum) */
  CHECK(copy_file(base_img, img) == 0, "copy base B");
  fd = open(img, O_RDWR);
  pread(fd, itb, bs, (off_t)(itab_blk * bs));
  ino2 = itb + isz;
  uint32_t gen2 = rd32(ino2 + 0x64);
  root_blk0 = rd32(ino2 + 0x28 + 12 + 8);

  uint8_t db[4096];
  pread(fd, db, bs, (off_t)((uint64_t)root_blk0 * bs));
  wr16(db + 4, 5u); /* invalid unaligned rec_len < 8 */
  uint8_t le_ino[4], le_gen[4];
  wr32(le_ino, 2);
  wr32(le_gen, gen2);
  uint32_t dcrc = ext4_crc32c(sb_csum_seed(sb), le_ino, 4);
  dcrc = ext4_crc32c(dcrc, le_gen, 4);
  dcrc = ext4_crc32c(dcrc, db, bs - 12u);
  wr32(db + bs - 4u, dcrc);
  pwrite(fd, db, bs, (off_t)((uint64_t)root_blk0 * bs));

  make_dev(&hi, &dev, fd, 0);
  rc = ext4_fsck_run(&dev, &force_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_UNFIXED, "corrupt dirent rec_len rc=%d (expected 4)", rc);
  close(fd);
}

static void test_jbd2_crash_replay(const char *base_img) {
  printf("[TEST] JBD2 crash replay verified clean by e2fsck -fn\n");
  char img[512];
  snprintf(img, sizeof(img), "%s/t_jbd2_replay.img", tmpdir);
  CHECK(copy_file(base_img, img) == 0, "copy base");

  /* Open with ext2_open_raw + jbd2_init and write a metadata-only JBD2
   * transaction (updating root inode mtime) WITHOUT checkpointing the home
   * inode-table block to disk, then mark INCOMPAT_RECOVER and dirty s_state. */
  int fd = open(img, O_RDWR);
  struct host_img hi;
  struct ext2_dev dev;
  make_dev(&hi, &dev, fd, 0);

  struct ext2_fs *fs = calloc(1, sizeof(struct ext2_fs));
  CHECK(fs != NULL, "calloc ext2_fs");
  if (!fs) {
    close(fd);
    return;
  }
  fs->alloc_buf = ext2_host_alloc;
  fs->cache_cap = 64;

  int rc = ext2_open_raw(fs, &dev);
  CHECK(rc == 0, "ext2_open_raw rc=%d", rc);
  rc = jbd2_init(fs);
  CHECK(rc == 0, "jbd2_init rc=%d", rc);

  /* Read GDT block 0 to find inode table block 0 */
  uint8_t gdt[4096], itb[4096];
  uint64_t gdt_blk = fs->gdt_block;
  rc = ext2_dev_read_blk(fs, gdt_blk, gdt);
  CHECK(rc == 0, "read gdt");
  uint64_t itab_blk = rd32(gdt + 8) | ((uint64_t)rd32(gdt + 0x28) << 32);
  rc = ext2_dev_read_blk(fs, itab_blk, itb);
  CHECK(rc == 0, "read itab");

  /* Modify root inode mtime in memory only and update its checksum */
  uint8_t *ino2 = itb + fs->inode_size;
  uint32_t new_mtime = rd32(ino2 + 0x10) + 123u;
  wr32(ino2 + 0x10, new_mtime);
  update_inode_csum_host(fs->sb_raw, 2, ino2, fs->inode_size);

  /* Commit this modified inode-table block to the JBD2 journal ONLY */
  const uint8_t *bufs[1] = {itb};
  uint64_t blks[1] = {itab_blk};
  rc = jbd2_commit_blocks(fs, blks, bufs, 1);
  CHECK(rc == 0, "jbd2_commit_blocks rc=%d", rc);

  /* Simulate crash before checkpoint: set INCOMPAT_RECOVER and clear VALID_FS */
  uint32_t incompat = rd32(fs->sb_raw + 0x60) | EXT4_FEATURE_INCOMPAT_RECOVER;
  wr32(fs->sb_raw + 0x60, incompat);
  wr16(fs->sb_raw + 0x3A, 0u);
  fs->feat_incompat = incompat;
  rc = ext2_write_sb(fs);
  CHECK(rc == 0, "write crashed sb rc=%d", rc);
  free_ext2_fs_host(fs);

  /* Confirm home block on disk does NOT have new_mtime yet */
  uint8_t disk_itb[4096];
  pread(fd, disk_itb, 4096, (off_t)(itab_blk * 4096ull));
  CHECK(rd32(disk_itb + 256 + 0x10) != new_mtime,
        "home block untouched before replay");

  /* Run ext4_fsck_run in preen+replay mode */
  struct ext4_fsck_opts preen_opts = {0, 1, 0, 1, 1};
  struct ext4_fsck_stats st;
  rc = ext4_fsck_run(&dev, &preen_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_FIXED, "jbd2 replay fsck rc=%d (expected 1)", rc);
  CHECK(st.txns_replayed >= 1, "txns_replayed=%u", st.txns_replayed);
  CHECK(st.was_dirty == 1, "was_dirty=1");
  CHECK(st.issues_unfixed == 0, "issues_unfixed=%u", st.issues_unfixed);

  /* Verify replayed metadata reached home block on disk */
  pread(fd, disk_itb, 4096, (off_t)(itab_blk * 4096ull));
  CHECK(rd32(disk_itb + 256 + 0x10) == new_mtime,
        "replayed mtime landed on home block");
  close(fd);

  CHECK(run_e2fsck_fn(img, "after_jbd2_replay", 1) == 0,
        "e2fsck clean after JBD2 replay");
}

static void test_gdt_csum_repair(const char *base_img) {
  printf("[TEST] Bad GDT bg_checksum repair -> e2fsck -fn rc=0\n");
  char img[512];
  snprintf(img, sizeof(img), "%s/t_gdt_csum.img", tmpdir);
  CHECK(copy_file(base_img, img) == 0, "copy base");

  int fd = open(img, O_RDWR);
  uint8_t sb[1024], gdt[4096];
  pread(fd, sb, 1024, 1024);
  uint32_t bs = 1024u << rd32(sb + 0x18);
  uint64_t gdt_blk = rd32(sb + 0x14) + 1u;
  pread(fd, gdt, bs, (off_t)(gdt_blk * bs));

  /* Case A: corrupt ONLY gd0 bg_checksum (counts remain exact) */
  wr16(gdt + 0x1E, rd16(gdt + 0x1E) ^ 0xBEEFu);
  pwrite(fd, gdt, bs, (off_t)(gdt_blk * bs));

  struct host_img hi;
  struct ext2_dev dev;
  make_dev(&hi, &dev, fd, 0);
  struct ext4_fsck_stats st;

  struct ext4_fsck_opts ro_opts = {1, 0, 0, 0, 0};
  int rc = ext4_fsck_run(&dev, &ro_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_UNFIXED, "ro bad gdt csum rc=%d (expected 4)", rc);

  struct ext4_fsck_opts preen_opts = {0, 1, 0, 0, 1};
  rc = ext4_fsck_run(&dev, &preen_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_FIXED, "preen bad gdt csum rc=%d (expected 1)", rc);
  CHECK(st.issues_unfixed == 0, "gdt csum unfixed=%u", st.issues_unfixed);

  rc = ext4_fsck_run(&dev, &preen_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_OK, "clean after gdt csum fix rc=%d", rc);
  close(fd);
  CHECK(run_e2fsck_fn(img, "after_gdt_csum_only", 1) == 0,
        "e2fsck clean after gdt csum repair");

  /* Case B: corrupt gd0 bg_checksum + drift free_b + clear VALID_FS */
  fd = open(img, O_RDWR);
  pread(fd, sb, 1024, 1024);
  pread(fd, gdt, bs, (off_t)(gdt_blk * bs));
  wr16(gdt + 0x0C, rd16(gdt + 0x0C) + 4u);
  wr16(gdt + 0x1E, rd16(gdt + 0x1E) ^ 0x1234u);
  pwrite(fd, gdt, bs, (off_t)(gdt_blk * bs));
  wr16(sb + 0x3A, 0u);
  sb_update_csum(sb);
  pwrite(fd, sb, 1024, 1024);

  make_dev(&hi, &dev, fd, 0);
  rc = ext4_fsck_run(&dev, &preen_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_FIXED && st.issues_unfixed == 0,
        "preen gdt csum+drift+dirty rc=%d unfixed=%u", rc, st.issues_unfixed);
  pread(fd, sb, 1024, 1024);
  CHECK((rd16(sb + 0x3A) & EXT2_VALID_FS) != 0, "VALID_FS restored after gdt csum fix");
  close(fd);
  CHECK(run_e2fsck_fn(img, "after_gdt_csum_drift", 1) == 0,
        "e2fsck clean after gdt csum+drift repair");
}

static void test_mnt_count_reset(const char *base_img) {
  printf("[TEST] s_mnt_count >= s_max_mnt_count triggers full check & resets to 0\n");
  char img[512];
  snprintf(img, sizeof(img), "%s/t_mntcnt.img", tmpdir);
  CHECK(copy_file(base_img, img) == 0, "copy base");

  int fd = open(img, O_RDWR);
  uint8_t sb[1024];
  pread(fd, sb, 1024, 1024);
  wr16(sb + 0x34, 20u); /* s_mnt_count */
  wr16(sb + 0x36, 20u); /* s_max_mnt_count */
  sb_update_csum(sb);
  pwrite(fd, sb, 1024, 1024);

  struct host_img hi;
  struct ext2_dev dev;
  make_dev(&hi, &dev, fd, 0);
  struct ext4_fsck_opts opts = {0, 1, 0, 1, 1};
  struct ext4_fsck_stats st;
  int rc = ext4_fsck_run(&dev, &opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_OK, "mnt_count full check rc=%d (expected 0)", rc);
  CHECK(st.issues_found == 0, "mnt_count issues=%u", st.issues_found);

  pread(fd, sb, 1024, 1024);
  CHECK(rd16(sb + 0x34) == 0u, "s_mnt_count reset to 0 (got %u)", rd16(sb + 0x34));
  close(fd);
  CHECK(run_e2fsck_fn(img, "after_mnt_count_reset", 1) == 0,
        "e2fsck clean after s_mnt_count reset");
}

static void test_orphan_inode_reclaim(const char *base_img) {
  printf("[TEST] Zero-link orphan inode & s_last_orphan detection/reclaim -> e2fsck -fn rc=0\n");
  char img[512];
  snprintf(img, sizeof(img), "%s/t_orphan.img", tmpdir);
  CHECK(copy_file(base_img, img) == 0, "copy base");

  int fd = open(img, O_RDWR);
  uint8_t sb[1024], gdt[4096], bbm[4096], ibm[4096], itb[4096];
  pread(fd, sb, 1024, 1024);
  uint32_t bs = 1024u << rd32(sb + 0x18);
  uint32_t spb = bs / 512u;
  uint32_t isz = rd16(sb + 0x58);
  uint32_t bpg = rd32(sb + 0x20);
  uint32_t ipg = rd32(sb + 0x28);
  uint32_t first_ino = rd32(sb + 0x54);
  uint64_t gdt_blk = rd32(sb + 0x14) + 1u;
  uint32_t seed = sb_csum_seed(sb);

  pread(fd, gdt, bs, (off_t)(gdt_blk * bs));
  uint64_t bbm_blk = rd32(gdt + 0x00) | ((uint64_t)rd32(gdt + 0x20) << 32);
  uint64_t ibm_blk = rd32(gdt + 0x04) | ((uint64_t)rd32(gdt + 0x24) << 32);
  uint64_t itab_blk = rd32(gdt + 0x08) | ((uint64_t)rd32(gdt + 0x28) << 32);

  pread(fd, bbm, bs, (off_t)(bbm_blk * bs));
  pread(fd, ibm, bs, (off_t)(ibm_blk * bs));

  /* Find a free inode in group 0 (>= first_ino) and a free block in group 0 */
  uint32_t orphan_ino = 0;
  for (uint32_t idx = first_ino - 1u; idx < ipg; idx++) {
    if (!((ibm[idx >> 3] >> (idx & 7u)) & 1u)) {
      ibm[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
      orphan_ino = idx + 1u;
      break;
    }
  }
  uint32_t orphan_blk = 0;
  for (uint32_t b = 100; b < bpg; b++) {
    if (!((bbm[b >> 3] >> (b & 7u)) & 1u)) {
      bbm[b >> 3] |= (uint8_t)(1u << (b & 7u));
      orphan_blk = rd32(sb + 0x14) + b;
      break;
    }
  }
  CHECK(orphan_ino >= first_ino && orphan_blk != 0, "found free ino=%u blk=%u",
        orphan_ino, orphan_blk);

  /* Write a valid regular-file inode with links=0, dtime=0, owning orphan_blk */
  uint64_t ino_byte = (uint64_t)(orphan_ino - 1u) * (uint64_t)isz;
  uint64_t itb_target = itab_blk + (ino_byte / bs);
  uint32_t itb_off = (uint32_t)(ino_byte % bs);
  pread(fd, itb, bs, (off_t)(itb_target * bs));
  uint8_t *raw = itb + itb_off;
  memset(raw, 0, isz);
  wr16(raw + 0x00, EXT2_S_IFREG | 0644u);
  wr32(raw + 0x04, bs);
  wr32(raw + 0x14, 0u);           /* dtime = 0 */
  wr16(raw + 0x1A, 0u);           /* links = 0 (unlinked-while-open orphan) */
  wr32(raw + 0x1C, spb);          /* 1 block in 512B sectors */
  wr32(raw + 0x20, EXT4_EXTENTS_FL);
  wr16(raw + 0x28 + 0, EXT4_EXT_MAGIC);
  wr16(raw + 0x28 + 2, 1u);
  wr16(raw + 0x28 + 4, 4u);
  wr16(raw + 0x28 + 6, 0u);
  wr32(raw + 0x28 + 12 + 0, 0u);
  wr16(raw + 0x28 + 12 + 4, 1u);
  wr32(raw + 0x28 + 12 + 8, orphan_blk);
  wr32(raw + 0x64, 42u);
  wr16(raw + 0x80, 32u);
  update_inode_csum_host(sb, orphan_ino, raw, isz);
  pwrite(fd, itb, bs, (off_t)(itb_target * bs));

  /* Write updated bitmaps & GDT counts/checksums */
  pwrite(fd, bbm, bs, (off_t)(bbm_blk * bs));
  pwrite(fd, ibm, bs, (off_t)(ibm_blk * bs));
  uint32_t bbm_cs = ext4_crc32c(seed, bbm, (bpg + 7u) / 8u);
  uint32_t ibm_cs = ext4_crc32c(seed, ibm, (ipg + 7u) / 8u);
  wr16(gdt + 0x18, (uint16_t)(bbm_cs & 0xFFFFu));
  wr16(gdt + 0x38, (uint16_t)(bbm_cs >> 16));
  wr16(gdt + 0x1A, (uint16_t)(ibm_cs & 0xFFFFu));
  wr16(gdt + 0x3A, (uint16_t)(ibm_cs >> 16));
  wr16(gdt + 0x0C, rd16(gdt + 0x0C) - 1u);
  wr16(gdt + 0x0E, rd16(gdt + 0x0E) - 1u);
  uint32_t max_unused = ipg - orphan_ino;
  if (rd16(gdt + 0x1C) > max_unused) wr16(gdt + 0x1C, (uint16_t)max_unused);
  gdt_update_csum(sb, 0, gdt);
  pwrite(fd, gdt, bs, (off_t)(gdt_blk * bs));

  /* Update SB free counts, s_last_orphan, and EXT4_ORPHAN_FS */
  wr32(sb + 0x0C, rd32(sb + 0x0C) - 1u);
  wr32(sb + 0x10, rd32(sb + 0x10) - 1u);
  wr32(sb + 0xE8, orphan_ino);
  wr16(sb + 0x3A, rd16(sb + 0x3A) | EXT4_ORPHAN_FS);
  sb_update_csum(sb);
  pwrite(fd, sb, 1024, 1024);

  struct host_img hi;
  struct ext2_dev dev;
  make_dev(&hi, &dev, fd, 0);
  struct ext4_fsck_stats st;

  /* Read-only check must detect orphan and return 4 */
  struct ext4_fsck_opts ro_opts = {1, 0, 0, 0, 0};
  int rc = ext4_fsck_run(&dev, &ro_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_UNFIXED, "ro orphan rc=%d (expected 4)", rc);

  /* Preen must reclaim orphan inode + its data block and clear s_last_orphan */
  struct ext4_fsck_opts preen_opts = {0, 1, 0, 1, 1};
  rc = ext4_fsck_run(&dev, &preen_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_FIXED, "preen orphan rc=%d (expected 1)", rc);
  CHECK(st.orphans_reclaimed == 1, "orphans_reclaimed=%u", st.orphans_reclaimed);
  CHECK(st.issues_unfixed == 0, "orphan unfixed=%u", st.issues_unfixed);

  pread(fd, sb, 1024, 1024);
  CHECK(rd32(sb + 0xE8) == 0u, "s_last_orphan cleared");
  CHECK((rd16(sb + 0x3A) & EXT4_ORPHAN_FS) == 0, "EXT4_ORPHAN_FS cleared");
  CHECK((rd16(sb + 0x3A) & EXT2_VALID_FS) != 0, "EXT2_VALID_FS set");

  pread(fd, ibm, bs, (off_t)(ibm_blk * bs));
  pread(fd, bbm, bs, (off_t)(bbm_blk * bs));
  CHECK(((ibm[(orphan_ino - 1u) >> 3] >> ((orphan_ino - 1u) & 7u)) & 1u) == 0,
        "orphan inode bit cleared in ibitmap");
  uint32_t rel_blk = orphan_blk - rd32(sb + 0x14);
  CHECK(((bbm[rel_blk >> 3] >> (rel_blk & 7u)) & 1u) == 0,
        "orphan data block bit cleared in bbitmap");

  rc = ext4_fsck_run(&dev, &preen_opts, malloc, free, host_log_fn, &st);
  CHECK(rc == EXT4_FSCK_OK, "clean after orphan reclaim rc=%d", rc);
  close(fd);

  CHECK(run_e2fsck_fn(img, "after_orphan_reclaim", 1) == 0,
        "e2fsck clean after orphan reclaim");
}

static void test_synthetic_ext4_standalone(void) {
  printf("[TEST] Synthetic ext4 image checks & repairs (standalone)\n");
  const uint32_t bs = 1024;
  const uint32_t bpg = 64;
  const uint32_t ipg = 16;
  const uint32_t blocks_count = 129;
  const uint32_t nsecs = blocks_count * 2;
  uint8_t *disk = calloc(nsecs, 512);
  CHECK(disk != NULL, "calloc synth ext4");
  if (!disk) return;

  uint8_t *sb = disk + 1024;
  wr32(sb + 0x00, ipg * 2u);
  wr32(sb + 0x04, blocks_count);
  wr32(sb + 0x0C, (64u - 9u) + (64u - 8u));
  wr32(sb + 0x10, (16u - 10u) + 16u);
  wr32(sb + 0x14, 1u);
  wr32(sb + 0x18, 0u);
  wr32(sb + 0x20, bpg);
  wr32(sb + 0x28, ipg);
  wr16(sb + 0x36, 20u);
  wr16(sb + 0x38, 0xEF53u);
  wr16(sb + 0x3A, EXT2_VALID_FS);
  wr16(sb + 0x3C, 1u);
  wr32(sb + 0x4C, 1u);
  wr32(sb + 0x54, 11u);
  wr16(sb + 0x58, 256u);
  wr32(sb + 0x60, EXT2_FEATURE_INCOMPAT_FILETYPE |
                      EXT4_FEATURE_INCOMPAT_EXTENTS |
                      EXT4_FEATURE_INCOMPAT_64BIT);
  wr32(sb + 0x64, EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER |
                      EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE |
                      EXT4_FEATURE_RO_COMPAT_METADATA_CSUM);
  for (int i = 0; i < 16; i++) sb[0x68 + i] = (uint8_t)(0xA0 + i);
  wr16(sb + 0xFE, 64u);
  sb[0x175] = 1u; /* s_checksum_type = EXT4_CRC32C_CHKSUM */
  sb_update_csum(sb);

  uint32_t seed = sb_csum_seed(sb);

  uint8_t *bbm0 = disk + 3u * bs;
  uint8_t *ibm0 = disk + 4u * bs;
  for (uint32_t b = 0; b < 9; b++) bbm0[b >> 3] |= (uint8_t)(1u << (b & 7u));
  for (uint32_t b = 64; b < bs * 8u; b++) {
    bbm0[b >> 3] |= (uint8_t)(1u << (b & 7u));
  }
  for (uint32_t i = 0; i < 10; i++) ibm0[i >> 3] |= (uint8_t)(1u << (i & 7u));

  uint8_t *bbm1 = disk + 67u * bs;
  for (uint32_t b = 0; b < 8; b++) bbm1[b >> 3] |= (uint8_t)(1u << (b & 7u));
  for (uint32_t b = 64; b < bs * 8u; b++) {
    bbm1[b >> 3] |= (uint8_t)(1u << (b & 7u));
  }

  uint8_t *gdt = disk + 2u * bs;
  uint8_t *gd0 = gdt;
  wr32(gd0 + 0x00, 3u);
  wr32(gd0 + 0x04, 4u);
  wr32(gd0 + 0x08, 5u);
  wr16(gd0 + 0x0C, 55u);
  wr16(gd0 + 0x0E, 6u);
  wr16(gd0 + 0x10, 1u);
  uint32_t bbm0_csum = ext4_crc32c(seed, bbm0, bpg / 8u);
  uint32_t ibm0_csum = ext4_crc32c(seed, ibm0, ipg / 8u);
  wr16(gd0 + 0x18, (uint16_t)(bbm0_csum & 0xFFFFu));
  wr16(gd0 + 0x38, (uint16_t)(bbm0_csum >> 16));
  wr16(gd0 + 0x1A, (uint16_t)(ibm0_csum & 0xFFFFu));
  wr16(gd0 + 0x3A, (uint16_t)(ibm0_csum >> 16));
  gdt_update_csum(sb, 0, gd0);

  uint8_t *gd1 = gdt + 64;
  wr32(gd1 + 0x00, 67u);
  wr32(gd1 + 0x04, 68u);
  wr32(gd1 + 0x08, 69u);
  wr16(gd1 + 0x0C, 56u);
  wr16(gd1 + 0x0E, 16u);
  wr16(gd1 + 0x10, 0u);
  uint32_t bbm1_csum = ext4_crc32c(seed, bbm1, bpg / 8u);
  uint32_t ibm1_csum = ext4_crc32c(seed, disk + 68u * bs, ipg / 8u);
  wr16(gd1 + 0x18, (uint16_t)(bbm1_csum & 0xFFFFu));
  wr16(gd1 + 0x38, (uint16_t)(bbm1_csum >> 16));
  wr16(gd1 + 0x1A, (uint16_t)(ibm1_csum & 0xFFFFu));
  wr16(gd1 + 0x3A, (uint16_t)(ibm1_csum >> 16));
  gdt_update_csum(sb, 1, gd1);

  uint8_t *bsb = disk + 65u * bs;
  memcpy(bsb, sb, 1024);
  wr16(bsb + 0x5A, 1u);
  sb_update_csum(bsb);
  memcpy(disk + 66u * bs, gdt, bs);

  uint8_t *ino2 = disk + 5u * bs + 256;
  wr16(ino2 + 0x00, EXT2_S_IFDIR | 0755u);
  wr32(ino2 + 0x04, bs);
  wr16(ino2 + 0x1A, 2u);
  wr32(ino2 + 0x1C, 2u);
  wr32(ino2 + 0x20, EXT4_EXTENTS_FL);
  wr16(ino2 + 0x28 + 0, EXT4_EXT_MAGIC);
  wr16(ino2 + 0x28 + 2, 1u);
  wr16(ino2 + 0x28 + 4, 4u);
  wr16(ino2 + 0x28 + 6, 0u);
  wr32(ino2 + 0x28 + 12 + 0, 0u);
  wr16(ino2 + 0x28 + 12 + 4, 1u);
  wr32(ino2 + 0x28 + 12 + 8, 9u);
  wr32(ino2 + 0x64, 1u);
  wr16(ino2 + 0x80, 32u);
  update_inode_csum_host(sb, 2, ino2, 256);

  uint8_t *rb = disk + 9u * bs;
  wr32(rb + 0, 2u);
  wr16(rb + 4, 12u);
  rb[6] = 1u;
  rb[7] = EXT2_FT_DIR;
  rb[8] = '.';
  wr32(rb + 12, 2u);
  wr16(rb + 16, (uint16_t)(bs - 24u));
  rb[18] = 2u;
  rb[19] = EXT2_FT_DIR;
  rb[20] = '.';
  rb[21] = '.';
  uint8_t *tail = rb + bs - 12u;
  wr32(tail + 0, 0u);
  wr16(tail + 4, 12u);
  tail[6] = 0u;
  tail[7] = EXT4_FT_DIR_CSUM;
  uint8_t le_ino[4], le_gen[4];
  wr32(le_ino, 2u);
  wr32(le_gen, 1u);
  uint32_t dcrc = ext4_crc32c(seed, le_ino, 4);
  dcrc = ext4_crc32c(dcrc, le_gen, 4);
  dcrc = ext4_crc32c(dcrc, rb, bs - 12u);
  wr32(tail + 8, dcrc);

  struct mem_dev m = {disk, nsecs};
  struct ext2_dev dev = {&m, mdev_read, mdev_write, nsecs, NULL};
  struct ext4_fsck_stats st;

  struct ext4_fsck_opts fast = {0, 1, 0, 0, 0};
  CHECK(ext4_fsck_run(&dev, &fast, malloc, free, host_log_fn, &st) == 0,
        "synth clean fast path");
  struct ext4_fsck_opts force = {0, 1, 1, 0, 0};
  CHECK(ext4_fsck_run(&dev, &force, malloc, free, host_log_fn, &st) == 0,
        "synth clean 4-pass");

  wr16(sb + 0x3A, 0u);
  wr32(sb + 0x0C, 99u);
  sb_update_csum(sb);
  bbm0[20 >> 3] |= (uint8_t)(1u << (20 & 7u));
  bbm0_csum = ext4_crc32c(seed, bbm0, bpg / 8u);
  wr16(gd0 + 0x18, (uint16_t)(bbm0_csum & 0xFFFFu));
  wr16(gd0 + 0x38, (uint16_t)(bbm0_csum >> 16));
  wr16(gd0 + 0x0C, 50u);
  gdt_update_csum(sb, 0, gd0);

  struct ext4_fsck_opts ro = {1, 0, 1, 0, 0};
  CHECK(ext4_fsck_run(&dev, &ro, malloc, free, host_log_fn, &st) == 4,
        "synth ro detects drift/dirty");
  CHECK(ext4_fsck_run(&dev, &force, malloc, free, host_log_fn, &st) == 1,
        "synth preen repairs drift/dirty/leak");
  CHECK(ext4_fsck_run(&dev, &fast, malloc, free, host_log_fn, &st) == 0,
        "synth clean after repair");

  wr16(sb + 0x38, 0x1234u);
  CHECK(ext4_fsck_run(&dev, &fast, malloc, free, host_log_fn, &st) == 1 &&
            st.used_backup_sb == 1,
        "synth backup SB restored");
  CHECK(ext4_fsck_run(&dev, &fast, malloc, free, host_log_fn, &st) == 0,
        "synth clean after backup restore");

  wr16(ino2 + 0x7C, rd16(ino2 + 0x7C) ^ 1u);
  CHECK(ext4_fsck_run(&dev, &force, malloc, free, host_log_fn, &st) == 4,
        "synth bad inode csum returns 4");
  update_inode_csum_host(sb, 2, ino2, 256);

  wr16(ino2 + 0x28, 0x1111u);
  update_inode_csum_host(sb, 2, ino2, 256);
  CHECK(ext4_fsck_run(&dev, &force, malloc, free, host_log_fn, &st) == 4,
        "synth bad extent magic returns 4");

  /* Restore extent magic, then corrupt dirent rec_len with valid dir tail csum */
  wr16(ino2 + 0x28, EXT4_EXT_MAGIC);
  update_inode_csum_host(sb, 2, ino2, 256);
  wr16(rb + 4, 5u);
  dcrc = ext4_crc32c(seed, le_ino, 4);
  dcrc = ext4_crc32c(dcrc, le_gen, 4);
  dcrc = ext4_crc32c(dcrc, rb, bs - 12u);
  wr32(tail + 8, dcrc);
  CHECK(ext4_fsck_run(&dev, &force, malloc, free, host_log_fn, &st) == 4,
        "synth bad dirent rec_len returns 4");

  /* Restore dirent rec_len & dir tail csum, then test synthetic JBD2 replay */
  wr16(rb + 4, 12u);
  dcrc = ext4_crc32c(seed, le_ino, 4);
  dcrc = ext4_crc32c(dcrc, le_gen, 4);
  dcrc = ext4_crc32c(dcrc, rb, bs - 12u);
  wr32(tail + 8, dcrc);

  /* Allocate blocks 10..25 (16 blocks) to inode 8 (journal) */
  for (uint32_t b = 9; b < 25; b++) bbm0[b >> 3] |= (uint8_t)(1u << (b & 7u));
  bbm0_csum = ext4_crc32c(seed, bbm0, bpg / 8u);
  wr16(gd0 + 0x18, (uint16_t)(bbm0_csum & 0xFFFFu));
  wr16(gd0 + 0x38, (uint16_t)(bbm0_csum >> 16));
  wr16(gd0 + 0x0C, 55u - 16u);
  gdt_update_csum(sb, 0, gd0);

  wr32(sb + 0x0C, 111u - 16u);
  wr32(sb + 0x5C, rd32(sb + 0x5C) | EXT3_FEATURE_COMPAT_HAS_JOURNAL);
  wr32(sb + 0xE0, 8u); /* s_journal_inum */
  sb_update_csum(sb);

  uint8_t *ino8 = disk + 5u * bs + 7u * 256u;
  wr16(ino8 + 0x00, EXT2_S_IFREG | 0600u);
  wr32(ino8 + 0x04, 16u * bs);
  wr16(ino8 + 0x1A, 1u);
  wr32(ino8 + 0x1C, 16u * 2u);
  wr32(ino8 + 0x20, EXT4_EXTENTS_FL);
  wr16(ino8 + 0x28 + 0, EXT4_EXT_MAGIC);
  wr16(ino8 + 0x28 + 2, 1u);
  wr16(ino8 + 0x28 + 4, 4u);
  wr16(ino8 + 0x28 + 6, 0u);
  wr32(ino8 + 0x28 + 12 + 0, 0u);
  wr16(ino8 + 0x28 + 12 + 4, 16u);
  wr32(ino8 + 0x28 + 12 + 8, 10u);
  wr32(ino8 + 0x64, 1u);
  wr16(ino8 + 0x80, 32u);
  update_inode_csum_host(sb, 8, ino8, 256);

  /* JBD2 superblock in block 10 (big-endian) */
  uint8_t *jsb = disk + 10u * bs;
  {
    uint32_t vals[8] = {JBD2_MAGIC_NUMBER, JBD2_SUPERBLOCK_V2, 0u, bs, 16u, 1u, 1u, 0u};
    for (int i = 0; i < 8; i++) {
      jsb[i * 4 + 0] = (uint8_t)(vals[i] >> 24);
      jsb[i * 4 + 1] = (uint8_t)(vals[i] >> 16);
      jsb[i * 4 + 2] = (uint8_t)(vals[i] >> 8);
      jsb[i * 4 + 3] = (uint8_t)vals[i];
    }
    uint32_t jinc = JBD2_FEATURE_INCOMPAT_REVOKE | JBD2_FEATURE_INCOMPAT_CSUM_V3;
    jsb[0x28] = (uint8_t)(jinc >> 24);
    jsb[0x29] = (uint8_t)(jinc >> 16);
    jsb[0x2A] = (uint8_t)(jinc >> 8);
    jsb[0x2B] = (uint8_t)jinc;
    for (int i = 0; i < 16; i++) jsb[0x30 + i] = (uint8_t)(0xB0 + i);
    jsb[0x50] = JBD2_CRC32C_CHKSUM;
    uint32_t jcs = ext4_crc32c(~0u, jsb, 1024);
    jsb[0xFC] = (uint8_t)(jcs >> 24);
    jsb[0xFD] = (uint8_t)(jcs >> 16);
    jsb[0xFE] = (uint8_t)(jcs >> 8);
    jsb[0xFF] = (uint8_t)jcs;
  }

  CHECK(ext4_fsck_run(&dev, &fast, malloc, free, host_log_fn, &st) == 0,
        "synth clean with journal");

  /* Commit a modified inode-table block 5 to journal ONLY */
  struct ext2_fs *jfs = calloc(1, sizeof(struct ext2_fs));
  CHECK(jfs != NULL, "calloc jfs");
  if (jfs) {
    jfs->alloc_buf = ext2_host_alloc;
    jfs->cache_cap = 32;
    CHECK(ext2_open_raw(jfs, &dev) == 0, "synth ext2_open_raw");
    CHECK(jbd2_init(jfs) == 0, "synth jbd2_init");
    uint8_t mod_itb[1024];
    memcpy(mod_itb, disk + 5u * bs, bs);
    uint8_t *m_ino2 = mod_itb + 256;
    uint32_t target_mtime = rd32(m_ino2 + 0x10) + 777u;
    wr32(m_ino2 + 0x10, target_mtime);
    update_inode_csum_host(sb, 2, m_ino2, 256);
    const uint8_t *jbufs[1] = {mod_itb};
    uint64_t jblks[1] = {5u};
    CHECK(jbd2_commit_blocks(jfs, jblks, jbufs, 1) == 0,
          "synth jbd2_commit_blocks");
    wr32(jfs->sb_raw + 0x60,
         rd32(jfs->sb_raw + 0x60) | EXT4_FEATURE_INCOMPAT_RECOVER);
    wr16(jfs->sb_raw + 0x3A, 0u);
    CHECK(ext2_write_sb(jfs) == 0, "synth crash sb");
    free_ext2_fs_host(jfs);

    struct ext4_fsck_opts replay_opts = {0, 1, 0, 1, 1};
    CHECK(ext4_fsck_run(&dev, &ro, malloc, free, host_log_fn, &st) == 4,
          "synth dirty journal ro returns 4");
    CHECK(ext4_fsck_run(&dev, &replay_opts, malloc, free, host_log_fn, &st) == 1 &&
              st.txns_replayed == 1 && st.was_dirty == 1 &&
              st.issues_unfixed == 0,
          "synth jbd2 replay fixed rc=1 txns=%u", st.txns_replayed);
    CHECK(rd32(ino2 + 0x10) == target_mtime, "synth replayed mtime landed");
    CHECK(ext4_fsck_run(&dev, &replay_opts, malloc, free, host_log_fn, &st) == 0,
          "synth clean after jbd2 replay");
  }

  /* Standalone test: bad GDT bg_checksum repair */
  wr16(gd0 + 0x1E, rd16(gd0 + 0x1E) ^ 0x5A5Au);
  CHECK(ext4_fsck_run(&dev, &ro, malloc, free, host_log_fn, &st) == 4,
        "synth ro detects bad gdt csum");
  CHECK(ext4_fsck_run(&dev, &fast, malloc, free, host_log_fn, &st) == 1 &&
            st.issues_unfixed == 0,
        "synth preen repairs bad gdt csum");
  CHECK(ext4_fsck_run(&dev, &fast, malloc, free, host_log_fn, &st) == 0,
        "synth clean after gdt csum repair");

  /* Standalone test: s_mnt_count >= s_max_mnt_count full check + reset */
  wr16(sb + 0x34, 20u);
  wr16(sb + 0x36, 20u);
  sb_update_csum(sb);
  CHECK(ext4_fsck_run(&dev, &fast, malloc, free, host_log_fn, &st) == 0,
        "synth mnt_count full check clean");
  CHECK(rd16(sb + 0x34) == 0u, "synth s_mnt_count reset to 0");

  /* Standalone test: zero-link orphan inode + s_last_orphan reclaim */
  /* Allocate inode 12 (idx 11 in group 0) owning block 30 (bit 29 in group 0) */
  ibm0[11 >> 3] |= (uint8_t)(1u << (11 & 7u));
  bbm0[29 >> 3] |= (uint8_t)(1u << (29 & 7u));
  uint8_t *ino12 = disk + 5u * bs + 11u * 256u;
  memset(ino12, 0, 256);
  wr16(ino12 + 0x00, EXT2_S_IFREG | 0644u);
  wr32(ino12 + 0x04, bs);
  wr32(ino12 + 0x14, 0u);
  wr16(ino12 + 0x1A, 0u); /* links = 0 */
  wr32(ino12 + 0x1C, 2u); /* 1 KiB = 2 sectors */
  wr32(ino12 + 0x20, EXT4_EXTENTS_FL);
  wr16(ino12 + 0x28 + 0, EXT4_EXT_MAGIC);
  wr16(ino12 + 0x28 + 2, 1u);
  wr16(ino12 + 0x28 + 4, 4u);
  wr16(ino12 + 0x28 + 6, 0u);
  wr32(ino12 + 0x28 + 12 + 0, 0u);
  wr16(ino12 + 0x28 + 12 + 4, 1u);
  wr32(ino12 + 0x28 + 12 + 8, 30u);
  wr32(ino12 + 0x64, 7u);
  wr16(ino12 + 0x80, 32u);
  update_inode_csum_host(sb, 12, ino12, 256);
  bbm0_csum = ext4_crc32c(seed, bbm0, bpg / 8u);
  uint32_t ibm0_csum_o = ext4_crc32c(seed, ibm0, ipg / 8u);
  wr16(gd0 + 0x18, (uint16_t)(bbm0_csum & 0xFFFFu));
  wr16(gd0 + 0x38, (uint16_t)(bbm0_csum >> 16));
  wr16(gd0 + 0x1A, (uint16_t)(ibm0_csum_o & 0xFFFFu));
  wr16(gd0 + 0x3A, (uint16_t)(ibm0_csum_o >> 16));
  wr16(gd0 + 0x0C, rd16(gd0 + 0x0C) - 1u);
  wr16(gd0 + 0x0E, rd16(gd0 + 0x0E) - 1u);
  gdt_update_csum(sb, 0, gd0);
  wr32(sb + 0x0C, rd32(sb + 0x0C) - 1u);
  wr32(sb + 0x10, rd32(sb + 0x10) - 1u);
  wr32(sb + 0xE8, 12u);
  wr16(sb + 0x3A, EXT2_VALID_FS | EXT4_ORPHAN_FS);
  sb_update_csum(sb);

  CHECK(ext4_fsck_run(&dev, &ro, malloc, free, host_log_fn, &st) == 4,
        "synth ro detects zero-link orphan");
  CHECK(ext4_fsck_run(&dev, &fast, malloc, free, host_log_fn, &st) == 1 &&
            st.orphans_reclaimed == 1 && st.issues_unfixed == 0,
        "synth preen reclaims orphan inode");
  CHECK(rd32(sb + 0xE8) == 0u, "synth s_last_orphan cleared");
  CHECK(((ibm0[11 >> 3] >> (11 & 7u)) & 1u) == 0 &&
            ((bbm0[29 >> 3] >> (29 & 7u)) & 1u) == 0,
        "synth orphan inode & block bits cleared");
  CHECK(ext4_fsck_run(&dev, &fast, malloc, free, host_log_fn, &st) == 0,
        "synth clean after orphan reclaim");

  free(disk);
}

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-v") == 0) verbose_logs = 1;
  }

  test_fat16_bpb_standalone();
  test_invalid_inputs_standalone();
  test_synthetic_ext4_standalone();

  if (find_tool(mke2fs_bin, sizeof(mke2fs_bin), "mke2fs") != 0 ||
      find_tool(e2fsck_bin, sizeof(e2fsck_bin), "e2fsck") != 0) {
    printf("SKIP ext4_fsck differential suite (mke2fs/e2fsck not installed)\n");
    printf("ext4_fsck_test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
  }

  snprintf(tmpdir, sizeof(tmpdir), "/tmp/ext4_fsck_test_%d", (int)getpid());
  if (mkdir(tmpdir, 0755) != 0) {
    perror("mkdir tmpdir");
    return 1;
  }

  char seed_dir[512];
  snprintf(seed_dir, sizeof(seed_dir), "%s/seed", tmpdir);
  mkdir(seed_dir, 0755);
  char sub_dir[512];
  snprintf(sub_dir, sizeof(sub_dir), "%s/dir", seed_dir);
  mkdir(sub_dir, 0755);

  char fpath[512];
  snprintf(fpath, sizeof(fpath), "%s/hello.txt", seed_dir);
  FILE *fp = fopen(fpath, "wb");
  fprintf(fp, "hello ext4 fsck world\n");
  fclose(fp);

  snprintf(fpath, sizeof(fpath), "%s/nested.bin", sub_dir);
  fp = fopen(fpath, "wb");
  for (int i = 0; i < 16384; i++) fputc((i * 37) & 0xFF, fp);
  fclose(fp);

  snprintf(fpath, sizeof(fpath), "%s/link_to_hello", seed_dir);
  (void)symlink("hello.txt", fpath);

  /* 136 MiB sparse ext4 image so group 1 exists with a real backup SB */
  char base_img[512];
  snprintf(base_img, sizeof(base_img), "%s/base.img", tmpdir);
  CHECK(make_base_ext4_image(base_img, 136, seed_dir) == 0, "mke2fs base");

  if (failures == 0) {
    test_clean_and_force(base_img);
    test_dirty_s_state(base_img);
    test_backup_sb_restore(base_img);
    test_free_count_drift_and_leak(base_img);
    test_bad_metadata_csum(base_img);
    test_corrupt_extent_and_dirent(base_img);
    test_jbd2_crash_replay(base_img);
    test_gdt_csum_repair(base_img);
    test_mnt_count_reset(base_img);
    test_orphan_inode_reclaim(base_img);
  }

  run_cmd("rm -rf %s", tmpdir);
  printf("ext4_fsck_test: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
