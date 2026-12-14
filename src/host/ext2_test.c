/*
 * ext2_test.c - host golden test for the ext2 core (src/kernel/ext2.c).
 *
 * The oracle is e2fsprogs, not this file: every image is made by mke2fs
 * (populated with `mke2fs -d` / debugfs), mutated through the driver, and
 * then judged by `e2fsck -fn` (must exit 0) and by `debugfs rdump` /
 * `debugfs stat` (must show exactly the tree and bytes the test wrote).
 * Corrupted images (bad rec_len, out-of-range block and indirect pointers,
 * a dirent naming a nonexistent inode, unknown features, a truncated device)
 * must fail with a clean -errno and never crash.
 *
 * Needs mke2fs, e2fsck, debugfs (Linux: e2fsprogs).  Without them the test
 * prints SKIP and exits 0 (macOS host_tests_portable); `make host_tests` on
 * linuxci has them, and the run log there is the evidence.
 */

#define _GNU_SOURCE
#include <dirent.h>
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

#include "ext2.h"
#include "ext4_fsck.h"
#include "crc32c.h"
#include "jbd2.h"
#include "part.h"

static int failures, checks;
static char tmpdir[256];
static char mke2fs_bin[128], e2fsck_bin[128], debugfs_bin[128];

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

/* ---- host services --------------------------------------------------- */

static int img_fd = -1;

static int dev_read(void *ctx, uint64_t sector, void *buf, uint32_t n) {
  (void)ctx;
  ssize_t r = pread(img_fd, buf, (size_t)n * 512, (off_t)(sector * 512));
  return r == (ssize_t)n * 512 ? 0 : -1;
}

/* cp/ext2w: a write log for the crash-prefix scenario (every device write in
 * order, split into 512-byte sectors' worth of blocks of the fs block size). */
struct wrec {
  uint64_t sector;
  uint32_t nsec;
  uint8_t *data;
};
static struct wrec *wlog;
static int wlog_n, wlog_cap, wlog_on;
static uint64_t dev_calls;

static void wlog_add(uint64_t sector, const void *buf, uint32_t n) {
  if (!wlog_on) return;
  if (wlog_n == wlog_cap) {
    wlog_cap = wlog_cap ? wlog_cap * 2 : 256;
    wlog = realloc(wlog, (size_t)wlog_cap * sizeof *wlog);
  }
  wlog[wlog_n].sector = sector;
  wlog[wlog_n].nsec = n;
  wlog[wlog_n].data = malloc((size_t)n * 512);
  memcpy(wlog[wlog_n].data, buf, (size_t)n * 512);
  wlog_n++;
}

static void wlog_clear(void) {
  for (int i = 0; i < wlog_n; i++) free(wlog[i].data);
  wlog_n = 0;
}

static int dev_write(void *ctx, uint64_t sector, const void *buf, uint32_t n) {
  (void)ctx;
  dev_calls++;
  wlog_add(sector, buf, n);
  ssize_t r = pwrite(img_fd, buf, (size_t)n * 512, (off_t)(sector * 512));
  return r == (ssize_t)n * 512 ? 0 : -1;
}

/* The vectored op (as the kernel's NVMe path offers it). */
static int dev_rwv(void *ctx, uint64_t sector, void *const *bufs, uint32_t nbuf,
                   uint32_t each, int wr) {
  (void)ctx;
  dev_calls++;
  for (uint32_t i = 0; i < nbuf; i++) {
    uint64_t sec = sector + (uint64_t)i * each;
    size_t len = (size_t)each * 512;
    if (wr) {
      wlog_add(sec, bufs[i], each);
      if (pwrite(img_fd, bufs[i], len, (off_t)(sec * 512)) != (ssize_t)len) return -1;
    } else if (pread(img_fd, bufs[i], len, (off_t)(sec * 512)) != (ssize_t)len) {
      return -1;
    }
  }
  return 0;
}

static void *host_alloc(uint32_t n) {
  void *p = 0;
  if (posix_memalign(&p, 4096, n) != 0) return 0;
  return p;
}

static uint32_t host_now(void) { return 1763000000u; }

static struct ext2_fs FS;

static int mount_img(const char *img, int ro, int cache) {
  if (img_fd >= 0) close(img_fd);
  img_fd = open(img, O_RDWR);
  if (img_fd < 0) return -EIO;
  struct stat st;
  fstat(img_fd, &st);
  struct ext2_dev d = {0, dev_read, dev_write, (uint64_t)st.st_size / 512, 0};
  /* cp/ext2w: the vectored path for the bigger caches, the per-block
     fallback for the tiny ones (both stay covered) */
  if (cache >= 64) d.rwv = dev_rwv;
  FS.now = host_now;
  FS.alloc_buf = host_alloc;
  FS.cache_cap = (uint32_t)cache;
  return ext2_mount(&FS, &d, ro);
}

static void umount_img(void) {
  if (FS.mounted && !FS.ro) {
    int r = ext2_umount(&FS);
    CHECK(r == 0, "umount rc=%d", r);
  }
  FS.mounted = 0;
  if (img_fd >= 0) close(img_fd);
  img_fd = -1;
}

static int run(const char *fmt, ...) {
  char cmd[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(cmd, sizeof cmd, fmt, ap);
  va_end(ap);
  int st = system(cmd);
  if (st == -1 || !WIFEXITED(st)) return 255;
  return WEXITSTATUS(st);
}

static int capture(char *out, size_t cap, const char *fmt, ...) {
  char cmd[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(cmd, sizeof cmd, fmt, ap);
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
  for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
    snprintf(dst, cap, "%s/%s", dirs[i], name);
    if (access(dst, X_OK) == 0) return 0;
  }
  return -1;
}

/* e2fsck -fn: exit 0 means "no problems found". */
static int fsck(const char *img, const char *what) {
  char out[16384];
  int rc = capture(out, sizeof out, "%s -fn %s 2>&1", e2fsck_bin, img);
  if (rc != 0) printf("---- e2fsck (%s) rc=%d ----\n%s----\n", what, rc, out);
  else {
    /* the last line is the summary ("... files, ... blocks") */
    char *last = out, *p;
    for (p = out; *p; p++)
      if (p[0] == '\n' && p[1]) last = p + 1;
    printf("  e2fsck -fn %s: rc=0  %s", what, last);
  }
  return rc;
}

/* ---- deterministic content -------------------------------------------- */

static void fill(uint8_t *b, size_t n, uint32_t seed) {
  uint32_t x = seed * 2654435761u + 1;
  for (size_t i = 0; i < n; i++) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    b[i] = (uint8_t)x;
  }
}

static int write_host_file(const char *path, const uint8_t *b, size_t n) {
  FILE *f = fopen(path, "wb");
  if (!f) return -1;
  size_t w = fwrite(b, 1, n, f);
  fclose(f);
  return w == n ? 0 : -1;
}

static uint8_t *read_host_file(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *b = malloc(sz > 0 ? (size_t)sz : 1);
  *n = fread(b, 1, (size_t)sz, f);
  fclose(f);
  return b;
}

/* ---- driver-side helpers ---------------------------------------------- */

static int res(const char *abs, int follow, struct ext2_res *r) {
  return ext2_resolve(&FS, "/EXT", abs, follow ? EXT2_RES_FOLLOW : 0, r);
}

static uint32_t ino_of(const char *abs) {
  struct ext2_res r;
  int rc = res(abs, 1, &r);
  return rc == 0 ? r.ino : 0;
}

/* create (or open) a file by path, write `n` bytes at `off`. */
static int put(const char *abs, uint64_t off, const uint8_t *b, size_t n) {
  struct ext2_res r;
  int rc = res(abs, 1, &r);
  uint32_t ino;
  if (rc == -ENOENT && r.parent) {
    rc = ext2_create(&FS, r.parent, r.name, r.name_len, 0644, &ino);
    if (rc) return rc;
  } else if (rc) {
    return rc;
  } else {
    ino = r.ino;
  }
  int64_t w = ext2_write(&FS, ino, off, b, n);
  return w == (int64_t)n ? 0 : (w < 0 ? (int)w : -EIO);
}

static int mkdir_p(const char *abs) {
  struct ext2_res r;
  int rc = res(abs, 1, &r);
  if (rc == 0) return 0;
  if (rc != -ENOENT || !r.parent) return rc;
  uint32_t ino;
  return ext2_mkdir(&FS, r.parent, r.name, r.name_len, 0755, &ino);
}

static int parent_of(const char *abs, uint32_t *dir, char *name, int *len) {
  struct ext2_res r;
  int rc = res(abs, 0, &r);
  if (rc != 0 && !(rc == -ENOENT && r.parent)) return rc;
  *dir = r.parent;
  memcpy(name, r.name, (size_t)r.name_len + 1);
  *len = r.name_len;
  return rc;
}

static int symlink_at(const char *abs, const char *target) {
  uint32_t dir, ino;
  char name[256];
  int len;
  int rc = parent_of(abs, &dir, name, &len);
  if (rc != -ENOENT) return rc == 0 ? -EEXIST : rc;
  return ext2_symlink(&FS, dir, name, len, target, (int)strlen(target), &ino);
}

static int unlink_at(const char *abs) {
  uint32_t dir;
  char name[256];
  int len;
  int rc = parent_of(abs, &dir, name, &len);
  if (rc) return rc;
  return ext2_unlink(&FS, dir, name, len);
}

static int rmdir_at(const char *abs) {
  uint32_t dir;
  char name[256];
  int len;
  int rc = parent_of(abs, &dir, name, &len);
  if (rc) return rc;
  return ext2_rmdir(&FS, dir, name, len);
}

static int rename_at(const char *a, const char *b) {
  uint32_t od, nd;
  char on[256], nn[256];
  int ol, nl;
  int rc = parent_of(a, &od, on, &ol);
  if (rc) return rc;
  rc = parent_of(b, &nd, nn, &nl);
  if (rc && rc != -ENOENT) return rc;
  return ext2_rename(&FS, od, on, ol, nd, nn, nl);
}

static int read_all(const char *abs, uint8_t *b, size_t cap, size_t *n) {
  uint32_t ino = ino_of(abs);
  if (!ino) return -ENOENT;
  int64_t r = ext2_read(&FS, ino, 0, b, cap);
  if (r < 0) return (int)r;
  *n = (size_t)r;
  return 0;
}

static int count_dir(const char *abs, int *n) {
  uint32_t dir = ino_of(abs);
  if (!dir) return -ENOENT;
  uint64_t pos = 0;
  uint32_t ino;
  uint8_t ft;
  char name[256];
  int nl, rc;
  *n = 0;
  while ((rc = ext2_readdir(&FS, dir, &pos, &ino, &ft, name, &nl)) == 1) (*n)++;
  return rc;
}

/* ---- expected tree (what debugfs must show after the mutations) --------- */

struct want {
  const char *path; /* relative to the fs root, no leading '/' */
  int kind;         /* 'f' file, 'd' dir, 'l' symlink, 'x' must not exist */
  uint32_t seed;    /* file content seed */
  size_t len;       /* file length (dense pattern) */
  const char *link; /* symlink target */
};

static int verify_rdump(const char *img, const struct want *w, int nw,
                        const char *what) {
  char out[256], dump[300];
  snprintf(dump, sizeof dump, "%s/rdump-%s", tmpdir, what);
  run("rm -rf %s && mkdir -p %s", dump, dump);
  /* rdump prints a chown warning per entry when not root: send everything
     to /dev/null (a short capture buffer would SIGPIPE debugfs mid-dump). */
  (void)out;
  run("%s -R 'rdump / %s' %s >/dev/null 2>&1", debugfs_bin, dump, img);
  int bad = 0;
  for (int i = 0; i < nw; i++) {
    char p[600];
    snprintf(p, sizeof p, "%s/%s", dump, w[i].path);
    struct stat st;
    int ex = lstat(p, &st) == 0;
    if (w[i].kind == 'x') {
      CHECK(!ex, "[%s] %s must be gone (debugfs)", what, w[i].path);
      bad += ex;
      continue;
    }
    CHECK(ex, "[%s] %s missing in debugfs rdump", what, w[i].path);
    if (!ex) {
      bad++;
      continue;
    }
    if (w[i].kind == 'd') {
      CHECK(S_ISDIR(st.st_mode), "[%s] %s not a dir", what, w[i].path);
    } else if (w[i].kind == 'l') {
      char t[4200];
      ssize_t n = readlink(p, t, sizeof t - 1);
      if (n >= 0) t[n] = 0;
      CHECK(S_ISLNK(st.st_mode) && n >= 0 && strcmp(t, w[i].link) == 0,
            "[%s] symlink %s -> '%s' (want '%s')", what, w[i].path,
            n >= 0 ? t : "?", w[i].link);
    } else {
      size_t n = 0;
      uint8_t *got = read_host_file(p, &n);
      uint8_t *exp = malloc(w[i].len ? w[i].len : 1);
      fill(exp, w[i].len, w[i].seed);
      int ok = got && n == w[i].len && memcmp(got, exp, n) == 0;
      CHECK(ok, "[%s] %s content (len %zu want %zu)", what, w[i].path, n,
            w[i].len);
      bad += !ok;
      free(got);
      free(exp);
    }
  }
  return bad;
}

/* debugfs "stat" field probe: the first number after `key`. */
static long dbg_stat_num(const char *img, const char *path, const char *key) {
  char out[8192];
  capture(out, sizeof out, "%s -R 'stat %s' %s 2>/dev/null", debugfs_bin, path,
          img);
  char *p = strstr(out, key);
  if (!p) return -1;
  p += strlen(key);
  while (*p == ' ') p++;
  return strtol(p, 0, 10);
}

/* ---- scenario 1: read a tree mke2fs -d built ---------------------------- */

#define SLOW_TARGET \
  "/EXT/dir1/sub/deeper/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"

static void make_src_tree(const char *src) {
  run("rm -rf %s && mkdir -p %s/dir1/sub/deeper %s/big", src, src, src);
  uint8_t *b = malloc(3 << 20);
  fill(b, 100000, 11);
  write_host_file(strcat(strcpy((char[400]){0}, src), "/file100k"), b, 100000);
  fill(b, 3 << 20, 12);
  write_host_file(strcat(strcpy((char[400]){0}, src), "/dir1/file3m"), b,
                  3 << 20);
  fill(b, 17, 13);
  write_host_file(strcat(strcpy((char[400]){0}, src), "/dir1/sub/deeper/tiny"),
                  b, 17);
  write_host_file(strcat(strcpy((char[400]){0}, src), "/empty"), b, 0);
  for (int i = 0; i < 300; i++) {
    char p[500];
    snprintf(p, sizeof p, "%s/big/entry_with_a_longish_name_%04d", src, i);
    fill(b, (size_t)i, 1000u + (uint32_t)i);
    write_host_file(p, b, (size_t)i);
  }
  free(b);
  run("ln -s dir1/file3m %s/fastlink", src);
  run("ln -s %s %s/slowlink", SLOW_TARGET, src);
  /* a sparse file: 1 byte at 40 MiB */
  run("dd if=/dev/zero of=%s/sparse bs=1 count=1 seek=41943040 status=none", src);
}

static void scenario_read(int bs, const char *features) {
  char img[300], src[300];
  snprintf(img, sizeof img, "%s/r%d.img", tmpdir, bs);
  snprintf(src, sizeof src, "%s/src", tmpdir);
  make_src_tree(src);
  run("rm -f %s && truncate -s 96M %s", img, img);
  int rc = run("%s -q -F -t ext2 -b %d %s -d %s %s >/dev/null 2>&1", mke2fs_bin,
               bs, features, src, img);
  CHECK(rc == 0, "mke2fs -d bs=%d rc=%d", bs, rc);
  printf("scenario read bs=%d %s\n", bs, features);
  rc = mount_img(img, 1, 64);
  CHECK(rc == 0, "mount rc=%d", rc);
  if (rc) return;
  char desc[200];
  ext2_describe(&FS, desc, sizeof desc);
  printf("  mounted: %s\n", desc);
  uint8_t *b = malloc(3 << 20), *e = malloc(3 << 20);
  size_t n = 0;
  rc = read_all("/EXT/file100k", b, 3 << 20, &n);
  fill(e, 100000, 11);
  CHECK(rc == 0 && n == 100000 && !memcmp(b, e, n), "file100k rc=%d n=%zu", rc,
        n);
  rc = read_all("/EXT/dir1/file3m", b, 3 << 20, &n);
  fill(e, 3 << 20, 12);
  CHECK(rc == 0 && n == (3u << 20) && !memcmp(b, e, n), "file3m rc=%d n=%zu",
        rc, n);
  rc = read_all("/EXT/fastlink", b, 3 << 20, &n);  /* follows the link */
  CHECK(rc == 0 && n == (3u << 20) && !memcmp(b, e, n), "fastlink follow");
  rc = read_all("/EXT/dir1/sub/deeper/tiny", b, 100, &n);
  fill(e, 17, 13);
  CHECK(rc == 0 && n == 17 && !memcmp(b, e, 17), "tiny");
  rc = read_all("/EXT/empty", b, 100, &n);
  CHECK(rc == 0 && n == 0, "empty");
  /* sparse: size 40 MiB + 1, zeros before the last byte */
  uint32_t si = ino_of("/EXT/sparse");
  struct ext2_stat st;
  rc = ext2_stat(&FS, si, &st);
  CHECK(rc == 0 && st.size == 41943041ull, "sparse size %llu",
        (unsigned long long)st.size);
  CHECK(st.blocks <= (uint64_t)4 * (bs / 512) + 64, "sparse blocks=%llu",
        (unsigned long long)st.blocks);
  int64_t rr = ext2_read(&FS, si, 41943040ull - 4096, b, 8192);
  int zeros = 1;
  for (int i = 0; i < 4096; i++) zeros &= b[i] == 0;
  CHECK(rr == 4097 && zeros && b[4096] == 0, "sparse read rr=%lld",
        (long long)rr);
  char t[300];
  struct ext2_res r;
  rc = res("/EXT/fastlink", 0, &r);
  int tl = rc == 0 ? ext2_readlink(&FS, r.ino, t, sizeof t) : rc;
  CHECK(tl == 11 && !memcmp(t, "dir1/file3m", 11), "readlink fast tl=%d", tl);
  rc = res("/EXT/slowlink", 0, &r);
  tl = rc == 0 ? ext2_readlink(&FS, r.ino, t, sizeof t) : rc;
  CHECK(tl == (int)strlen(SLOW_TARGET) && !memcmp(t, SLOW_TARGET, (size_t)tl),
        "readlink slow tl=%d", tl);
  /* the slow link points at a missing file inside the fs: ENOENT */
  rc = res("/EXT/slowlink", 1, &r);
  CHECK(rc == -ENOENT, "follow dangling slowlink rc=%d", rc);
  int cnt;
  rc = count_dir("/EXT/big", &cnt);
  CHECK(rc == 0 && cnt == 302, "big dir entries=%d rc=%d", cnt, rc);
  for (int i = 0; i < 300; i += 37) {
    char p[200];
    snprintf(p, sizeof p, "/EXT/big/entry_with_a_longish_name_%04d", i);
    rc = read_all(p, b, 1000, &n);
    fill(e, (size_t)i, 1000u + (uint32_t)i);
    CHECK(rc == 0 && n == (size_t)i && !memcmp(b, e, n), "%s", p);
  }
  CHECK(res("/EXT/nope/x", 0, &r) == -ENOENT && r.parent == 0, "missing dir");
  CHECK(res("/EXT/file100k/x", 0, &r) == -ENOTDIR, "file as dir");
  /* write must be refused on a read-only mount */
  CHECK(ext2_write(&FS, si, 0, "x", 1) == -EROFS, "ro write");
  free(b);
  free(e);
  umount_img();
}

/* ---- scenario 2: mutate, then judge with e2fsck + debugfs -------------- */

static void scenario_write(int bs, const char *features, int cache) {
  char img[300];
  snprintf(img, sizeof img, "%s/w%d.img", tmpdir, bs);
  run("rm -f %s && truncate -s 128M %s", img, img);
  int rc = run("%s -q -F -t ext2 -b %d %s %s >/dev/null 2>&1", mke2fs_bin, bs,
               features, img);
  CHECK(rc == 0, "mke2fs bs=%d", bs);
  /* seed some content from debugfs too, so we modify a tree we did not make */
  run("%s -w -R 'mkdir pre' %s >/dev/null 2>&1", debugfs_bin, img);
  run("%s -w -R 'mkdir pre/inner' %s >/dev/null 2>&1", debugfs_bin, img);
  printf("scenario write bs=%d %s cache=%d\n", bs, features, cache);
  rc = mount_img(img, 0, cache);
  CHECK(rc == 0 && !FS.ro, "mount rw rc=%d ro=%d", rc, FS.ro);
  if (rc) return;
  uint64_t free0 = FS.free_blocks;
  size_t big = (size_t)(bs == 1024 ? 1 : 2) * (1u << 20) + 12345;
  uint8_t *b = malloc(big + 8192);
  /* plain files, partial-block appends, multiple indirect levels */
  fill(b, 5000, 1);
  CHECK(put("/EXT/a.txt", 0, b, 5000) == 0, "put a.txt");
  fill(b, big, 2);
  CHECK(put("/EXT/big.bin", 0, b, 777) == 0, "put big head");
  CHECK(put("/EXT/big.bin", 777, b + 777, big - 777) == 0, "put big rest");
  CHECK(mkdir_p("/EXT/d1") == 0, "mkdir d1");
  CHECK(mkdir_p("/EXT/d1/d2") == 0, "mkdir d2");
  CHECK(mkdir_p("/EXT/d1/d2/d3") == 0, "mkdir d3");
  CHECK(mkdir_p("/EXT/d1") == 0, "mkdir exists ok (helper)");
  uint32_t dino;
  CHECK(ext2_mkdir(&FS, ino_of("/EXT"), "d1", 2, 0755, &dino) == -EEXIST,
        "mkdir EEXIST");
  fill(b, 3, 3);
  CHECK(put("/EXT/d1/d2/d3/leaf", 0, b, 3) == 0, "leaf");
  /* many entries: directory grows past one block, then half are removed */
  for (int i = 0; i < 400; i++) {
    char p[200];
    snprintf(p, sizeof p, "/EXT/many/f%03d_padding_padding_padding", i);
    if (i == 0) CHECK(mkdir_p("/EXT/many") == 0, "mkdir many");
    fill(b, (size_t)(i % 50), 500u + (uint32_t)i);
    rc = put(p, 0, b, (size_t)(i % 50));
    if (rc) {
      CHECK(0, "put %s rc=%d", p, rc);
      break;
    }
  }
  for (int i = 0; i < 400; i += 2) {
    char p[200];
    snprintf(p, sizeof p, "/EXT/many/f%03d_padding_padding_padding", i);
    rc = unlink_at(p);
    if (rc) {
      CHECK(0, "unlink %s rc=%d", p, rc);
      break;
    }
  }
  /* symlinks */
  CHECK(symlink_at("/EXT/fast", "d1/d2/d3/leaf") == 0, "symlink fast");
  char slow[200];
  memset(slow, 'z', 150);
  slow[150] = 0;
  CHECK(symlink_at("/EXT/slow", slow) == 0, "symlink slow");
  CHECK(symlink_at("/EXT/abs", "/EXT/d1") == 0, "symlink abs");
  CHECK(symlink_at("/EXT/out", "/NFS/game") == 0, "symlink out");
  CHECK(symlink_at("/EXT/up", "../CP/WINE") == 0, "symlink up");
  struct ext2_res r;
  rc = res("/EXT/abs/d2/d3/leaf", 1, &r);
  CHECK(rc == 0 && strcmp(r.path, "/EXT/d1/d2/d3/leaf") == 0,
        "abs link resolve rc=%d path=%s", rc, r.path);
  rc = res("/EXT/out/x", 1, &r);
  CHECK(rc == EXT2_EXTERNAL && strcmp(r.path, "/NFS/game/x") == 0,
        "external rc=%d path=%s", rc, r.path);
  rc = res("/EXT/up/bin", 1, &r);
  CHECK(rc == EXT2_EXTERNAL && strcmp(r.path, "/CP/WINE/bin") == 0,
        "escape rc=%d path=%s", rc, r.path);
  rc = res("/EXT/fast", 1, &r);
  CHECK(rc == 0 && r.ino == ino_of("/EXT/d1/d2/d3/leaf"), "fast follow");
  /* loops */
  CHECK(symlink_at("/EXT/loop1", "loop2") == 0, "loop1");
  CHECK(symlink_at("/EXT/loop2", "loop1") == 0, "loop2");
  CHECK(res("/EXT/loop1", 1, &r) == -ELOOP, "ELOOP");
  CHECK(unlink_at("/EXT/loop1") == 0 && unlink_at("/EXT/loop2") == 0,
        "unlink loops");
  /* sparse files: data far out (5 GiB) -> triple/double indirect */
  fill(b, 4096, 9);
  uint64_t far = 5ull << 30;
  CHECK(put("/EXT/sparse5g", far, b, 4096) == 0, "sparse at 5G");
  CHECK(put("/EXT/sparse5g", 3, b, 10) == 0, "sparse head");
  uint32_t sp = ino_of("/EXT/sparse5g");
  struct ext2_stat st;
  ext2_stat(&FS, sp, &st);
  CHECK(st.size == far + 4096, "sparse size %llu", (unsigned long long)st.size);
  uint8_t chk[4096];
  CHECK(ext2_read(&FS, sp, far, chk, 4096) == 4096 && !memcmp(chk, b, 4096),
        "sparse readback");
  CHECK(ext2_read(&FS, sp, far - 4096, chk, 4096) == 4096 && chk[0] == 0 &&
            chk[4095] == 0,
        "sparse hole zero");
  /* truncate: shrink into the middle of a block, regrow -> zeros */
  fill(b, 20000, 4);
  CHECK(put("/EXT/trunc", 0, b, 20000) == 0, "put trunc");
  uint32_t ti = ino_of("/EXT/trunc");
  CHECK(ext2_truncate(&FS, ti, 5001) == 0, "truncate 5001");
  CHECK(ext2_truncate(&FS, ti, 9000) == 0, "truncate up 9000");
  CHECK(ext2_read(&FS, ti, 0, chk, 4096) == 4096 && !memcmp(chk, b, 4096),
        "trunc head");
  uint8_t t2[5000];
  CHECK(ext2_read(&FS, ti, 5000, t2, 4000) == 4000 && t2[0] == b[5000] &&
            t2[1] == 0 && t2[3999] == 0,
        "trunc tail zero");
  /* the 5 GiB file shrunk to 1 byte gives every indirect block back */
  CHECK(ext2_truncate(&FS, sp, 1) == 0, "truncate sparse");
  ext2_stat(&FS, sp, &st);
  CHECK(st.blocks == (uint64_t)(bs / 512), "sparse blocks after trunc %llu",
        (unsigned long long)st.blocks);
  /* a second 5 GiB sparse file that STAYS (fsck walks the triple tree) */
  fill(b, 4096, 9);
  CHECK(put("/EXT/keep5g", far, b, 4096) == 0, "keep5g");
  /* rename: same dir, across dirs, over an existing file, dir over empty dir */
  fill(b, 100, 5);
  CHECK(put("/EXT/r1", 0, b, 100) == 0, "r1");
  CHECK(rename_at("/EXT/r1", "/EXT/r2") == 0, "rename same dir");
  CHECK(rename_at("/EXT/r2", "/EXT/d1/d2/r3") == 0, "rename across");
  fill(b, 50, 6);
  CHECK(put("/EXT/victim", 0, b, 50) == 0, "victim");
  fill(b, 100, 5);
  CHECK(rename_at("/EXT/d1/d2/r3", "/EXT/victim") == 0, "rename replace");
  CHECK(mkdir_p("/EXT/mvdir") == 0 && mkdir_p("/EXT/mvdir/child") == 0,
        "mvdir");
  fill(b, 7, 7);
  CHECK(put("/EXT/mvdir/child/f", 0, b, 7) == 0, "mvdir file");
  CHECK(mkdir_p("/EXT/d1/emptytarget") == 0, "empty target");
  CHECK(rename_at("/EXT/mvdir", "/EXT/d1/emptytarget") == 0,
        "rename dir over empty dir");
  CHECK(rename_at("/EXT/d1", "/EXT/d1/emptytarget/child/x") == -EINVAL,
        "rename into own subtree");
  CHECK(mkdir_p("/EXT/full") == 0 && put("/EXT/full/x", 0, b, 1) == 0, "full");
  CHECK(rename_at("/EXT/pre", "/EXT/full") == -ENOTEMPTY, "ENOTEMPTY");
  CHECK(rename_at("/EXT/a.txt", "/EXT/full") == -EISDIR, "EISDIR");
  CHECK(rename_at("/EXT/full", "/EXT/a.txt") == -ENOTDIR, "ENOTDIR");
  CHECK(rename_at("/EXT/pre/inner", "/EXT/inner2") == 0, "rename debugfs dir");
  /* hard link, then unlink one name */
  uint32_t hi = ino_of("/EXT/a.txt");
  CHECK(ext2_link(&FS, hi, ino_of("/EXT/d1"), "a_link", 6) == 0, "link");
  ext2_stat(&FS, hi, &st);
  CHECK(st.nlink == 2, "nlink 2");
  /* rmdir */
  CHECK(mkdir_p("/EXT/gone") == 0, "mkdir gone");
  CHECK(rmdir_at("/EXT/d1") == -ENOTEMPTY, "rmdir nonempty");
  CHECK(rmdir_at("/EXT/gone") == 0, "rmdir");
  CHECK(rmdir_at("/EXT/a.txt") == -ENOTDIR, "rmdir file");
  CHECK(unlink_at("/EXT/d1") == -EISDIR, "unlink dir");
  /* open-unlinked: freed at the last iput, not at unlink */
  fill(b, 9000, 8);
  CHECK(put("/EXT/tmpfile", 0, b, 9000) == 0, "tmpfile");
  uint32_t tmpi = ino_of("/EXT/tmpfile");
  uint64_t fb_before = FS.free_blocks;
  ext2_iget(&FS, tmpi);
  CHECK(unlink_at("/EXT/tmpfile") == 0, "unlink open");
  CHECK(FS.free_blocks == fb_before, "blocks kept while open");
  CHECK(ext2_read(&FS, tmpi, 0, chk, 100) == 100 && !memcmp(chk, b, 100),
        "read after unlink");
  ext2_iput(&FS, tmpi);
  CHECK(FS.free_blocks > fb_before, "freed at last close");
  /* rename-overwrite while pinned: old inode blocks kept until last iput */
  fill(b, 9000, 9);
  CHECK(put("/EXT/ren_old", 0, b, 9000) == 0, "ren_old");
  fill(chk, 4096, 10);
  CHECK(put("/EXT/ren_new", 0, chk, 4096) == 0, "ren_new");
  uint32_t oldi = ino_of("/EXT/ren_old");
  uint64_t fb_ren = FS.free_blocks;
  ext2_iget(&FS, oldi);
  CHECK(rename_at("/EXT/ren_new", "/EXT/ren_old") == 0, "rename overwrite pinned");
  CHECK(FS.free_blocks == fb_ren, "old blocks kept while pinned after rename");
  CHECK(ext2_read(&FS, oldi, 0, chk, 100) == 100 && !memcmp(chk, b, 100),
        "read old inode after rename overwrite");
  ext2_iput(&FS, oldi);
  CHECK(FS.free_blocks > fb_ren, "old inode freed after rename at last iput");
  /* name validation */
  uint32_t xi;
  char longname[300];
  memset(longname, 'n', 256);
  CHECK(ext2_create(&FS, ino_of("/EXT"), longname, 256, 0644, &xi) ==
            -ENAMETOOLONG,
        "ENAMETOOLONG");
  CHECK(ext2_create(&FS, ino_of("/EXT"), "a/b", 3, 0644, &xi) == -EINVAL,
        "slash in name");
  /* fill the disk: ENOSPC is a clean short write, fsck still clean after */
  {
    struct ext2_statfs sf;
    ext2_statfs(&FS, &sf);
    uint64_t room = sf.bfree * (uint64_t)bs;
    uint64_t want_bytes = room + (1u << 20);
    uint8_t *chunk = malloc(1 << 20);
    fill(chunk, 1 << 20, 77);
    uint32_t fi = 0;
    struct ext2_res fr;
    res("/EXT/filler", 0, &fr);
    ext2_create(&FS, fr.parent, fr.name, fr.name_len, 0644, &fi);
    uint64_t off = 0;
    int64_t w = 0;
    while (off < want_bytes) {
      w = ext2_write(&FS, fi, off, chunk, 1 << 20);
      if (w <= 0) break;
      off += (uint64_t)w;
      if (w < (1 << 20)) {
        w = ext2_write(&FS, fi, off, chunk, 1 << 20);
        break;
      }
    }
    CHECK(w == -ENOSPC, "ENOSPC at full (w=%lld off=%llu)", (long long)w,
          (unsigned long long)off);
    CHECK(FS.free_blocks == 0, "free 0 at full: %llu",
          (unsigned long long)FS.free_blocks);
    /* give it back */
    CHECK(unlink_at("/EXT/filler") == 0, "unlink filler");
    free(chunk);
  }
  CHECK(FS.corrupt == 0, "no corruption detected on a healthy image");
  uint64_t free1 = FS.free_blocks;
  umount_img();
  printf("  free blocks %llu -> %llu, dev reads %llu writes %llu\n",
         (unsigned long long)free0, (unsigned long long)free1,
         (unsigned long long)FS.st_dev_reads,
         (unsigned long long)FS.st_dev_writes);
  /* ---- the oracle ---- */
  CHECK(fsck(img, "after writes") == 0, "e2fsck clean after writes bs=%d", bs);
  char slowt[200];
  memset(slowt, 'z', 150);
  slowt[150] = 0;
  struct want w[] = {
      {"a.txt", 'f', 1, 5000, 0},
      {"big.bin", 'f', 2, big, 0},
      {"d1/d2/d3/leaf", 'f', 3, 3, 0},
      {"d1/a_link", 'f', 1, 5000, 0},
      {"victim", 'f', 5, 100, 0},
      {"d1/d2/r3", 'x', 0, 0, 0},
      {"r1", 'x', 0, 0, 0},
      {"r2", 'x', 0, 0, 0},
      {"mvdir", 'x', 0, 0, 0},
      {"d1/emptytarget/child/f", 'f', 7, 7, 0},
      {"inner2", 'd', 0, 0, 0},
      {"pre/inner", 'x', 0, 0, 0},
      {"gone", 'x', 0, 0, 0},
      {"tmpfile", 'x', 0, 0, 0},
      {"filler", 'x', 0, 0, 0},
      {"fast", 'l', 0, 0, "d1/d2/d3/leaf"},
      {"slow", 'l', 0, 0, slowt},
      {"abs", 'l', 0, 0, "/EXT/d1"},
      {"out", 'l', 0, 0, "/NFS/game"},
      {"up", 'l', 0, 0, "../CP/WINE"},
      {"many/f001_padding_padding_padding", 'f', 501, 1, 0},
      {"many/f399_padding_padding_padding", 'f', 899, 49, 0},
      {"many/f000_padding_padding_padding", 'x', 0, 0, 0},
      {"many/f398_padding_padding_padding", 'x', 0, 0, 0},
  };
  verify_rdump(img, w, (int)(sizeof w / sizeof w[0]), "write");
  long links = dbg_stat_num(img, "/a.txt", "Links:");
  CHECK(links == 2, "debugfs Links a.txt = %ld", links);
  long d1links = dbg_stat_num(img, "/d1", "Links:");
  CHECK(d1links == 4, "debugfs Links d1 = %ld (., .., d2, emptytarget)",
        d1links);
  long ksz = dbg_stat_num(img, "/keep5g", "Size:");
  CHECK(ksz == (long)(far + 4096), "debugfs Size keep5g = %ld", ksz);
  /* remount with the driver: everything persisted */
  rc = mount_img(img, 0, cache);
  CHECK(rc == 0, "remount rc=%d", rc);
  size_t n;
  fill(b, big, 2);
  CHECK(read_all("/EXT/big.bin", chk, sizeof chk, &n) == 0 && n == 4096 &&
            !memcmp(chk, b, 4096),
        "remount read");
  int cnt = 0;
  CHECK(count_dir("/EXT/many", &cnt) == 0 && cnt == 202, "many count %d", cnt);
  /* delete everything we made except the root: fsck must still be clean */
  CHECK(unlink_at("/EXT/big.bin") == 0 && unlink_at("/EXT/keep5g") == 0,
        "cleanup unlinks");
  for (int i = 1; i < 400; i += 2) {
    char p[200];
    snprintf(p, sizeof p, "/EXT/many/f%03d_padding_padding_padding", i);
    if (unlink_at(p)) {
      CHECK(0, "unlink %s", p);
      break;
    }
  }
  CHECK(rmdir_at("/EXT/many") == 0, "rmdir many");
  /* Stale writeback / truncate against a deleted inode must fail with -ENOENT
   * and never allocate orphan blocks on the freed inode. */
  {
    struct ext2_res sr;
    uint32_t sino = 0;
    CHECK(res("/EXT/stale_wb", 0, &sr) == -ENOENT, "stale_wb absent");
    CHECK(ext2_create(&FS, sr.parent, sr.name, sr.name_len, 0644, &sino) == 0,
          "create stale_wb");
    CHECK(ext2_write(&FS, sino, 0, b, 4096) == 4096, "write stale_wb");
    CHECK(unlink_at("/EXT/stale_wb") == 0, "unlink stale_wb");
    CHECK(ext2_write(&FS, sino, 0, b, 4096) == -ENOENT,
          "write to deleted inode rejected with -ENOENT");
    CHECK(ext2_truncate(&FS, sino, 8192) == -ENOENT,
          "truncate on deleted inode rejected with -ENOENT");
  }
  umount_img();
  CHECK(fsck(img, "after cleanup") == 0, "e2fsck clean after cleanup bs=%d", bs);
  free(b);
}

/* ---- scenario 3: dir_index directories made by e2fsck -D --------------- */

static void scenario_htree(void) {
  char img[300], src[300];
  snprintf(img, sizeof img, "%s/h.img", tmpdir);
  snprintf(src, sizeof src, "%s/hsrc", tmpdir);
  run("rm -rf %s && mkdir -p %s/hdir", src, src);
  for (int i = 0; i < 600; i++) {
    char p[400];
    snprintf(p, sizeof p, "%s/hdir/name_%04d_xxxxxxxxxxxxxxxxxxxxxxxx", src, i);
    write_host_file(p, (const uint8_t *)"h", 1);
  }
  run("rm -f %s && truncate -s 64M %s", img, img);
  CHECK(run("%s -q -F -t ext2 -b 1024 -d %s %s >/dev/null 2>&1", mke2fs_bin,
            src, img) == 0,
        "mke2fs htree");
  /* -D builds hash-tree indexes for multi-block directories */
  run("%s -fyD %s >/dev/null 2>&1", e2fsck_bin, img);
  long flags = 0;
  {
    char out[8192];
    capture(out, sizeof out, "%s -R 'stat /hdir' %s 2>/dev/null", debugfs_bin,
            img);
    char *p = strstr(out, "Flags: 0x");
    if (p) flags = strtol(p + 9, 0, 16);
  }
  printf("scenario htree: /hdir flags=0x%lx (INDEX_FL=0x1000)\n", flags);
  CHECK(flags & 0x1000, "e2fsck -D produced an indexed dir");
  CHECK(mount_img(img, 0, 64) == 0, "mount htree");
  int cnt = 0;
  CHECK(count_dir("/EXT/hdir", &cnt) == 0 && cnt == 602, "htree readdir %d",
        cnt);
  CHECK(ino_of("/EXT/hdir/name_0599_xxxxxxxxxxxxxxxxxxxxxxxx") != 0,
        "htree lookup");
  for (int i = 0; i < 600; i += 3) {
    char p[200];
    snprintf(p, sizeof p, "/EXT/hdir/name_%04d_xxxxxxxxxxxxxxxxxxxxxxxx", i);
    if (unlink_at(p)) {
      CHECK(0, "htree unlink %d", i);
      break;
    }
  }
  CHECK(put("/EXT/hdir/added_after_index", 0, (const uint8_t *)"abc", 3) == 0,
        "htree add");
  umount_img();
  CHECK(fsck(img, "htree modified") == 0, "e2fsck clean after modifying htree dir");
  {
    char out[8192];
    capture(out, sizeof out, "%s -R 'stat /hdir' %s 2>/dev/null", debugfs_bin,
            img);
    char *p = strstr(out, "Flags: 0x");
    flags = p ? strtol(p + 9, 0, 16) : -1;
  }
  CHECK(flags >= 0 && !(flags & 0x1000), "INDEX_FL cleared on write (0x%lx)",
        flags);
}

/* ---- scenario: setattr (cp/ext2b: chmod/chown/utimensat) ---------------- */

/* debugfs `stat <path>` field -> number.  `key` like "Mode:" / "User:" /
   "atime: 0x" (hex). */
static long dbg_field(const char *img, const char *path, const char *key,
                      int hex) {
  char out[8192];
  capture(out, sizeof out, "%s -R 'stat %s' %s 2>/dev/null", debugfs_bin, path,
          img);
  char *p = strstr(out, key);
  if (!p) return -1;
  p += strlen(key);
  while (*p == ' ') p++;
  return strtol(p, 0, hex ? 16 : (key[0] == 'M' ? 8 : 10));
}

static void scenario_setattr(int bs, int isize) {
  char img[300];
  snprintf(img, sizeof img, "%s/sa%d.img", tmpdir, bs);
  run("rm -f %s && truncate -s 32M %s", img, img);
  CHECK(run("%s -q -F -t ext2 -b %d -I %d -O ^dir_index %s >/dev/null 2>&1",
            mke2fs_bin, bs, isize, img) == 0,
        "mke2fs setattr bs=%d", bs);
  printf("scenario setattr bs=%d inode=%d\n", bs, isize);
  CHECK(mount_img(img, 0, 32) == 0, "mount setattr");
  CHECK(mkdir_p("/EXT/sa") == 0, "mkdir sa");
  CHECK(put("/EXT/sa/f", 0, (const uint8_t *)"data", 4) == 0, "put f");
  CHECK(mkdir_p("/EXT/sa/d") == 0, "mkdir d");
  CHECK(symlink_at("/EXT/sa/l", "f") == 0, "symlink l");
  uint32_t fi = ino_of("/EXT/sa/f"), di = ino_of("/EXT/sa/d");
  struct ext2_res lr;
  CHECK(res("/EXT/sa/l", 0, &lr) == 0, "resolve l nofollow");
  uint32_t li = lr.ino;
  struct ext2_stat st;
  struct ext2_attr a;

  /* chmod: permission bits replaced, type kept, ctime = now */
  memset(&a, 0, sizeof a);
  a.valid = EXT2_ATTR_MODE;
  a.mode = 0104751; /* type bits in the request are ignored */
  CHECK(ext2_setattr(&FS, fi, &a) == 0, "chmod f");
  CHECK(ext2_stat(&FS, fi, &st) == 0 && st.mode == (EXT2_S_IFREG | 04751),
        "mode 0%o", st.mode);
  CHECK(st.ctime == host_now(), "ctime now %u", st.ctime);
  /* chown of a regular file: S_ISUID dropped; S_ISGID dropped with S_IXGRP */
  a.valid = EXT2_ATTR_MODE;
  a.mode = 06751;
  CHECK(ext2_setattr(&FS, fi, &a) == 0, "chmod 06751");
  memset(&a, 0, sizeof a);
  a.valid = EXT2_ATTR_UID | EXT2_ATTR_GID;
  a.uid = 70000; /* > 16 bits: needs the osd2 high half */
  a.gid = 1001;
  CHECK(ext2_setattr(&FS, fi, &a) == 0, "chown f");
  CHECK(ext2_stat(&FS, fi, &st) == 0 && st.uid == 70000 && st.gid == 1001 &&
            st.mode == (EXT2_S_IFREG | 0751),
        "chown f uid=%u gid=%u mode=0%o", st.uid, st.gid, st.mode);
  /* a directory keeps S_ISGID/sticky across chown */
  a.valid = EXT2_ATTR_MODE;
  a.mode = 03775;
  CHECK(ext2_setattr(&FS, di, &a) == 0, "chmod d");
  a.valid = EXT2_ATTR_GID;
  a.gid = 50;
  CHECK(ext2_setattr(&FS, di, &a) == 0, "chgrp d");
  CHECK(ext2_stat(&FS, di, &st) == 0 && st.mode == (EXT2_S_IFDIR | 03775) &&
            st.gid == 50,
        "dir mode 0%o gid %u", st.mode, st.gid);
  /* lchown changes the link inode, not its target */
  a.valid = EXT2_ATTR_UID;
  a.uid = 5;
  CHECK(ext2_setattr(&FS, li, &a) == 0, "lchown l");
  CHECK(ext2_stat(&FS, li, &st) == 0 && st.uid == 5, "link uid %u", st.uid);
  CHECK(ext2_stat(&FS, fi, &st) == 0 && st.uid == 70000, "target uid kept");
  /* times: explicit, negative (pre-1970), clamped, now; omitted keeps */
  memset(&a, 0, sizeof a);
  a.valid = EXT2_ATTR_ATIME | EXT2_ATTR_MTIME;
  a.atime = 1000000000;
  a.mtime = 1234567890;
  CHECK(ext2_setattr(&FS, fi, &a) == 0, "utimes f");
  CHECK(ext2_stat(&FS, fi, &st) == 0 && st.atime == 1000000000u &&
            st.mtime == 1234567890u,
        "times %u %u", st.atime, st.mtime);
  a.valid = EXT2_ATTR_MTIME;
  a.mtime = -86400;
  CHECK(ext2_setattr(&FS, di, &a) == 0, "negative mtime d");
  CHECK(ext2_stat(&FS, di, &st) == 0 && (int32_t)st.mtime == -86400,
        "negative mtime %d", (int32_t)st.mtime);
  a.valid = EXT2_ATTR_ATIME_NOW;
  a.atime = 0;
  CHECK(ext2_setattr(&FS, di, &a) == 0 && ext2_stat(&FS, di, &st) == 0 &&
            st.atime == host_now() && (int32_t)st.mtime == -86400,
        "atime now, mtime kept");
  a.valid = EXT2_ATTR_ATIME;
  a.atime = (int64_t)1 << 40;
  CHECK(ext2_setattr(&FS, li, &a) == 0 && ext2_stat(&FS, li, &st) == 0 &&
            st.atime == 0x7FFFFFFFu,
        "clamped atime 0x%x", st.atime);
  a.valid = 0;
  CHECK(ext2_setattr(&FS, fi, &a) == 0, "empty setattr is a no-op");
  umount_img();
  CHECK(fsck(img, "setattr") == 0, "e2fsck clean after setattr");
  /* the oracle: debugfs reads the same values back from the image */
  long m = dbg_field(img, "/sa/f", "Mode:", 0);
  long u = dbg_field(img, "/sa/f", "User:", 0);
  long g = dbg_field(img, "/sa/f", "Group:", 0);
  long at = dbg_field(img, "/sa/f", "atime: 0x", 1);
  long mt = dbg_field(img, "/sa/f", "mtime: 0x", 1);
  printf("  debugfs /sa/f: Mode 0%lo User %ld Group %ld atime 0x%lx mtime 0x%lx\n",
         m, u, g, at, mt);
  CHECK(m == 0751 && u == 70000 && g == 1001, "debugfs f mode/owner");
  CHECK(at == 1000000000L && mt == 1234567890L, "debugfs f times");
  long dm = dbg_field(img, "/sa/d", "Mode:", 0);
  long dmt = dbg_field(img, "/sa/d", "mtime: 0x", 1);
  printf("  debugfs /sa/d: Mode 0%lo mtime 0x%lx\n", dm, dmt);
  CHECK(dm == 03775 && dmt == 0xFFFEAE80L, "debugfs d mode/mtime");
  CHECK(dbg_field(img, "/sa/l", "User:", 0) == 5, "debugfs link owner");
  /* read-only mount refuses */
  CHECK(mount_img(img, 1, 32) == 0, "mount ro");
  a.valid = EXT2_ATTR_MODE;
  a.mode = 0600;
  CHECK(ext2_setattr(&FS, ino_of("/EXT/sa/f"), &a) == -EROFS, "ro EROFS");
  umount_img();
}

/* ---- scenario: paths longer than the old 256-byte VFS_PATH_MAX ---------- */

static void scenario_longpath(void) {
  char img[300];
  snprintf(img, sizeof img, "%s/lp.img", tmpdir);
  run("rm -f %s && truncate -s 16M %s", img, img);
  CHECK(run("%s -q -F -t ext2 -b 4096 %s >/dev/null 2>&1", mke2fs_bin, img) == 0,
        "mke2fs longpath");
  printf("scenario longpath (EXT2_PATH_MAX=%d)\n", EXT2_PATH_MAX);
  CHECK(mount_img(img, 0, 32) == 0, "mount longpath");
  /* 12 components of 50 bytes: a ~620-byte path */
  char path[EXT2_PATH_MAX + 64];
  int n = snprintf(path, sizeof path, "/EXT");
  for (int i = 0; i < 12; i++) {
    n += snprintf(path + n, sizeof path - (size_t)n,
                  "/d%02d_abcdefghijklmnopqrstuvwxyz_0123456789_ABCDEFGHI", i);
    CHECK(mkdir_p(path) == 0, "mkdir depth %d", i);
  }
  n += snprintf(path + n, sizeof path - (size_t)n, "/leaf.txt");
  printf("  long path length %d\n", n);
  CHECK(n > 600, "path is > 600 bytes");
  CHECK(put(path, 0, (const uint8_t *)"deep", 4) == 0, "put long-path file");
  struct ext2_res r;
  CHECK(res(path, 1, &r) == 0 && strcmp(r.path, path) == 0,
        "resolve long path (canonical form round-trips)");
  /* a ".." inside a long path */
  char dd[EXT2_PATH_MAX + 64];
  snprintf(dd, sizeof dd, "%s/../leaf.txt", path);
  CHECK(res(dd, 1, &r) == 0 && strcmp(r.path, path) == 0, "long path with ..");
  /* past EXT2_PATH_MAX: refused, never truncated */
  char toolong[EXT2_PATH_MAX + 200];
  int k = snprintf(toolong, sizeof toolong, "%s", path);
  while (k < EXT2_PATH_MAX + 20) toolong[k++] = 'x';
  toolong[k] = '\0';
  CHECK(res(toolong, 1, &r) == -ENAMETOOLONG, "over-long path ENAMETOOLONG");
  umount_img();
  CHECK(fsck(img, "longpath") == 0, "e2fsck clean after long paths");
  char out[4096];
  char dpath[EXT2_PATH_MAX + 64];
  snprintf(dpath, sizeof dpath, "%s", path + 4); /* strip /EXT */
  capture(out, sizeof out, "%s -R 'cat %s' %s 2>/dev/null", debugfs_bin, dpath,
          img);
  CHECK(strcmp(out, "deep") == 0, "debugfs cat long path = '%s'", out);
}

/* ---- scenario 4: corrupted / unsupported images must fail cleanly ------- */

static uint32_t dbg_first_block(const char *img, const char *path) {
  char out[4096];
  capture(out, sizeof out, "%s -R 'blocks %s' %s 2>/dev/null", debugfs_bin,
          path, img);
  return (uint32_t)strtoul(out, 0, 10);
}

static void patch_bytes(const char *img, uint64_t off, const void *b,
                        size_t n) {
  int fd = open(img, O_RDWR);
  if (fd < 0) return;
  ssize_t w = pwrite(fd, b, n, (off_t)off);
  (void)w;
  close(fd);
}

static void scenario_corrupt(void) {
  char base[300], img[300], src[300];
  snprintf(base, sizeof base, "%s/c-base.img", tmpdir);
  snprintf(img, sizeof img, "%s/c.img", tmpdir);
  snprintf(src, sizeof src, "%s/csrc", tmpdir);
  run("rm -rf %s && mkdir -p %s/dir %s/dir2", src, src, src);
  uint8_t *b = malloc(200000);
  fill(b, 200000, 21);
  char p[400];
  snprintf(p, sizeof p, "%s/file", src);
  write_host_file(p, b, 200000);
  snprintf(p, sizeof p, "%s/dir/inner", src);
  write_host_file(p, b, 10);
  snprintf(p, sizeof p, "%s/dir2/ok", src);
  write_host_file(p, b, 10);
  run("rm -f %s && truncate -s 32M %s", base, base);
  CHECK(run("%s -q -F -t ext2 -b 4096 -d %s %s >/dev/null 2>&1", mke2fs_bin,
            src, base) == 0,
        "mke2fs corrupt base");
  printf("scenario corrupt\n");
  struct ext2_res r;
  uint8_t buf[4096];

  /* (a) bad rec_len in /dir's first block */
  run("cp %s %s", base, img);
  uint32_t dblk = dbg_first_block(img, "/dir");
  uint8_t bad[2] = {3, 0}; /* rec_len 3: not a multiple of 4, < 8 */
  patch_bytes(img, (uint64_t)dblk * 4096 + 4, bad, 2);
  CHECK(mount_img(img, 0, 32) == 0, "mount (a)");
  CHECK(res("/EXT/dir/inner", 0, &r) == -EIO, "bad rec_len lookup -> EIO");
  {
    uint64_t pos = 0;
    uint32_t ino;
    uint8_t ft;
    char nm[256];
    int nl;
    int rc = ext2_readdir(&FS, ino_of("/EXT/dir") ? ino_of("/EXT/dir") : 0,
                          &pos, &ino, &ft, nm, &nl);
    CHECK(rc == -EIO, "bad rec_len readdir rc=%d", rc);
  }
  CHECK(ino_of("/EXT/dir2/ok") != 0, "other dirs still readable");
  CHECK(FS.corrupt == 1, "corrupt flag set");
  umount_img();

  /* (b) rec_len running past the block end */
  run("cp %s %s", base, img);
  uint8_t past[2] = {0x00, 0x20}; /* 8192 > 4096 */
  patch_bytes(img, (uint64_t)dblk * 4096 + 4, past, 2);
  CHECK(mount_img(img, 1, 32) == 0, "mount (b)");
  CHECK(res("/EXT/dir/inner", 0, &r) == -EIO, "rec_len past block -> EIO");
  umount_img();

  /* (c) out-of-range direct block pointer in a file */
  run("cp %s %s", base, img);
  run("%s -w -R 'sif /file block[0] 4000000' %s >/dev/null 2>&1", debugfs_bin,
      img);
  CHECK(mount_img(img, 1, 32) == 0, "mount (c)");
  {
    uint32_t fi = ino_of("/EXT/file");
    int64_t rr = ext2_read(&FS, fi, 0, buf, 4096);
    CHECK(rr == -EIO, "bad block[0] read -> %lld", (long long)rr);
    rr = ext2_read(&FS, fi, 4096, buf, 4096);
    CHECK(rr == 4096 && !memcmp(buf, b + 4096, 4096), "block[1] still fine");
  }
  umount_img();

  /* (d) out-of-range single-indirect pointer (file has > 12 blocks) */
  run("cp %s %s", base, img);
  run("%s -w -R 'sif /file block[IND] 4000001' %s >/dev/null 2>&1",
      debugfs_bin, img);
  CHECK(mount_img(img, 0, 32) == 0, "mount (d)");
  {
    uint32_t fi = ino_of("/EXT/file");
    int64_t rr = ext2_read(&FS, fi, 13 * 4096, buf, 4096);
    CHECK(rr == -EIO, "bad IND read -> %lld", (long long)rr);
    rr = ext2_write(&FS, fi, 13 * 4096, buf, 4096);
    CHECK(rr == -EIO, "bad IND write -> %lld", (long long)rr);
    CHECK(ext2_truncate(&FS, fi, 0) == -EIO, "bad IND truncate -> EIO");
  }
  umount_img();

  /* (e) a dirent naming an inode beyond s_inodes_count */
  run("cp %s %s", base, img);
  uint8_t huge[4] = {0xF0, 0xFF, 0xFF, 0x0F};
  /* third entry of /dir (".", ".." are 12 bytes each) is "inner" */
  patch_bytes(img, (uint64_t)dblk * 4096 + 24, huge, 4);
  CHECK(mount_img(img, 1, 32) == 0, "mount (e)");
  CHECK(res("/EXT/dir/inner", 0, &r) == -EIO, "dirent ino out of range -> EIO");
  umount_img();

  /* (f) bad magic */
  run("cp %s %s", base, img);
  uint8_t zero2[2] = {0, 0};
  patch_bytes(img, 1024 + 56, zero2, 2);
  CHECK(mount_img(img, 0, 32) == -EINVAL, "bad magic -> EINVAL");

  /* (g) INCOMPAT_EXTENTS mounts rw; unsupported INCOMPAT (e.g. inline_data 0x8000) refuses */
  run("cp %s %s", base, img);
  run("%s -w -R 'feature extent' %s >/dev/null 2>&1", debugfs_bin, img);
  CHECK(mount_img(img, 0, 32) == 0 && FS.ro == 0, "INCOMPAT extent -> rw");
  umount_img();
  run("cp %s %s", base, img);
  {
    uint8_t bad_incompat[4] = {0x02, 0x80, 0x00, 0x00}; /* FILETYPE | INLINE_DATA (0x8000) */
    patch_bytes(img, 1024 + 96, bad_incompat, 4);
  }
  CHECK(mount_img(img, 0, 32) == -ENOTSUP, "unknown INCOMPAT inline_data -> ENOTSUP");

  /* (h) supported RO_COMPAT (huge_file) mounts rw; unknown RO_COMPAT mounts read-only */
  run("cp %s %s", base, img);
  run("%s -w -R 'feature huge_file' %s >/dev/null 2>&1", debugfs_bin, img);
  CHECK(mount_img(img, 0, 32) == 0 && FS.ro == 0, "RO_COMPAT huge_file -> rw");
  umount_img();
  run("cp %s %s", base, img);
  {
    uint8_t bad_ro[4] = {0x03, 0x20, 0x00, 0x00}; /* SPARSE_SUPER | LARGE_FILE | PROJECT (0x2000) */
    patch_bytes(img, 1024 + 100, bad_ro, 4);
  }
  CHECK(mount_img(img, 0, 32) == 0 && FS.ro == 1, "unknown RO_COMPAT project -> ro");
  CHECK(ino_of("/EXT/file") != 0, "ro mount still reads");
  CHECK(put("/EXT/newfile", 0, buf, 1) == -EROFS, "ro create -> EROFS");
  umount_img();

  /* (i) truncated device */
  run("cp %s %s && truncate -s 8M %s", base, img, img);
  CHECK(mount_img(img, 0, 32) == -EINVAL, "short device -> EINVAL");

  /* (j) group descriptor pointing outside the fs */
  run("cp %s %s", base, img);
  uint8_t gbad[4] = {0xFF, 0xFF, 0xFF, 0x7F};
  patch_bytes(img, 4096 + 8, gbad, 4); /* bg_inode_table of group 0 */
  CHECK(mount_img(img, 0, 32) == -EINVAL, "bad gd -> EINVAL");

  /* (k) indirect block full of garbage pointers: truncate must not free
     random blocks (refuses with EIO, bitmaps untouched) */
  run("cp %s %s", base, img);
  {
    char out[4096];
    capture(out, sizeof out, "%s -R 'stat /file' %s 2>/dev/null | grep -o '(IND):[0-9]*'",
            debugfs_bin, img);
    char *c = strchr(out, ':');
    uint32_t ind = c ? (uint32_t)strtoul(c + 1, 0, 10) : 0;
    CHECK(ind != 0, "found IND block");
    uint8_t g[4096];
    for (int i = 0; i < 4096; i += 4) {
      g[i] = 0x10;
      g[i + 1] = 0x27;
      g[i + 2] = 0x5A;
      g[i + 3] = 0x00; /* 5908240 > blocks_count */
    }
    if (ind) patch_bytes(img, (uint64_t)ind * 4096, g, 4096);
    CHECK(mount_img(img, 0, 32) == 0, "mount (k)");
    uint64_t fb = FS.free_blocks;
    uint32_t fi = ino_of("/EXT/file");
    CHECK(ext2_read(&FS, fi, 20 * 4096, buf, 4096) == -EIO, "garbage IND read");
    CHECK(ext2_truncate(&FS, fi, 0) == -EIO, "garbage IND truncate -> EIO");
    CHECK(FS.free_blocks >= fb, "no bogus frees");
    umount_img();
  }
  free(b);
}

/* ---- scenario 5: a 1 KiB fs with a file > 4 GiB of LOGICAL size and data
   in the triple-indirect range (1 KiB: triple starts at ~64.3 MiB) -------- */

static void scenario_large_1k(void) {
  char img[300];
  snprintf(img, sizeof img, "%s/l1k.img", tmpdir);
  run("rm -f %s && truncate -s 48M %s", img, img);
  CHECK(run("%s -q -F -t ext2 -b 1024 -O ^large_file %s >/dev/null 2>&1",
            mke2fs_bin, img) == 0,
        "mke2fs 1k");
  printf("scenario large-file bs=1024 (large_file initially off)\n");
  CHECK(mount_img(img, 0, 128) == 0, "mount 1k");
  CHECK(!(FS.feat_ro & EXT2_FEATURE_RO_COMPAT_LARGE_FILE), "large_file off");
  uint8_t b[3000];
  fill(b, sizeof b, 31);
  uint64_t offs[] = {7 * 1024, 20 * 1024 + 7, 300 * 1024, 70ull << 20,
                     (4ull << 30) + 123, 9ull << 30};
  for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++)
    CHECK(put("/EXT/huge", offs[i], b, sizeof b) == 0, "put @%llu",
          (unsigned long long)offs[i]);
  CHECK(FS.feat_ro & EXT2_FEATURE_RO_COMPAT_LARGE_FILE, "large_file set");
  uint32_t hi = ino_of("/EXT/huge");
  uint8_t c[3000];
  for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++)
    CHECK(ext2_read(&FS, hi, offs[i], c, sizeof c) == (int64_t)sizeof c &&
              !memcmp(c, b, sizeof c),
          "read @%llu", (unsigned long long)offs[i]);
  /* past the 1 KiB geometry's maximum: EFBIG */
  CHECK(ext2_write(&FS, hi, 17ull << 30, b, 10) == -EFBIG, "EFBIG");
  umount_img();
  CHECK(fsck(img, "1k large") == 0, "e2fsck clean 1k large file");
  long sz = dbg_stat_num(img, "/huge", "Size:");
  CHECK(sz == (long)((9ull << 30) + 3000), "debugfs size %ld", sz);
  /* debugfs's own block map (bmap) of the triple-indirect tail, read
     straight from the image: an oracle independent of the driver's bmap. */
  int ok = 1;
  int fd = open(img, O_RDONLY);
  for (uint64_t k = 0; k < 3; k++) {
    char out[256];
    uint64_t lblk = ((9ull << 30) >> 10) + k;
    capture(out, sizeof out, "%s -R 'bmap /huge %llu' %s 2>/dev/null",
            debugfs_bin, (unsigned long long)lblk, img);
    uint64_t pb = strtoull(out, 0, 10);
    uint8_t t[1024];
    size_t want = k < 2 ? 1024 : 3000 - 2048;
    ssize_t rr = (fd >= 0 && pb) ? pread(fd, t, want, (off_t)(pb * 1024)) : -1;
    int m = rr == (ssize_t)want && !memcmp(t, b + k * 1024, want);
    printf("  debugfs bmap /huge %llu -> %llu %s\n", (unsigned long long)lblk,
           (unsigned long long)pb, m ? "match" : "MISMATCH");
    ok &= m;
  }
  if (fd >= 0) close(fd);
  CHECK(ok, "debugfs-mapped tail blocks match the written bytes");
}

/* ---- cp/ext2w: crash-prefix check of the ordered commit ------------------
 *
 * For every batch: the image as the previous commit left it, then EVERY
 * prefix of the device writes the batch made (eviction write-backs and the
 * commit, split per block) is checked with e2fsck -fn.  A prefix may show only
 * repairable leaks (docs/cp-ext2w.md section 2.3): '-' bitmap differences,
 * wrong free/directory counts, unattached inodes, link counts that are too
 * HIGH.  Anything else -- a reference to a free block or inode ('+' bitmap
 * differences), a directory entry naming a deleted or uninitialised inode,
 * illegal or multiply-claimed blocks, a link count too low -- is a failure.
 * The same batches with the commit in plain block order (fs->ordered = 0,
 * the pre-ext2w behaviour) must show such failures, or the check proves
 * nothing. */
static int fsck_class(const char *img, char *why, size_t wcap) {
  static char out[65536];
  int rc = capture(out, sizeof out, "%s -fn %s 2>&1", e2fsck_bin, img);
  if (rc == 0) return 0;
  int worst = 1;
  why[0] = 0;
  char *save = 0;
  for (char *ln = strtok_r(out, "\n", &save); ln; ln = strtok_r(0, "\n", &save)) {
    while (*ln == ' ') ln++;
    if (!*ln) continue;
    static const char *ok_pfx[] = {
        "e2fsck ", "Pass ", "Fix? no", "Clear? no", "Connect to /lost+found? no",
        "Free blocks count wrong", "Free inodes count wrong",
        "Directories count wrong", "Unattached inode", "Unattached zero-length inode",
        "Padding at end of", "Inode bitmap differences:", "Block bitmap differences:",
        "Fix? yes", "/lost+found not found", "Create? no", "Relocate? no", 0};
    int ok = 0;
    for (int i = 0; ok_pfx[i]; i++)
      if (!strncmp(ln, ok_pfx[i], strlen(ok_pfx[i]))) ok = 1;
    if (strstr(ln, "***** WARNING: Filesystem still has errors")) ok = 1;
    if (strstr(ln, " files (") && strstr(ln, " blocks")) ok = 1; /* summary */
    if (!strncmp(ln, "Block bitmap differences:", 25) ||
        !strncmp(ln, "Inode bitmap differences:", 25)) {
      if (strchr(ln + 25, '+')) ok = 0; /* in use but marked free */
    }
    if (!strncmp(ln, "Unconnected directory inode", 27)) ok = 1; /* -> lost+found */
    if (!strncmp(ln, "'..' in ", 8)) ok = 1; /* a moved/unconnected dir's parent */
    unsigned ino = 0, a = 0, b = 0;
    if (sscanf(ln, "Inode %u ref count is %u, should be %u", &ino, &a, &b) == 3)
      ok = a > b || b == a + 1; /* too high: a leak; one short: a rename's
                                   second name (Linux ext2 alike) */
    if (!ok) {
      worst = 2;
      if (!why[0]) snprintf(why, wcap, "%s", ln);
      if (getenv("EXT2_CRASH_VERBOSE")) printf("    danger: %s\n", ln);
    }
  }
  return worst;
}

static int crash_apply(const char *img, const struct wrec *w, int blk_bytes,
                       int part) {
  int fd = open(img, O_RDWR);
  if (fd < 0) return -1;
  uint64_t off = w->sector * 512 + (uint64_t)part * (uint64_t)blk_bytes;
  ssize_t r = pwrite(fd, w->data + (size_t)part * (size_t)blk_bytes,
                     (size_t)blk_bytes, (off_t)off);
  close(fd);
  return r == blk_bytes ? 0 : -1;
}

/* One random batch of namespace and data operations under /EXT/c. */
static void crash_batch(uint32_t *seed, int round) {
  static uint8_t buf[60000];
  char a[64], b2[64];
  for (int op = 0; op < 24; op++) {
    *seed = *seed * 1103515245u + 12345u;
    uint32_t r = *seed >> 8;
    int f1 = (int)(r % 12), f2 = (int)((r >> 4) % 12);
    snprintf(a, sizeof a, "/EXT/c/f%d", f1);
    snprintf(b2, sizeof b2, "/EXT/c/f%d", f2);
    switch ((r >> 9) % 9) {
    case 0:
    case 1: { /* write (often past 12 blocks: indirect) */
      size_t n = 1 + (r >> 13) % sizeof buf;
      fill(buf, n, r);
      (void)put(a, ((r >> 3) & 1) ? 0 : (r % 9000), buf, n);
      break;
    }
    case 2: { /* rename over */
      uint32_t d1, d2;
      char n1[256], n2[256];
      int l1, l2;
      if (parent_of(a, &d1, n1, &l1) == 0 && parent_of(b2, &d2, n2, &l2) >= -ENOENT && f1 != f2)
        (void)ext2_rename(&FS, d1, n1, l1, d2, n2, l2);
      break;
    }
    case 3: (void)unlink_at(a); break;
    case 4: { /* truncate */
      uint32_t ino = ino_of(a);
      if (ino) (void)ext2_truncate(&FS, ino, (r >> 11) % 70000);
      break;
    }
    case 5: { /* mkdir / rmdir */
      char d[64];
      snprintf(d, sizeof d, "/EXT/c/d%d", f1 % 4);
      uint32_t dir;
      char nm[256];
      int ln;
      int rc = parent_of(d, &dir, nm, &ln);
      if (rc == -ENOENT) (void)mkdir_p(d);
      else if (rc == 0) (void)ext2_rmdir(&FS, dir, nm, ln);
      break;
    }
    case 6: { /* hard link */
      uint32_t ino = ino_of(a), dir;
      char nm[256];
      int ln;
      if (ino && f1 != f2 && parent_of(b2, &dir, nm, &ln) == -ENOENT)
        (void)ext2_link(&FS, ino, dir, nm, ln);
      break;
    }
    case 7: { /* a file inside a subdirectory */
      char p2[80];
      snprintf(p2, sizeof p2, "/EXT/c/d%d/g%d", f1 % 4, f2);
      fill(buf, 3000, r);
      (void)put(p2, 0, buf, 1 + (r % 3000));
      break;
    }
    default: { /* create + delete in the same batch */
      char t[64];
      snprintf(t, sizeof t, "/EXT/c/tmp%d", round);
      fill(buf, 20000, r);
      (void)put(t, 0, buf, 20000);
      (void)unlink_at(t);
      break;
    }
    }
  }
}

static void scenario_crash(int bs, int ordered, int rounds, int *danger_out, int cache) {
  char img[300], base[300], test[300];
  snprintf(img, sizeof img, "%s/crash%d.img", tmpdir, bs);
  snprintf(base, sizeof base, "%s/crash%d.base", tmpdir, bs);
  snprintf(test, sizeof test, "%s/crash%d.test", tmpdir, bs);
  run("rm -f %s && truncate -s 24M %s", img, img);
  CHECK(run("%s -q -F -t ext2 -b %d -O ^dir_index %s >/dev/null 2>&1", mke2fs_bin,
            bs, img) == 0, "mke2fs crash bs=%d", bs);
  int rc = mount_img(img, 0, cache);
  CHECK(rc == 0, "crash mount rc=%d", rc);
  if (rc) return;
  if (!ordered) FS.ordered = 0;
  printf("scenario crash bs=%d %s commit, %d batches, cache %d\n", bs,
         ordered ? "ORDERED" : "plain-order (pre-ext2w)", rounds, cache);
  CHECK(mkdir_p("/EXT/c") == 0, "mkdir c");
  CHECK(ext2_flush(&FS) == 0, "first commit");
  uint32_t seed = 777u + (uint32_t)bs;
  int prefixes = 0, leaks = 0, dangers = 0;
  char first[512] = "";
  for (int round = 0; round < rounds; round++) {
    run("cp %s %s", img, base);
    wlog_clear();
    wlog_on = 1;
    crash_batch(&seed, round);
    rc = ext2_flush(&FS);
    wlog_on = 0;
    CHECK(rc == 0, "commit %d rc=%d", round, rc);
    run("cp %s %s", base, test);
    for (int k = 0; k < wlog_n; k++) {
      int parts = (int)(wlog[k].nsec * 512 / (uint32_t)bs);
      if (parts < 1) parts = 1;
      for (int part = 0; part < parts; part++) {
        char why[400];
        int c = fsck_class(test, why, sizeof why);
        prefixes++;
        if (c == 1) leaks++;
        if (c == 2) {
          dangers++;
          if (!first[0])
            snprintf(first, sizeof first, "batch %d write %d/%d: %s", round, k,
                     wlog_n, why);
        }
        int bb = (int)(wlog[k].nsec * 512) < bs ? (int)(wlog[k].nsec * 512) : bs;
        CHECK(crash_apply(test, &wlog[k], bb, part) == 0, "apply");
      }
    }
    char why[400];
    CHECK(fsck_class(test, why, sizeof why) == 0, "batch %d complete: clean (%s)",
          round, why);
  }
  umount_img();
  CHECK(fsck(img, "after crash batches") == 0, "crash image clean");
  printf("  crash prefixes checked=%d clean=%d leak-only=%d DANGER=%d midop=%llu evictwb=%llu%s%s\n",
         prefixes, prefixes - leaks - dangers, leaks, dangers,
         (unsigned long long)FS.st_midop, (unsigned long long)FS.st_evict_wb,
         first[0] ? "  first: " : "", first);
  *danger_out = dangers;
  wlog_clear();
}

/* ---- Host tests for part_probe (MBR/GPT) and ext4 extents ---------------- */

static void h_wr16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void h_wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void h_wr64(uint8_t *p, uint64_t v) {
  h_wr32(p, (uint32_t)v);
  h_wr32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t h_crc32(const uint8_t *buf, size_t len) {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) {
    crc ^= (uint32_t)buf[i];
    for (int b = 0; b < 8; b++) {
      uint32_t mask = -(crc & 1u);
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
  }
  return ~crc;
}

struct h_ram {
  uint8_t *buf;
  uint64_t nsecs;
};

static int h_ram_read(void *ctx, uint64_t sec, void *out, uint32_t n) {
  struct h_ram *r = (struct h_ram *)ctx;
  if (sec >= r->nsecs || n > r->nsecs - sec) return -1;
  memcpy(out, r->buf + sec * 512u, (size_t)n * 512u);
  return 0;
}

static int h_ram_write(void *ctx, uint64_t sec, const void *in, uint32_t n) {
  struct h_ram *r = (struct h_ram *)ctx;
  if (sec >= r->nsecs || n > r->nsecs - sec) return -1;
  memcpy(r->buf + sec * 512u, in, (size_t)n * 512u);
  return 0;
}

static void h_fill_bpb(uint8_t *sec, uint32_t tot) {
  memset(sec, 0, 512);
  sec[0] = 0xEB; sec[1] = 0x3C; sec[2] = 0x90;
  h_wr16(sec + 11, 512);
  sec[13] = 4;
  h_wr16(sec + 14, 1);
  sec[16] = 2;
  h_wr16(sec + 17, 512);
  h_wr16(sec + 22, tot < 512u ? 4u : 64u);
  if (tot <= 65535u) h_wr16(sec + 19, (uint16_t)tot);
  else h_wr32(sec + 32, tot);
  sec[510] = 0x55; sec[511] = 0xAA;
}

static void h_format_ext(uint8_t *img, uint32_t nblks, int extents) {
  memset(img, 0, (size_t)nblks * 4096u);
  uint8_t *sb = img + 1024u;
  h_wr32(sb + 0, 32);
  h_wr32(sb + 4, nblks);
  h_wr32(sb + 12, nblks - 7u);
  h_wr32(sb + 16, 21);
  h_wr32(sb + 20, 0);
  h_wr32(sb + 24, 2);
  h_wr32(sb + 32, nblks);
  h_wr32(sb + 40, 32);
  h_wr16(sb + 56, 0xEF53u);
  h_wr16(sb + 58, 1);
  h_wr32(sb + 76, 1);
  h_wr32(sb + 84, 11);
  h_wr16(sb + 88, 256);
  h_wr32(sb + 96, EXT2_FEATURE_INCOMPAT_FILETYPE |
                      (extents ? EXT4_FEATURE_INCOMPAT_EXTENTS : 0u));
  h_wr32(sb + 100, EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER);

  uint8_t *gd = img + 4096u;
  h_wr32(gd + 0, 2);
  h_wr32(gd + 4, 3);
  h_wr32(gd + 8, 4);
  h_wr16(gd + 12, (uint16_t)(nblks - 7u));
  h_wr16(gd + 14, 21);
  h_wr16(gd + 16, 1);
  img[2u * 4096u] = 0x7Fu;
  img[3u * 4096u] = 0xFFu;
  img[3u * 4096u + 1] = 0x07u;

  uint8_t *r = img + 4u * 4096u + 256u;
  h_wr16(r + 0, EXT2_S_IFDIR | 0755u);
  h_wr32(r + 4, 4096u);
  h_wr16(r + 26, 2);
  h_wr32(r + 28, 8);
  h_wr32(r + 40, 6);

  uint8_t *d = img + 6u * 4096u;
  h_wr32(d + 0, 2); h_wr16(d + 4, 12); d[6] = 1; d[7] = EXT2_FT_DIR; d[8] = '.';
  h_wr32(d + 12, 2); h_wr16(d + 16, (uint16_t)(4096u - 12u));
  d[18] = 2; d[19] = EXT2_FT_DIR; d[20] = '.'; d[21] = '.';
}

static void scenario_part_probe(void) {
  printf("scenario part_probe (MBR + GPT + raw FAT16)\n");
  uint32_t nsecs = 1024;
  uint8_t *disk = calloc(nsecs, 512);
  CHECK(disk != 0, "calloc disk");
  if (!disk) return;
  struct h_ram ram = { disk, nsecs };
  struct part_table pt;

  /* Raw FAT16 */
  h_fill_bpb(disk, nsecs);
  CHECK(part_probe(h_ram_read, &ram, nsecs, &pt) == 0, "raw probe");
  CHECK(pt.raw_fat16 == 1 && pt.scheme == PART_SCHEME_NONE, "raw_fat16");

  /* MBR */
  memset(disk, 0, (size_t)nsecs * 512u);
  disk[510] = 0x55; disk[511] = 0xAA;
  disk[446 + 4] = PART_MBR_FAT16_LBA;
  h_wr32(disk + 446 + 8, 64); h_wr32(disk + 446 + 12, 128);
  disk[446 + 16 + 4] = PART_MBR_LINUX;
  h_wr32(disk + 446 + 16 + 8, 256); h_wr32(disk + 446 + 16 + 12, 512);
  h_fill_bpb(disk + 64u * 512u, 128);
  h_format_ext(disk + 256u * 512u, 64, 0);
  CHECK(part_probe(h_ram_read, &ram, nsecs, &pt) == 0, "mbr probe");
  CHECK(pt.scheme == PART_SCHEME_MBR && pt.esp_idx == 0 && pt.root_ext2_idx == 1,
        "mbr esp+ext2");

  /* GPT */
  memset(disk, 0, 34u * 512u);
  disk[510] = 0x55; disk[511] = 0xAA;
  disk[446 + 4] = PART_MBR_GPT_PMBR;
  h_wr32(disk + 446 + 8, 1); h_wr32(disk + 446 + 12, nsecs - 1u);
  static const uint8_t G_ESP[16] = {
    0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B
  };
  static const uint8_t G_LNX[16] = {
    0xAF,0x3D,0xC6,0x0F,0x83,0x84,0x72,0x47,0x8E,0x79,0x3D,0x69,0xD8,0x47,0x7D,0xE4
  };
  uint8_t *ents = disk + 2u * 512u;
  memcpy(ents, G_ESP, 16);
  ents[16] = 1;
  h_wr64(ents + 32, 64); h_wr64(ents + 40, 191);
  memcpy(ents + 128, G_LNX, 16);
  ents[128 + 16] = 2;
  h_wr64(ents + 128 + 32, 256); h_wr64(ents + 128 + 40, 767);
  uint8_t *hdr = disk + 512u;
  memcpy(hdr, "EFI PART", 8);
  h_wr32(hdr + 8, 0x00010000u); h_wr32(hdr + 12, 92);
  h_wr64(hdr + 24, 1); h_wr64(hdr + 32, nsecs - 1u);
  h_wr64(hdr + 40, 34); h_wr64(hdr + 48, nsecs - 34u);
  h_wr64(hdr + 72, 2); h_wr32(hdr + 80, 128); h_wr32(hdr + 84, 128);
  h_wr32(hdr + 88, h_crc32(ents, 128u * 128u));
  h_wr32(hdr + 16, h_crc32(hdr, 92));
  CHECK(part_probe(h_ram_read, &ram, nsecs, &pt) == 0, "gpt probe");
  CHECK(pt.scheme == PART_SCHEME_GPT && pt.esp_idx == 0 && pt.root_ext2_idx == 1,
        "gpt esp+ext2");

  hdr[24] ^= 1u;
  CHECK(part_probe(h_ram_read, &ram, nsecs, &pt) == 0 &&
        pt.scheme == PART_SCHEME_NONE, "corrupt gpt rejected");
  free(disk);
}

static void scenario_ext4_extents_synth(void) {
  printf("scenario ext4_extents_synth (synthetic extent tree)\n");
  uint32_t nblks = 64;
  uint8_t *img = calloc(nblks, 4096);
  CHECK(img != 0, "calloc ext4");
  if (!img) return;
  h_format_ext(img, nblks, 1);

  /* Inode 11: depth-1 extent tree -> index block 10 -> blocks 11,12, hole, unwritten */
  uint8_t *in11 = img + 4u * 4096u + 10u * 256u;
  h_wr16(in11 + 0, EXT2_S_IFREG | 0644u);
  h_wr32(in11 + 4, 4u * 4096u);
  h_wr16(in11 + 26, 1);
  h_wr32(in11 + 28, 24);
  h_wr32(in11 + 32, EXT4_EXTENTS_FL);
  uint8_t *eh = in11 + 40;
  h_wr16(eh + 0, EXT4_EXT_MAGIC);
  h_wr16(eh + 2, 1);
  h_wr16(eh + 4, 4);
  h_wr16(eh + 6, 1);
  h_wr32(eh + 12 + 0, 0);
  h_wr32(eh + 12 + 4, 10);

  uint8_t *lh = img + 10u * 4096u;
  h_wr16(lh + 0, EXT4_EXT_MAGIC);
  h_wr16(lh + 2, 3);
  h_wr16(lh + 4, 340);
  h_wr16(lh + 6, 0);
  h_wr32(lh + 12, 0); h_wr16(lh + 16, 1); h_wr32(lh + 20, 11);
  h_wr32(lh + 24, 2); h_wr16(lh + 28, 32768u + 1u); h_wr32(lh + 32, 12);
  h_wr32(lh + 36, 3); h_wr16(lh + 40, 1); h_wr32(lh + 44, 12);
  memset(img + 11u * 4096u, 'X', 4096);
  memset(img + 12u * 4096u, 'Y', 4096);

  uint8_t *d = img + 6u * 4096u;
  h_wr16(d + 16, 12);
  uint8_t *e3 = d + 24;
  h_wr32(e3, 11); h_wr16(e3 + 4, (uint16_t)(4096u - 24u));
  e3[6] = 8; e3[7] = EXT2_FT_REG; memcpy(e3 + 8, "ext4.dat", 8);

  struct h_ram ram = { img, (uint64_t)nblks * 8u };
  struct ext2_dev dev = { &ram, h_ram_read, h_ram_write, ram.nsecs, 0 };
  struct ext2_fs fs;
  memset(&fs, 0, sizeof fs);
  fs.now = host_now;
  fs.alloc_buf = host_alloc;
  fs.cache_cap = 32;
  CHECK(ext2_mount(&fs, &dev, 0) == 0, "ext4 synth mount");
  CHECK(fs.ro == 0, "ext4 extents mounts read-write");

  struct ext2_res res;
  CHECK(ext2_resolve(&fs, "/EXT", "/EXT/ext4.dat", 0, &res) == 0, "resolve ext4.dat");
  uint8_t buf[4 * 4096];
  CHECK(ext2_read(&fs, res.ino, 0, buf, sizeof buf) == (int64_t)sizeof buf, "read ext4.dat");
  CHECK(buf[0] == 'X' && buf[4095] == 'X', "extent 0 data");
  CHECK(buf[4096] == 0 && buf[8191] == 0, "sparse hole zeros");
  CHECK(buf[8192] == 0 && buf[12287] == 0, "unwritten extent zeros");
  CHECK(buf[12288] == 'Y' && buf[16383] == 'Y', "extent 2 data");
  /* Write into unwritten block 2 and read back. */
  CHECK(ext2_write(&fs, res.ino, 8192 + 100, "UNWRIT", 6) == 6, "write unwritten block");
  CHECK(ext2_read(&fs, res.ino, 8192, buf, 4096) == 4096, "read converted block");
  CHECK(buf[0] == 0 && memcmp(buf + 100, "UNWRIT", 6) == 0 && buf[4095] == 0,
        "unwritten block zero-padded around write");
  CHECK(ext2_umount(&fs) == 0, "ext4 synth umount");

  /* force_ro refuses writes */
  memset(&fs, 0, sizeof fs);
  fs.now = host_now; fs.alloc_buf = host_alloc; fs.cache_cap = 32;
  CHECK(ext2_mount(&fs, &dev, 1) == 0 && fs.ro == 1, "ext4 force_ro mount");
  CHECK(ext2_write(&fs, res.ino, 0, "Z", 1) == -EROFS, "ext4 ro write refused");

  /* Corrupt magic -> -EIO */
  h_wr16(lh + 0, 0x1234u);
  memset(&fs, 0, sizeof fs);
  fs.now = host_now; fs.alloc_buf = host_alloc; fs.cache_cap = 32;
  CHECK(ext2_mount(&fs, &dev, 0) == 0, "remount corrupt");
  CHECK(ext2_read(&fs, 11, 0, buf, 4096) == -EIO, "corrupt extent magic -> EIO");
  free(img);
}

static void h_wr_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static uint32_t h_rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint16_t h_rd16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void h_format_ext4_csum(uint8_t *img, uint32_t nblks, uint32_t bs,
                               int with_journal) {
  memset(img, 0, (size_t)nblks * bs);
  uint32_t bpg = 8u * bs;
  uint32_t groups = (nblks - (bs == 1024 ? 1u : 0u) + bpg - 1u) / bpg;
  if (groups == 0) groups = 1;
  uint32_t ipg = 128u;
  uint32_t isz = 256u;
  uint32_t itb = (ipg * isz + bs - 1u) / bs;
  uint32_t fdb = (bs == 1024u) ? 1u : 0u;
  uint32_t gdt_blk = fdb + 1u;
  uint32_t desc_sz = 64u;
  uint32_t gdt_blks = (groups * desc_sz + bs - 1u) / bs;
  uint32_t sb_off = 1024u;
  uint8_t *sb = img + sb_off;

  uint8_t uuid[16] = {0x10,0x20,0x30,0x40,0x50,0x60,0x47,0x80,
                      0x90,0xA0,0xB0,0xC0,0xD0,0xE0,0xF0,0x01};
  memcpy(sb + 0x68, uuid, 16);
  uint32_t seed = ext4_crc32c(~0u, uuid, 16);

  uint32_t meta_end = gdt_blk + gdt_blks;
  uint32_t total_used = 0;
  /* Compute per-group metadata placement */
  uint32_t bbm_blk[8], ibm_blk[8], itab_blk[8];
  for (uint32_t g = 0; g < groups; g++) {
    uint32_t gstart = fdb + g * bpg;
    uint32_t base = (g == 0) ? meta_end : gstart;
    bbm_blk[g] = base;
    ibm_blk[g] = base + 1u;
    itab_blk[g] = base + 2u;
    if (g == 0) {
      /* reserve root dir block + optional 32-block journal */
      uint32_t root_blk = itab_blk[0] + itb;
      uint32_t used0 = (root_blk - fdb) + 1u + (with_journal ? 32u : 0u);
      total_used += used0;
    } else {
      total_used += 2u + itb;
    }
  }

  h_wr32(sb + 0x00, groups * ipg);
  h_wr32(sb + 0x04, nblks);
  h_wr32(sb + 0x08, 0);
  h_wr32(sb + 0x0C, nblks - fdb - total_used);
  h_wr32(sb + 0x10, groups * ipg - 10u);
  h_wr32(sb + 0x14, fdb);
  h_wr32(sb + 0x18, bs == 1024 ? 0u : (bs == 2048 ? 1u : 2u));
  h_wr32(sb + 0x20, bpg);
  h_wr32(sb + 0x28, ipg);
  h_wr16(sb + 0x38, 0xEF53u);
  h_wr16(sb + 0x3A, EXT2_VALID_FS);
  h_wr32(sb + 0x4C, 1);
  h_wr32(sb + 0x54, 11);
  h_wr16(sb + 0x58, (uint16_t)isz);
  h_wr32(sb + 0x5C, with_journal ? EXT3_FEATURE_COMPAT_HAS_JOURNAL : 0u);
  h_wr32(sb + 0x60, EXT2_FEATURE_INCOMPAT_FILETYPE |
                        EXT4_FEATURE_INCOMPAT_EXTENTS |
                        EXT4_FEATURE_INCOMPAT_64BIT |
                        EXT4_FEATURE_INCOMPAT_FLEX_BG);
  h_wr32(sb + 0x64, EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER |
                        EXT2_FEATURE_RO_COMPAT_LARGE_FILE |
                        EXT4_FEATURE_RO_COMPAT_HUGE_FILE |
                        EXT4_FEATURE_RO_COMPAT_DIR_NLINK |
                        EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE |
                        EXT4_FEATURE_RO_COMPAT_METADATA_CSUM);
  h_wr16(sb + 0xFE, (uint16_t)desc_sz);
  h_wr16(sb + 0x15C, 32);
  h_wr16(sb + 0x15E, 32);
  sb[0x175] = 1; /* crc32c */

  uint32_t root_blk = itab_blk[0] + itb;
  uint32_t j_start_blk = root_blk + 1u;

  for (uint32_t g = 0; g < groups; g++) {
    uint32_t gstart = fdb + g * bpg;
    uint32_t gnblks = (nblks - gstart < bpg) ? (nblks - gstart) : bpg;
    uint8_t *bbm = img + bbm_blk[g] * bs;
    uint8_t *ibm = img + ibm_blk[g] * bs;
    uint32_t used_here;
    if (g == 0) {
      used_here = (root_blk - fdb) + 1u + (with_journal ? 32u : 0u);
      for (uint32_t b = 0; b < used_here; b++) bbm[b >> 3] |= (uint8_t)(1u << (b & 7));
      for (uint32_t b = gnblks; b < 8u * bs; b++) bbm[b >> 3] |= (uint8_t)(1u << (b & 7));
      ibm[0] = 0xFF; ibm[1] = 0x03; /* inodes 1..10 reserved */
    } else {
      /* Leave group > 0 marked UNINIT to test UNINIT initialization! */
      used_here = 2u + itb;
    }

    uint8_t *gd = img + gdt_blk * bs + g * desc_sz;
    h_wr32(gd + 0x00, bbm_blk[g]);
    h_wr32(gd + 0x04, ibm_blk[g]);
    h_wr32(gd + 0x08, itab_blk[g]);
    h_wr16(gd + 0x0C, (uint16_t)(gnblks - used_here));
    h_wr16(gd + 0x0E, (uint16_t)(g == 0 ? (ipg - 10u) : ipg));
    h_wr16(gd + 0x10, g == 0 ? 1u : 0u);
    h_wr16(gd + 0x12, g == 0 ? EXT4_BG_INODE_ZEROED
                             : (EXT4_BG_INODE_UNINIT | EXT4_BG_BLOCK_UNINIT));
    h_wr16(gd + 0x1C, g == 0 ? (ipg - 10u) : ipg);
    uint32_t bc = ext4_crc32c(seed, bbm, bpg / 8u);
    uint32_t ic = ext4_crc32c(seed, ibm, ipg / 8u);
    h_wr16(gd + 0x18, (uint16_t)(bc & 0xFFFFu));
    h_wr16(gd + 0x38, (uint16_t)(bc >> 16));
    h_wr16(gd + 0x1A, (uint16_t)(ic & 0xFFFFu));
    h_wr16(gd + 0x3A, (uint16_t)(ic >> 16));
  }

  /* Root inode 2 */
  uint8_t *r = img + itab_blk[0] * bs + isz;
  h_wr16(r + 0, EXT2_S_IFDIR | 0755u);
  h_wr32(r + 4, bs);
  h_wr16(r + 26, 2);
  h_wr32(r + 28, bs / 512u);
  h_wr32(r + 32, EXT4_EXTENTS_FL);
  h_wr16(r + 40, EXT4_EXT_MAGIC);
  h_wr16(r + 42, 1);
  h_wr16(r + 44, 4);
  h_wr16(r + 46, 0);
  h_wr32(r + 52, 0);
  h_wr16(r + 56, 1);
  h_wr32(r + 60, root_blk);
  h_wr32(r + 0x64, 1);
  h_wr16(r + 0x80, 32);

  /* Root dir block with ext4_dir_entry_tail */
  uint8_t *d = img + root_blk * bs;
  h_wr32(d + 0, 2); h_wr16(d + 4, 12); d[6] = 1; d[7] = EXT2_FT_DIR; d[8] = '.';
  h_wr32(d + 12, 2); h_wr16(d + 16, (uint16_t)(bs - 24u));
  d[18] = 2; d[19] = EXT2_FT_DIR; d[20] = '.'; d[21] = '.';
  uint8_t *dt = d + bs - 12u;
  h_wr16(dt + 4, 12); dt[7] = EXT4_FT_DIR_CSUM;
  uint8_t le[8];
  h_wr32(le + 0, 2); h_wr32(le + 4, 1);
  uint32_t dcrc = ext4_crc32c(seed, le, 8);
  dcrc = ext4_crc32c(dcrc, d, bs - 12u);
  h_wr32(dt + 8, dcrc);

  /* Journal inode 8 (32 blocks) */
  if (with_journal) {
    uint8_t *ji = img + itab_blk[0] * bs + 7u * isz;
    h_wr16(ji + 0, EXT2_S_IFREG | 0600u);
    h_wr32(ji + 4, 32u * bs);
    h_wr16(ji + 26, 1);
    h_wr32(ji + 28, 32u * (bs / 512u));
    h_wr32(ji + 32, EXT4_EXTENTS_FL);
    h_wr16(ji + 40, EXT4_EXT_MAGIC);
    h_wr16(ji + 42, 1);
    h_wr16(ji + 44, 4);
    h_wr16(ji + 46, 0);
    h_wr32(ji + 52, 0);
    h_wr16(ji + 56, 32);
    h_wr32(ji + 60, j_start_blk);
    h_wr32(ji + 0x64, 1);
    h_wr16(ji + 0x80, 32);

    uint8_t *jsb = img + j_start_blk * bs;
    h_wr_be32(jsb + 0x00, JBD2_MAGIC_NUMBER);
    h_wr_be32(jsb + 0x04, JBD2_SUPERBLOCK_V2);
    h_wr_be32(jsb + 0x08, 1);
    h_wr_be32(jsb + 0x0C, bs);
    h_wr_be32(jsb + 0x10, 32);
    h_wr_be32(jsb + 0x14, 1);
    h_wr_be32(jsb + 0x18, 1); /* s_sequence */
    h_wr_be32(jsb + 0x1C, 0); /* s_start */
    h_wr_be32(jsb + 0x24, 0);
    h_wr_be32(jsb + 0x28, JBD2_FEATURE_INCOMPAT_REVOKE |
                              JBD2_FEATURE_INCOMPAT_64BIT |
                              JBD2_FEATURE_INCOMPAT_CSUM_V3);
    memcpy(jsb + 0x30, uuid, 16);
    h_wr_be32(jsb + 0x40, 1);
    jsb[0x50] = JBD2_CRC32C_CHKSUM;
    h_wr_be32(jsb + 0xFC, ext4_crc32c(~0u, jsb, 1024));
  }

  /* Finalize inode & GDT & SB checksums */
  for (uint32_t g = 0; g < groups; g++) {
    uint8_t *gd = img + gdt_blk * bs + g * desc_sz;
    uint8_t g_le[4], z2[2] = {0, 0};
    h_wr32(g_le, g);
    uint32_t c = ext4_crc32c(seed, g_le, 4);
    c = ext4_crc32c(c, gd, 0x1Eu);
    c = ext4_crc32c(c, z2, 2);
    c = ext4_crc32c(c, gd + 0x20u, desc_sz - 0x20u);
    h_wr16(gd + 0x1E, (uint16_t)(c & 0xFFFFu));
  }
  h_wr32(sb + 0x3FCu, ext4_crc32c(~0u, sb, 0x3FCu));
}

static void scenario_crc32c(void) {
  printf("scenario crc32c\n");
  uint32_t c0 = ext4_crc32c(~0u, "123456789", 9);
  CHECK((~c0) == 0xE3069283u, "RFC3720 test vector ~0x%08x", c0);
  uint32_t c1 = ext4_crc32c(~0u, "1234", 4);
  c1 = ext4_crc32c(c1, "56789", 5);
  CHECK(c1 == c0, "incremental crc32c matches");
  CHECK(ext4_crc32c(0x12345678u, "abc", 0) == 0x12345678u, "len=0 preserves crc");
}

static void scenario_ext4_rw_synth(void) {
  printf("scenario ext4_rw_synth (64bit, metadata_csum, extent split/coalesce/trunc, UNINIT)\n");
  /* Use 1 KiB blocks with 12000 blocks -> 2 groups (group 1 starts UNINIT!),
   * and external extent node eh_max = 84 so 360 extents reach depth = 2! */
  uint32_t bs = 1024u;
  uint32_t nblks = 12000u;
  uint8_t *img = calloc(nblks, bs);
  CHECK(img != 0, "calloc ext4 synth");
  if (!img) return;
  h_format_ext4_csum(img, nblks, bs, 0);

  struct h_ram ram = {img, (uint64_t)nblks * (bs / 512u)};
  struct ext2_dev dev = {&ram, h_ram_read, h_ram_write, ram.nsecs, 0};
  struct ext2_fs fs;
  memset(&fs, 0, sizeof fs);
  fs.now = host_now;
  fs.alloc_buf = host_alloc;
  fs.cache_cap = 256;

  CHECK(ext2_mount(&fs, &dev, 0) == 0, "ext4 csum mount");
  CHECK(fs.ro == 0 && fs.is_ext4 == 1 && fs.is_64bit == 1 &&
            fs.has_csum == 1 && fs.desc_size == 64,
        "ext4 flags active");
  char desc[256];
  ext2_describe(&fs, desc, sizeof desc);
  CHECK(strstr(desc, "ext4") && strstr(desc, "extents") &&
            strstr(desc, "64bit") && strstr(desc, "metadata_csum"),
        "describe: %s", desc);

  /* Create dir + file + fast & slow symlinks */
  uint32_t dino = 0, fino = 0, sl_fast = 0, sl_slow = 0;
  CHECK(ext2_mkdir(&fs, EXT2_ROOT_INO, "dir", 3, 0755, &dino) == 0, "mkdir");
  CHECK(ext2_create(&fs, dino, "frag.bin", 8, 0644, &fino) == 0, "create frag");
  CHECK(ext2_symlink(&fs, dino, "fast", 4, "frag.bin", 8, &sl_fast) == 0,
        "fast symlink");
  char long_t[80];
  memset(long_t, 's', 79);
  long_t[79] = '\0';
  CHECK(ext2_symlink(&fs, dino, "slow", 4, long_t, 79, &sl_slow) == 0,
        "slow symlink");
  char rlink[128];
  CHECK(ext2_readlink(&fs, sl_fast, rlink, sizeof rlink) == 8 &&
            memcmp(rlink, "frag.bin", 8) == 0,
        "readlink fast");
  CHECK(ext2_readlink(&fs, sl_slow, rlink, sizeof rlink) == 79 &&
            memcmp(rlink, long_t, 79) == 0,
        "readlink slow");

  /* Fragmented write: 360 alternating blocks (lblk 0,2,4..718)
   * forcing root split (4->84) AND leaf splits (4*84=336 -> depth=2!). */
  uint8_t blk_pat[1024];
  for (uint32_t i = 0; i < 360u; i++) {
    memset(blk_pat, (int)(0x30u + (i & 0x3Fu)), bs);
    blk_pat[0] = (uint8_t)(i & 0xFFu);
    blk_pat[1] = (uint8_t)(i >> 8);
    CHECK(ext2_write(&fs, fino, (uint64_t)(i * 2u) * bs, blk_pat, bs) == (int64_t)bs,
          "frag write %u", i);
  }
  for (uint32_t i = 0; i < 360u; i++) {
    uint8_t got[1024], hole[1024], z[1024];
    memset(z, 0, sizeof z);
    CHECK(ext2_read(&fs, fino, (uint64_t)(i * 2u) * bs, got, bs) == (int64_t)bs,
          "frag read %u", i);
    CHECK(got[0] == (uint8_t)(i & 0xFFu) && got[1] == (uint8_t)(i >> 8) &&
              got[100] == (uint8_t)(0x30u + (i & 0x3Fu)),
          "frag verify %u", i);
    if (i < 359u) {
      CHECK(ext2_read(&fs, fino, (uint64_t)(i * 2u + 1u) * bs, hole, bs) == (int64_t)bs,
            "hole read %u", i);
      CHECK(memcmp(hole, z, bs) == 0, "hole zero %u", i);
    }
  }

  /* Contiguous file: verify coalescing keeps eh_entries == 1 */
  uint32_t cino = 0;
  CHECK(ext2_create(&fs, dino, "contig", 6, 0644, &cino) == 0, "create contig");
  uint8_t *cbuf = malloc(16u * bs);
  fill(cbuf, 16u * bs, 99);
  CHECK(ext2_write(&fs, cino, 0, cbuf, 16u * bs) == (int64_t)(16u * bs),
        "write contig");

  /* Force allocations in group 1 (initially INODE_UNINIT | BLOCK_UNINIT) by
   * creating >128 files across groups AND spilling block alloc into group 1. */
  for (int i = 0; i < 130; i++) {
    char nm[32];
    uint32_t xi = 0;
    snprintf(nm, sizeof nm, "u%03d", i);
    CHECK(ext2_create(&fs, dino, nm, (int)strlen(nm), 0644, &xi) == 0,
          "create u%03d", i);
  }
  {
    uint32_t sp_ino = 0;
    CHECK(ext2_create(&fs, dino, "spill", 5, 0644, &sp_ino) == 0, "create spill");
    uint8_t *spb = calloc(8200u, bs);
    CHECK(ext2_write(&fs, sp_ino, 0, spb, (uint64_t)8200u * bs) ==
              (int64_t)8200u * bs,
          "write spill across groups");
    free(spb);
  }

  /* Verify depth reached 2 before truncate */
  uint32_t itab0 = h_rd32(img + 2u * bs + 8u);
  {
    struct ext2_stat st_f;
    CHECK(ext2_stat(&fs, fino, &st_f) == 0, "stat fino");
    CHECK(ext2_flush(&fs) == 0, "flush depth2");
    uint8_t *f_in = img + itab0 * bs + ((fino - 1u) * 256u);
    CHECK(h_rd16(f_in + 40) == EXT4_EXT_MAGIC && h_rd16(f_in + 46) == 2u,
          "extent tree reached depth=2 (got %u)", h_rd16(f_in + 46));
  }
  /* Partial truncate + truncate to 0 frees all blocks */
  struct ext2_stat st_before, st_after;
  CHECK(ext2_stat(&fs, fino, &st_before) == 0 && st_before.blocks > 400u,
        "frag blocks=%llu", (unsigned long long)st_before.blocks);
  CHECK(ext2_truncate(&fs, fino, 100u * bs) == 0, "partial trunc");
  CHECK(ext2_truncate(&fs, fino, 0) == 0, "full trunc");
  CHECK(ext2_stat(&fs, fino, &st_after) == 0 && st_after.blocks == 0 &&
            st_after.size == 0,
        "full trunc freed all blocks");

  CHECK(ext2_umount(&fs) == 0, "ext4 umount");

  /* Verify on-disk metadata: SB checksum, group 1 UNINIT cleared, inode
   * extra_isize == 32 & csum, dir tail 0xDE. */
  CHECK(h_rd32(img + 1024u + 0x3FCu) ==
            ext4_crc32c(~0u, img + 1024u, 0x3FCu),
        "sb csum valid");
  uint8_t *gd1 = img + 2u * bs + 64u;
  CHECK((h_rd16(gd1 + 0x12) & (EXT4_BG_INODE_UNINIT | EXT4_BG_BLOCK_UNINIT)) == 0,
        "group 1 UNINIT flags cleared");
  uint8_t *c_in = img + itab0 * bs + ((cino - 1u) * 256u);
  CHECK(h_rd16(c_in + 0x80u) == 32u, "i_extra_isize == 32");
  CHECK(h_rd16(c_in + 40) == EXT4_EXT_MAGIC && h_rd16(c_in + 42) == 1u &&
            h_rd16(c_in + 46) == 0u,
        "contig extent coalesced to 1 entry");
  /* Verify slow symlink has EXT4_EXTENTS_FL and fast symlink does not */
  uint8_t *fsl_in = img + itab0 * bs + ((sl_fast - 1u) * 256u);
  uint8_t *ssl_in = img + itab0 * bs + ((sl_slow - 1u) * 256u);
  CHECK((h_rd32(fsl_in + 32) & EXT4_EXTENTS_FL) == 0, "fast symlink no extents");
  CHECK((h_rd32(ssl_in + 32) & EXT4_EXTENTS_FL) != 0, "slow symlink has extents");

  /* Test EXT2_INDEX_FL linearization on METADATA_CSUM dir:
   * Set EXT2_INDEX_FL on a fresh subdir and clear the 12-byte tail on block 0
   * (giving the last dirent rec_len up to bs), then remount and add an entry ->
   * verify EXT2_INDEX_FL cleared and valid 0xDE tail checksum restored. */
  {
    /* Write a clean 1-block dx_root-like block 0 on a fresh subdir */
    memset(&fs, 0, sizeof fs);
    fs.now = host_now; fs.alloc_buf = host_alloc; fs.cache_cap = 64;
    CHECK(ext2_mount(&fs, &dev, 0) == 0, "remount for dir_index");
    uint32_t hino = 0;
    CHECK(ext2_mkdir(&fs, EXT2_ROOT_INO, "ht_csum", 7, 0755, &hino) == 0, "mkdir ht_csum");
    CHECK(ext2_umount(&fs) == 0, "umount before patch");
    uint32_t h_g = (hino - 1u) / 128u;
    uint32_t h_idx = (hino - 1u) % 128u;
    uint32_t h_itab = h_rd32(img + 2u * bs + h_g * 64u + 8u);
    uint8_t *h_in = img + h_itab * bs + h_idx * 256u;
    uint32_t h_blk = h_rd32(h_in + 60);
    h_wr32(h_in + 32, h_rd32(h_in + 32) | EXT2_INDEX_FL);
    uint8_t *hb = img + h_blk * bs;
    h_wr16(hb + 16, (uint16_t)(bs - 12u)); /* simulate dx_root '..' spanning bs */
    memset(hb + bs - 12u, 0, 12);

    memset(&fs, 0, sizeof fs);
    fs.now = host_now; fs.alloc_buf = host_alloc; fs.cache_cap = 64;
    CHECK(ext2_mount(&fs, &dev, 0) == 0, "remount ht_csum");
    uint32_t f2 = 0;
    CHECK(ext2_create(&fs, hino, "z1", 2, 0644, &f2) == 0, "create in ht_csum");
    CHECK(ext2_umount(&fs) == 0, "umount ht_csum");
    CHECK((h_rd32(h_in + 32) & EXT2_INDEX_FL) == 0, "INDEX_FL cleared");
    CHECK(h_rd32(hb + bs - 12u) == 0 && h_rd16(hb + bs - 8u) == 12u &&
              hb[bs - 5u] == EXT4_FT_DIR_CSUM,
          "dir tail restored after INDEX_FL clear");
    uint8_t le[8];
    h_wr32(le + 0, hino);
    h_wr32(le + 4, h_rd32(h_in + 0x64u));
    uint32_t seed = ext4_crc32c(~0u, img + 1024u + 0x68u, 16);
    uint32_t exp_c = ext4_crc32c(ext4_crc32c(seed, le, 8), hb, bs - 12u);
    CHECK(h_rd32(hb + bs - 4u) == exp_c, "dir tail checksum exact after INDEX_FL clear");
  }

  /* Unknown INCOMPAT -> -ENOTSUP; unknown RO_COMPAT -> mounts ro */
  h_wr32(img + 1024u + 0x60u, h_rd32(img + 1024u + 0x60u) | 0x8000u);
  h_wr32(img + 1024u + 0x3FCu, ext4_crc32c(~0u, img + 1024u, 0x3FCu));
  memset(&fs, 0, sizeof fs);
  fs.now = host_now; fs.alloc_buf = host_alloc; fs.cache_cap = 64;
  CHECK(ext2_mount(&fs, &dev, 0) == -ENOTSUP, "unknown incompat -> ENOTSUP");
  h_wr32(img + 1024u + 0x60u, h_rd32(img + 1024u + 0x60u) & ~0x8000u);
  h_wr32(img + 1024u + 0x64u, h_rd32(img + 1024u + 0x64u) | 0x2000u);
  memset(&fs, 0, sizeof fs);
  fs.now = host_now; fs.alloc_buf = host_alloc; fs.cache_cap = 64;
  CHECK(ext2_mount(&fs, &dev, 0) == 0 && fs.ro == 1, "unknown ro_compat -> ro");

  free(cbuf);
  free(img);
}

static void scenario_jbd2_synth(void) {
  printf("scenario jbd2_synth (commit, umount, ESCAPE/REVOKE/CSUM_V3 replay)\n");
  uint32_t bs = 4096u;
  uint32_t nblks = 256u;
  uint8_t *img = calloc(nblks, bs);
  CHECK(img != 0, "calloc jbd2 synth");
  if (!img) return;
  h_format_ext4_csum(img, nblks, bs, 1);

  struct h_ram ram = {img, (uint64_t)nblks * 8u};
  struct ext2_dev dev = {&ram, h_ram_read, h_ram_write, ram.nsecs, 0};
  struct ext2_fs fs;
  memset(&fs, 0, sizeof fs);
  fs.now = host_now; fs.alloc_buf = host_alloc; fs.cache_cap = 64;

  CHECK(ext2_mount(&fs, &dev, 0) == 0, "jbd2 mount");
  CHECK(fs.j_active == 1 && (fs.feat_incompat & EXT4_FEATURE_INCOMPAT_RECOVER),
        "journal active + RECOVER set while mounted");

  uint32_t fino = 0;
  CHECK(ext2_create(&fs, EXT2_ROOT_INO, "j.txt", 5, 0644, &fino) == 0, "create j.txt");
  CHECK(ext2_write(&fs, fino, 0, "journaled-payload", 17) == 17, "write j.txt");
  CHECK(ext2_flush(&fs) == 0, "jbd2 flush");
  CHECK(ext2_umount(&fs) == 0, "jbd2 umount");
  CHECK((h_rd32(img + 1024u + 0x60u) & EXT4_FEATURE_INCOMPAT_RECOVER) == 0,
        "RECOVER cleared on umount");
  CHECK((h_rd16(img + 1024u + 0x3Au) & EXT2_VALID_FS) != 0,
        "VALID_FS set on umount");

  /* Now craft a crash journal with:
   *  - txn seq=2: block homeX with JBD2_MAGIC_NUMBER prefix (ESCAPE!) + block homeY
   *  - txn seq=3: REVOKE block homeY + block homeZ
   *  - txn seq=4: incomplete (no commit block) writing garbage to homeZ */
  memset(&fs, 0, sizeof fs);
  fs.now = host_now; fs.alloc_buf = host_alloc; fs.cache_cap = 64;
  CHECK(ext2_open_raw(&fs, &dev) == 0, "open_raw");
  struct jbd2_sb jsb;
  CHECK(jbd2_read_sb(&fs, &jsb) == 0, "read jsb");
  uint64_t j0 = 0;
  CHECK(ext2_bmap_blk(&fs, EXT4_JOURNAL_INO, 0, &j0) == 0 && j0 != 0, "bmap j0");
  uint32_t next_seq = jsb.sequence;
  uint32_t seed = jsb.csum_seed;

  uint64_t homeX = 200u, homeY = 201u, homeZ = 202u;
  memset(img + homeX * bs, 0x11, bs);
  memset(img + homeY * bs, 0x22, bs);
  memset(img + homeZ * bs, 0x33, bs);

  uint8_t *jmem = img + j0 * bs;
  /* Helper payloads */
  uint8_t payX[4096], payY[4096], payZ[4096], payBad[4096];
  memset(payX, 0xAA, bs);
  h_wr_be32(payX, JBD2_MAGIC_NUMBER); /* triggers JBD2_FLAG_ESCAPE */
  memset(payY, 0xBB, bs);
  memset(payZ, 0xCC, bs);
  memset(payBad, 0xEE, bs);

  /* Txn 1 (seq = next_seq): jblk 1=desc, 2=X(escaped), 3=Y, 4=commit */
  {
    uint8_t *d = jmem + 1u * bs;
    memset(d, 0, bs);
    h_wr_be32(d + 0, JBD2_MAGIC_NUMBER);
    h_wr_be32(d + 4, JBD2_DESCRIPTOR_BLOCK);
    h_wr_be32(d + 8, next_seq);
    uint8_t seq_be[4];
    h_wr_be32(seq_be, next_seq);
    /* tag 0: homeX with ESCAPE */
    h_wr_be32(d + 12 + 0, (uint32_t)homeX);
    h_wr_be32(d + 12 + 4, JBD2_FLAG_SAME_UUID | JBD2_FLAG_ESCAPE);
    h_wr_be32(d + 12 + 8, 0);
    h_wr_be32(d + 12 + 12, ext4_crc32c(ext4_crc32c(seed, seq_be, 4), payX, bs));
    /* tag 1: homeY with LAST_TAG */
    h_wr_be32(d + 28 + 0, (uint32_t)homeY);
    h_wr_be32(d + 28 + 4, JBD2_FLAG_SAME_UUID | JBD2_FLAG_LAST_TAG);
    h_wr_be32(d + 28 + 8, 0);
    h_wr_be32(d + 28 + 12, ext4_crc32c(ext4_crc32c(seed, seq_be, 4), payY, bs));
    uint8_t z4[4] = {0, 0, 0, 0};
    h_wr_be32(d + bs - 4, ext4_crc32c(ext4_crc32c(seed, d, bs - 4), z4, 4));

    memcpy(jmem + 2u * bs, payX, bs);
    jmem[2u * bs + 0] = jmem[2u * bs + 1] = jmem[2u * bs + 2] = jmem[2u * bs + 3] = 0;
    memcpy(jmem + 3u * bs, payY, bs);

    uint8_t *cm = jmem + 4u * bs;
    memset(cm, 0, bs);
    h_wr_be32(cm + 0, JBD2_MAGIC_NUMBER);
    h_wr_be32(cm + 4, JBD2_COMMIT_BLOCK);
    h_wr_be32(cm + 8, next_seq);
    uint32_t cc = ext4_crc32c(seed, cm, 0x10);
    cc = ext4_crc32c(cc, z4, 4);
    cc = ext4_crc32c(cc, cm + 0x14, bs - 0x14);
    h_wr_be32(cm + 0x10, cc);
  }

  /* Txn 2 (seq = next_seq + 1): jblk 5=revoke(homeY), 6=desc(homeZ), 7=Z, 8=commit */
  {
    uint32_t s2 = next_seq + 1u;
    uint8_t seq_be[4], z4[4] = {0, 0, 0, 0};
    h_wr_be32(seq_be, s2);
    uint8_t *rv = jmem + 5u * bs;
    memset(rv, 0, bs);
    h_wr_be32(rv + 0, JBD2_MAGIC_NUMBER);
    h_wr_be32(rv + 4, JBD2_REVOKE_BLOCK);
    h_wr_be32(rv + 8, s2);
    h_wr_be32(rv + 12, 24u);
    h_wr_be32(rv + 16, 0);
    h_wr_be32(rv + 20, (uint32_t)homeY);
    h_wr_be32(rv + bs - 4, ext4_crc32c(ext4_crc32c(seed, rv, bs - 4), z4, 4));

    uint8_t *d = jmem + 6u * bs;
    memset(d, 0, bs);
    h_wr_be32(d + 0, JBD2_MAGIC_NUMBER);
    h_wr_be32(d + 4, JBD2_DESCRIPTOR_BLOCK);
    h_wr_be32(d + 8, s2);
    h_wr_be32(d + 12 + 0, (uint32_t)homeZ);
    h_wr_be32(d + 12 + 4, JBD2_FLAG_SAME_UUID | JBD2_FLAG_LAST_TAG);
    h_wr_be32(d + 12 + 8, 0);
    h_wr_be32(d + 12 + 12, ext4_crc32c(ext4_crc32c(seed, seq_be, 4), payZ, bs));
    h_wr_be32(d + bs - 4, ext4_crc32c(ext4_crc32c(seed, d, bs - 4), z4, 4));

    memcpy(jmem + 7u * bs, payZ, bs);

    uint8_t *cm = jmem + 8u * bs;
    memset(cm, 0, bs);
    h_wr_be32(cm + 0, JBD2_MAGIC_NUMBER);
    h_wr_be32(cm + 4, JBD2_COMMIT_BLOCK);
    h_wr_be32(cm + 8, s2);
    uint32_t cc = ext4_crc32c(seed, cm, 0x10);
    cc = ext4_crc32c(cc, z4, 4);
    cc = ext4_crc32c(cc, cm + 0x14, bs - 0x14);
    h_wr_be32(cm + 0x10, cc);
  }

  /* Txn 3 (seq = next_seq + 2): uncommitted (no commit block) */
  {
    uint32_t s3 = next_seq + 2u;
    uint8_t seq_be[4], z4[4] = {0, 0, 0, 0};
    h_wr_be32(seq_be, s3);
    uint8_t *d = jmem + 9u * bs;
    memset(d, 0, bs);
    h_wr_be32(d + 0, JBD2_MAGIC_NUMBER);
    h_wr_be32(d + 4, JBD2_DESCRIPTOR_BLOCK);
    h_wr_be32(d + 8, s3);
    h_wr_be32(d + 12 + 0, (uint32_t)homeZ);
    h_wr_be32(d + 12 + 4, JBD2_FLAG_SAME_UUID | JBD2_FLAG_LAST_TAG);
    h_wr_be32(d + 12 + 8, 0);
    h_wr_be32(d + 12 + 12, ext4_crc32c(ext4_crc32c(seed, seq_be, 4), payBad, bs));
    h_wr_be32(d + bs - 4, ext4_crc32c(ext4_crc32c(seed, d, bs - 4), z4, 4));
    memcpy(jmem + 10u * bs, payBad, bs);
    memset(jmem + 11u * bs, 0, bs);
  }

  /* Point journal SB s_start=1 and set INCOMPAT_RECOVER */
  h_wr_be32(jmem + 0x1C, 1u);
  jmem[0xFC] = jmem[0xFD] = jmem[0xFE] = jmem[0xFF] = 0;
  h_wr_be32(jmem + 0xFC, ext4_crc32c(~0u, jmem, 1024));
  h_wr32(img + 1024u + 0x60u,
         h_rd32(img + 1024u + 0x60u) | EXT4_FEATURE_INCOMPAT_RECOVER);
  h_wr32(img + 1024u + 0x3FCu, ext4_crc32c(~0u, img + 1024u, 0x3FCu));

  memset(&fs, 0, sizeof fs);
  fs.now = host_now; fs.alloc_buf = host_alloc; fs.cache_cap = 64;
  CHECK(ext2_open_raw(&fs, &dev) == 0, "open_raw before replay");
  struct jbd2_replay_stats rst;
  CHECK(jbd2_replay(&fs, &rst) == 0, "jbd2_replay rc=0");
  CHECK(rst.txns_replayed == 2u, "replayed 2 txns (got %u)", rst.txns_replayed);
  CHECK(rst.blocks_replayed == 2u, "replayed X and Z (got %u)", rst.blocks_replayed);
  CHECK(rst.blocks_revoked == 1u, "revoked Y (got %u)", rst.blocks_revoked);
  CHECK(memcmp(img + homeX * bs, payX, bs) == 0, "homeX unescaped magic restored");
  CHECK(img[homeY * bs] == 0x22u, "homeY NOT overwritten (revoked)");
  CHECK(memcmp(img + homeZ * bs, payZ, bs) == 0, "homeZ replayed, uncommitted ignored");
  CHECK((h_rd32(img + 1024u + 0x60u) & EXT4_FEATURE_INCOMPAT_RECOVER) == 0,
        "INCOMPAT_RECOVER cleared by replay");
  CHECK(jbd2_read_sb(&fs, &jsb) == 0 && jsb.start == 0 &&
            jsb.sequence == next_seq + 2u,
        "journal s_start=0 and s_sequence bumped");

  free(img);
}

struct h_interleave_ctx {
  struct h_ram ram;
  struct ext2_fs *peer;
  int triggered;
  int peer_rc;
};

static int h_interleave_read(void *ctx, uint64_t sec, void *out, uint32_t n) {
  struct h_interleave_ctx *ic = (struct h_interleave_ctx *)ctx;
  return h_ram_read(&ic->ram, sec, out, n);
}

static int h_interleave_write(void *ctx, uint64_t sec, const void *in,
                              uint32_t n) {
  struct h_interleave_ctx *ic = (struct h_interleave_ctx *)ctx;
  if (ic->peer && !ic->triggered) {
    ic->triggered = 1;
    ic->peer_rc = ext2_flush(ic->peer);
  }
  return h_ram_write(&ic->ram, sec, in, n);
}

static void h_inode_csum_set(uint8_t *raw, uint32_t ino, uint32_t seed,
                             uint32_t isz) {
  static const uint8_t z2[2] = {0, 0};
  uint8_t ino_le[4];
  h_wr32(ino_le, ino);
  uint32_t c = ext4_crc32c(seed, ino_le, 4);
  c = ext4_crc32c(c, raw + 0x64u, 4);
  c = ext4_crc32c(c, raw, 0x7Cu);
  c = ext4_crc32c(c, z2, 2);
  c = ext4_crc32c(c, raw + 0x7Eu, 2);
  if (isz > 128u) {
    uint16_t eis = h_rd16(raw + 0x80u);
    if (eis >= 4u) {
      c = ext4_crc32c(c, raw + 0x80u, 2);
      c = ext4_crc32c(c, z2, 2);
      if (isz > 0x84u) c = ext4_crc32c(c, raw + 0x84u, isz - 0x84u);
    } else {
      c = ext4_crc32c(c, raw + 0x80u, isz - 0x80u);
    }
  }
  h_wr16(raw + 0x7Cu, (uint16_t)(c & 0xFFFFu));
  if (isz > 128u && h_rd16(raw + 0x80u) >= 4u)
    h_wr16(raw + 0x82u, (uint16_t)(c >> 16));
}

static void scenario_ext4_hardening_synth(void) {
  printf("scenario ext4_hardening_synth (multi-mount flush, small-journal chunking, xattr csum, unwritten ENOSPC, RO recover warn)\n");
  uint32_t bs = 4096u;
  uint32_t nblks = 256u;

  /* 1. Multi-mount concurrent/interleaved flush safety (both ext4 JBD2 and
   *    non-journal ordered commit) -- catches any shared static scratch race. */
  for (int with_j = 0; with_j <= 1; with_j++) {
    uint8_t *imgA = calloc(nblks, bs);
    uint8_t *imgB = calloc(nblks, bs);
    struct ext2_fs *fsA = calloc(1, sizeof *fsA);
    struct ext2_fs *fsB = calloc(1, sizeof *fsB);
    CHECK(imgA && imgB && fsA && fsB, "alloc multi-mount %d", with_j);
    if (imgA && imgB && fsA && fsB) {
      h_format_ext4_csum(imgA, nblks, bs, with_j);
      h_format_ext4_csum(imgB, nblks, bs, with_j);

      struct h_interleave_ctx icA = {{imgA, (uint64_t)nblks * 8u}, 0, 0, -1};
      struct h_ram ramB = {imgB, (uint64_t)nblks * 8u};
      struct ext2_dev devA = {&icA, h_interleave_read, h_interleave_write,
                              icA.ram.nsecs, 0};
      struct ext2_dev devB = {&ramB, h_ram_read, h_ram_write, ramB.nsecs, 0};

      fsA->now = host_now; fsA->alloc_buf = host_alloc; fsA->cache_cap = 64;
      fsB->now = host_now; fsB->alloc_buf = host_alloc; fsB->cache_cap = 64;
      CHECK(ext2_mount(fsA, &devA, 0) == 0, "mm mount A j=%d", with_j);
      CHECK(ext2_mount(fsB, &devB, 0) == 0, "mm mount B j=%d", with_j);

      uint32_t inA = 0, inB = 0;
      uint8_t payA[8192], payB[8192];
      fill(payA, sizeof payA, 111u + (uint32_t)with_j);
      fill(payB, sizeof payB, 222u + (uint32_t)with_j);
      CHECK(ext2_create(fsA, EXT2_ROOT_INO, "alpha.bin", 9, 0644, &inA) == 0,
            "mm create A j=%d", with_j);
      CHECK(ext2_write(fsA, inA, 0, payA, sizeof payA) == (int64_t)sizeof payA,
            "mm write A j=%d", with_j);
      CHECK(ext2_create(fsB, EXT2_ROOT_INO, "beta.bin", 8, 0644, &inB) == 0,
            "mm create B j=%d", with_j);
      CHECK(ext2_write(fsB, inB, 0, payB, sizeof payB) == (int64_t)sizeof payB,
            "mm write B j=%d", with_j);

      /* Trigger fsB flush mid-way through fsA's flush! */
      icA.peer = fsB;
      icA.triggered = 0;
      icA.peer_rc = -1;
      CHECK(ext2_flush(fsA) == 0, "mm interleaved flush A j=%d", with_j);
      CHECK(icA.triggered == 1 && icA.peer_rc == 0,
            "mm nested flush B ran cleanly inside A j=%d", with_j);
      icA.peer = 0;
      CHECK(ext2_umount(fsA) == 0, "mm umount A j=%d", with_j);
      CHECK(ext2_umount(fsB) == 0, "mm umount B j=%d", with_j);

      /* Remount both and verify zero cross-mount corruption */
      memset(fsA, 0, sizeof *fsA);
      memset(fsB, 0, sizeof *fsB);
      fsA->now = host_now; fsA->alloc_buf = host_alloc; fsA->cache_cap = 64;
      fsB->now = host_now; fsB->alloc_buf = host_alloc; fsB->cache_cap = 64;
      CHECK(ext2_mount(fsA, &devA, 0) == 0, "mm remount A j=%d", with_j);
      CHECK(ext2_mount(fsB, &devB, 0) == 0, "mm remount B j=%d", with_j);
      uint32_t chkA = 0, chkB = 0;
      uint8_t got[8192];
      CHECK(ext2_lookup(fsA, EXT2_ROOT_INO, "alpha.bin", 9, &chkA) == 0 &&
                ext2_lookup(fsA, EXT2_ROOT_INO, "beta.bin", 8, &chkB) == -ENOENT,
            "mm A namespace intact j=%d", with_j);
      CHECK(ext2_read(fsA, chkA, 0, got, sizeof got) == (int64_t)sizeof got &&
                memcmp(got, payA, sizeof payA) == 0,
            "mm A payload exact j=%d", with_j);
      CHECK(ext2_lookup(fsB, EXT2_ROOT_INO, "beta.bin", 8, &chkB) == 0 &&
                ext2_lookup(fsB, EXT2_ROOT_INO, "alpha.bin", 9, &chkA) == -ENOENT,
            "mm B namespace intact j=%d", with_j);
      CHECK(ext2_read(fsB, chkB, 0, got, sizeof got) == (int64_t)sizeof got &&
                memcmp(got, payB, sizeof payB) == 0,
            "mm B payload exact j=%d", with_j);
      CHECK(ext2_umount(fsA) == 0 && ext2_umount(fsB) == 0,
            "mm final umount j=%d", with_j);
    }
    free(fsA);
    free(fsB);
    free(imgA);
    free(imgB);
  }

  /* 2. JBD2 chunked commit on a tiny journal (maxlen=5 -> max_txn_blks=2). */
  {
    uint8_t *img = calloc(nblks, bs);
    struct ext2_fs *fs = calloc(1, sizeof *fs);
    CHECK(img && fs, "alloc tiny-journal test");
    if (img && fs) {
      h_format_ext4_csum(img, nblks, bs, 1);
      /* Locate journal block 0 (first block after root dir; for bs=4096,
       * fdb=0 so gdt_blk=1) and shrink s_maxlen to 5 (first=1 -> j_avail=4
       * -> max_txn_blks=2). */
      uint32_t gdt_blk = 1u;
      uint32_t itab0 = h_rd32(img + gdt_blk * bs + 8u);
      uint32_t itb = (128u * 256u + bs - 1u) / bs;
      uint32_t j0 = itab0 + itb + 1u;
      uint8_t *jsb_raw = img + j0 * bs;
      h_wr_be32(jsb_raw + 0x10u, 5u);
      jsb_raw[0xFC] = jsb_raw[0xFD] = jsb_raw[0xFE] = jsb_raw[0xFF] = 0;
      h_wr_be32(jsb_raw + 0xFCu, ext4_crc32c(~0u, jsb_raw, 1024u));

      struct h_ram ram = {img, (uint64_t)nblks * 8u};
      struct ext2_dev dev = {&ram, h_ram_read, h_ram_write, ram.nsecs, 0};
      fs->now = host_now; fs->alloc_buf = host_alloc; fs->cache_cap = 128;
      CHECK(ext2_mount(fs, &dev, 0) == 0, "tiny-j mount");
      CHECK(fs->j_active == 1 && fs->j_maxlen == 5u, "tiny-j maxlen=5");

      /* Create several files + dirs in one batch so nmeta > max_txn_blks (2) */
      uint32_t seq0 = fs->j_seq;
      for (int i = 0; i < 6; i++) {
        char name[16];
        snprintf(name, sizeof name, "f%d.txt", i);
        uint32_t ino = 0;
        CHECK(ext2_create(fs, EXT2_ROOT_INO, name, (int)strlen(name), 0644, &ino) == 0,
              "tiny-j create %d", i);
        char msg[32];
        snprintf(msg, sizeof msg, "tiny-journal-file-%d", i);
        CHECK(ext2_write(fs, ino, 0, msg, strlen(msg)) == (int64_t)strlen(msg),
              "tiny-j write %d", i);
      }
      /* Force extra dirty metadata blocks (new subdir + file inside it) */
      uint32_t d1 = 0, subf = 0;
      CHECK(ext2_mkdir(fs, EXT2_ROOT_INO, "sub_j", 5, 0755, &d1) == 0, "tiny-j mkdir");
      CHECK(ext2_create(fs, d1, "inner", 5, 0644, &subf) == 0, "tiny-j create inner");
      CHECK(ext2_write(fs, subf, 0, "inside-sub", 10) == 10, "tiny-j write inner");
      /* Dirty at least 4 distinct metadata blocks (bbm, ibm, itab, gdt, dir) */
      CHECK(ext2_flush(fs) == 0, "tiny-j chunked flush rc=0");
      CHECK(fs->j_seq > seq0 + 1u,
            "tiny-j advanced j_seq across multiple chunks (%u -> %u)",
            seq0, fs->j_seq);
      struct jbd2_sb jsb;
      CHECK(jbd2_read_sb(fs, &jsb) == 0 && jsb.start == 0,
            "tiny-j clean checkpoint s_start=0");
      CHECK(ext2_umount(fs) == 0, "tiny-j umount");

      /* Remount and verify every file survived chunked commit */
      memset(fs, 0, sizeof *fs);
      fs->now = host_now; fs->alloc_buf = host_alloc; fs->cache_cap = 128;
      CHECK(ext2_mount(fs, &dev, 0) == 0, "tiny-j remount");
      for (int i = 0; i < 6; i++) {
        char name[16], want[32], got[32] = {0};
        snprintf(name, sizeof name, "f%d.txt", i);
        snprintf(want, sizeof want, "tiny-journal-file-%d", i);
        uint32_t ino = 0;
        CHECK(ext2_lookup(fs, EXT2_ROOT_INO, name, (int)strlen(name), &ino) == 0 &&
                  ext2_read(fs, ino, 0, got, sizeof got) == (int64_t)strlen(want) &&
                  memcmp(got, want, strlen(want)) == 0,
              "tiny-j verify %s", name);
      }
      CHECK(ext2_umount(fs) == 0, "tiny-j final umount");
    }
    free(fs);
    free(img);
  }

  /* 3. Shared xattr block refcount decrement CRC32C */
  {
    uint8_t *img = calloc(nblks, bs);
    struct ext2_fs *fs = calloc(1, sizeof *fs);
    CHECK(img && fs, "alloc xattr csum test");
    if (img && fs) {
      h_format_ext4_csum(img, nblks, bs, 0);
      struct h_ram ram = {img, (uint64_t)nblks * 8u};
      struct ext2_dev dev = {&ram, h_ram_read, h_ram_write, ram.nsecs, 0};
      fs->now = host_now; fs->alloc_buf = host_alloc; fs->cache_cap = 64;
      CHECK(ext2_mount(fs, &dev, 0) == 0, "xattr mount");
      uint32_t in1 = 0, in2 = 0;
      CHECK(ext2_create(fs, EXT2_ROOT_INO, "x1", 2, 0644, &in1) == 0 &&
                ext2_create(fs, EXT2_ROOT_INO, "x2", 2, 0644, &in2) == 0,
            "xattr create x1 x2");
      CHECK(ext2_umount(fs) == 0, "xattr umount 1");

      /* Attach a shared xattr block (block 120) with h_refcount=2 to x1 & x2 */
      uint32_t xblk = 120u;
      uint32_t gdt_blk = 1u;
      uint32_t seed = ext4_crc32c(~0u, img + 1024u + 0x68u, 16);
      uint32_t bbm_blk = h_rd32(img + gdt_blk * bs + 0u);
      uint32_t itab0 = h_rd32(img + gdt_blk * bs + 8u);
      img[bbm_blk * bs + (xblk >> 3)] |= (uint8_t)(1u << (xblk & 7u));
      uint8_t *xb = img + xblk * bs;
      memset(xb, 0, bs);
      h_wr32(xb + 0x00u, 0xEA020000u); /* h_magic */
      h_wr32(xb + 0x04u, 2u);          /* h_refcount = 2 */
      h_wr32(xb + 0x08u, 1u);          /* h_blocks = 1 */
      h_wr32(xb + 0x0Cu, 0x12345678u); /* h_hash */
      /* Compute initial valid xattr block CRC32C */
      static const uint8_t z4[4] = {0, 0, 0, 0};
      uint8_t blk_le[8];
      h_wr32(blk_le + 0, xblk); h_wr32(blk_le + 4, 0);
      uint32_t xc0 = ext4_crc32c(seed, blk_le, 8);
      xc0 = ext4_crc32c(xc0, xb, 0x10u);
      xc0 = ext4_crc32c(xc0, z4, 4);
      xc0 = ext4_crc32c(xc0, xb + 0x14u, bs - 0x14u);
      h_wr32(xb + 0x10u, xc0);

      uint8_t *i1 = img + itab0 * bs + (in1 - 1u) * 256u;
      uint8_t *i2 = img + itab0 * bs + (in2 - 1u) * 256u;
      h_wr32(i1 + 104u, xblk);
      h_wr32(i1 + 28u, h_rd32(i1 + 28u) + 8u);
      h_inode_csum_set(i1, in1, seed, 256u);
      h_wr32(i2 + 104u, xblk);
      h_wr32(i2 + 28u, h_rd32(i2 + 28u) + 8u);
      h_inode_csum_set(i2, in2, seed, 256u);

      /* Remount and unlink x1 -> h_refcount becomes 1 with updated CRC32C */
      memset(fs, 0, sizeof *fs);
      fs->now = host_now; fs->alloc_buf = host_alloc; fs->cache_cap = 64;
      CHECK(ext2_mount(fs, &dev, 0) == 0, "xattr remount");
      CHECK(ext2_unlink(fs, EXT2_ROOT_INO, "x1", 2) == 0, "xattr unlink x1");
      CHECK(ext2_umount(fs) == 0, "xattr umount 2");

      CHECK(h_rd32(xb + 0x04u) == 1u, "xattr h_refcount decremented to 1");
      uint32_t xc1 = ext4_crc32c(seed, blk_le, 8);
      xc1 = ext4_crc32c(xc1, xb, 0x10u);
      xc1 = ext4_crc32c(xc1, z4, 4);
      xc1 = ext4_crc32c(xc1, xb + 0x14u, bs - 0x14u);
      CHECK(h_rd32(xb + 0x10u) == xc1 && xc1 != xc0,
            "xattr h_checksum recomputed after refcount decrement");
      CHECK((img[bbm_blk * bs + (xblk >> 3)] & (1u << (xblk & 7u))) != 0,
            "xattr block still allocated while x2 references it");

      /* Unlink x2 -> xattr block freed */
      memset(fs, 0, sizeof *fs);
      fs->now = host_now; fs->alloc_buf = host_alloc; fs->cache_cap = 64;
      CHECK(ext2_mount(fs, &dev, 0) == 0, "xattr remount 2");
      CHECK(ext2_unlink(fs, EXT2_ROOT_INO, "x2", 2) == 0, "xattr unlink x2");
      CHECK(ext2_umount(fs) == 0, "xattr umount 3");
      CHECK((img[bbm_blk * bs + (xblk >> 3)] & (1u << (xblk & 7u))) == 0,
            "xattr block freed after last reference unlinked");
    }
    free(fs);
    free(img);
  }

  /* 4. Unwritten extent split -ENOSPC atomicity (no leaked blocks / stale keys) */
  {
    uint8_t *img = calloc(nblks, bs);
    struct ext2_fs *fs = calloc(1, sizeof *fs);
    CHECK(img && fs, "alloc unwritten ENOSPC test");
    if (img && fs) {
      h_format_ext4_csum(img, nblks, bs, 0);
      struct h_ram ram = {img, (uint64_t)nblks * 8u};
      struct ext2_dev dev = {&ram, h_ram_read, h_ram_write, ram.nsecs, 0};
      fs->now = host_now; fs->alloc_buf = host_alloc; fs->cache_cap = 64;
      CHECK(ext2_mount(fs, &dev, 0) == 0, "unwr-enospc mount");

      uint32_t uino = 0;
      CHECK(ext2_create(fs, EXT2_ROOT_INO, "u.bin", 5, 0644, &uino) == 0,
            "unwr-enospc create");
      CHECK(ext2_umount(fs) == 0, "unwr-enospc umount 1");

      /* Craft a full depth-0 extent root (4 entries) on uino:
       *   [0]: lblk=0,  len=1 (written), phys=100
       *   [1]: lblk=2,  len=1 (written), phys=102
       *   [2]: lblk=4,  len=1 (written), phys=104
       *   [3]: lblk=10, len=32768+4 (unwritten), phys=110..113
       * And mark ALL blocks in group 0 used (free_blocks = 0)! */
      uint32_t gdt_blk = 1u;
      uint32_t seed = ext4_crc32c(~0u, img + 1024u + 0x68u, 16);
      uint32_t bbm_blk = h_rd32(img + gdt_blk * bs + 0u);
      uint32_t itab0 = h_rd32(img + gdt_blk * bs + 8u);
      uint8_t *ui = img + itab0 * bs + (uino - 1u) * 256u;
      h_wr32(ui + 4u, 14u * bs);      /* i_size = 14 blocks */
      h_wr32(ui + 28u, 7u * 8u);      /* 7 blocks in 512B sectors */
      h_wr16(ui + 40u, EXT4_EXT_MAGIC);
      h_wr16(ui + 42u, 4u);           /* eh_entries = 4 (FULL!) */
      h_wr16(ui + 44u, 4u);           /* eh_max = 4 */
      h_wr16(ui + 46u, 0u);           /* eh_depth = 0 */
      /* Entry 0..2: written */
      uint32_t wlblk[3] = {0u, 2u, 4u}, wpblk[3] = {100u, 102u, 104u};
      for (int e = 0; e < 3; e++) {
        uint8_t *ep = ui + 52u + (uint32_t)e * 12u;
        h_wr32(ep + 0, wlblk[e]);
        h_wr16(ep + 4, 1u);
        h_wr16(ep + 6, 0u);
        h_wr32(ep + 8, wpblk[e]);
        memset(img + wpblk[e] * bs, (int)(0x30 + e), bs);
      }
      /* Entry 3: unwritten [10..13] -> phys 110..113 (pre-filled non-zero) */
      uint8_t *eu = ui + 52u + 36u;
      h_wr32(eu + 0, 10u);
      h_wr16(eu + 4, (uint16_t)(EXT4_EXT_MAX_LEN + 4u));
      h_wr16(eu + 6, 0u);
      h_wr32(eu + 8, 110u);
      memset(img + 110u * bs, 0xCC, 4u * bs);
      h_inode_csum_set(ui, uino, seed, 256u);

      /* Exhaust every block in group 0 (set all bits in bbm + free_b=0) */
      memset(img + bbm_blk * bs, 0xFF, bs);
      h_wr16(img + gdt_blk * bs + 12u, 0u);
      h_wr32(img + 1024u + 12u, 0u);
      h_wr32(img + 1024u + 0x3FCu, ext4_crc32c(~0u, img + 1024u, 0x3FCu));

      memset(fs, 0, sizeof *fs);
      fs->now = host_now; fs->alloc_buf = host_alloc; fs->cache_cap = 64;
      CHECK(ext2_mount(fs, &dev, 0) == 0, "unwr-enospc remount (0 free blks)");

      /* Try writing to middle (11), start (10), and end (13) of unwritten
       * extent -- all must fail with -ENOSPC and leave extent tree untouched! */
      uint8_t wdata[4096];
      memset(wdata, 0x5A, sizeof wdata);
      CHECK(ext2_write(fs, uino, 11u * bs, wdata, bs) == -ENOSPC,
            "unwr split middle ENOSPC");
      CHECK(ext2_write(fs, uino, 10u * bs, wdata, bs) == -ENOSPC,
            "unwr split start ENOSPC");
      CHECK(ext2_write(fs, uino, 13u * bs, wdata, bs) == -ENOSPC,
            "unwr split end ENOSPC");
      CHECK(ext2_umount(fs) == 0, "unwr-enospc umount 2");

      /* Verify extent root is 100% untouched (still 4 entries, depth 0,
       * entry 3 still [10, 32768+4, 110]) */
      CHECK(h_rd16(ui + 42u) == 4u && h_rd16(ui + 46u) == 0u &&
                h_rd32(eu + 0) == 10u &&
                h_rd16(eu + 4) == (uint16_t)(EXT4_EXT_MAX_LEN + 4u) &&
                h_rd32(eu + 8) == 110u,
            "unwr extent tree untouched after ENOSPC");

      /* Now free 2 blocks (200, 201), remount, and retry middle split -> OK! */
      img[bbm_blk * bs + (200u >> 3)] &= (uint8_t)~(1u << (200u & 7u));
      img[bbm_blk * bs + (201u >> 3)] &= (uint8_t)~(1u << (201u & 7u));
      h_wr16(img + gdt_blk * bs + 12u, 2u);
      h_wr32(img + 1024u + 12u, 2u);
      h_wr32(img + 1024u + 0x3FCu, ext4_crc32c(~0u, img + 1024u, 0x3FCu));

      memset(fs, 0, sizeof *fs);
      fs->now = host_now; fs->alloc_buf = host_alloc; fs->cache_cap = 64;
      CHECK(ext2_mount(fs, &dev, 0) == 0, "unwr-enospc remount (2 free blks)");
      CHECK(ext2_write(fs, uino, 11u * bs, wdata, bs) == (int64_t)bs,
            "unwr middle split succeeds once space available");
      uint8_t rbuf[4096], zbuf[4096];
      memset(zbuf, 0, sizeof zbuf);
      CHECK(ext2_read(fs, uino, 10u * bs, rbuf, bs) == (int64_t)bs &&
                memcmp(rbuf, zbuf, bs) == 0,
            "unwr left part (lblk 10) still reads zero");
      CHECK(ext2_read(fs, uino, 11u * bs, rbuf, bs) == (int64_t)bs &&
                memcmp(rbuf, wdata, bs) == 0,
            "unwr middle (lblk 11) reads written payload");
      CHECK(ext2_read(fs, uino, 12u * bs, rbuf, bs) == (int64_t)bs &&
                memcmp(rbuf, zbuf, bs) == 0,
            "unwr right part (lblk 12) still reads zero");
      CHECK(ext2_umount(fs) == 0, "unwr-enospc umount 3");
    }
    free(fs);
    free(img);
  }

  /* 5. RO mount with INCOMPAT_RECOVER sets recover_skipped + warning string */
  {
    uint8_t *img = calloc(nblks, bs);
    struct ext2_fs *fs = calloc(1, sizeof *fs);
    CHECK(img && fs, "alloc ro-recover test");
    if (img && fs) {
      h_format_ext4_csum(img, nblks, bs, 1);
      h_wr32(img + 1024u + 0x60u,
             h_rd32(img + 1024u + 0x60u) | EXT4_FEATURE_INCOMPAT_RECOVER);
      h_wr32(img + 1024u + 0x3FCu, ext4_crc32c(~0u, img + 1024u, 0x3FCu));

      struct h_ram ram = {img, (uint64_t)nblks * 8u};
      struct ext2_dev dev = {&ram, h_ram_read, h_ram_write, ram.nsecs, 0};
      fs->now = host_now; fs->alloc_buf = host_alloc; fs->cache_cap = 64;
      CHECK(ext2_mount(fs, &dev, 1) == 0, "ro mount with INCOMPAT_RECOVER");
      char desc[256];
      ext2_describe(fs, desc, sizeof desc);
      CHECK(fs->ro == 1 && fs->recover_skipped == 1,
            "recover_skipped=1 on RO dirty journal mount");
      CHECK(strstr(desc, "WARNING:dirty-journal-unreplayed") != 0,
            "ext2_describe emits dirty-journal warning (%s)", desc);
      CHECK(ext2_umount(fs) == 0, "ro-recover umount");

      /* RW mount clears INCOMPAT_RECOVER and has recover_skipped == 0 */
      memset(fs, 0, sizeof *fs);
      fs->now = host_now; fs->alloc_buf = host_alloc; fs->cache_cap = 64;
      CHECK(ext2_mount(fs, &dev, 0) == 0, "rw mount clears INCOMPAT_RECOVER");
      ext2_describe(fs, desc, sizeof desc);
      CHECK(fs->recover_skipped == 0 &&
                strstr(desc, "WARNING:dirty-journal-unreplayed") == 0,
            "rw mount has no dirty-journal warning");
      CHECK(ext2_umount(fs) == 0, "rw-recover umount");
    }
    free(fs);
    free(img);
  }
}

static void scenario_ext4_extents_mke2fs(void) {
  printf("scenario ext4_extents_mke2fs (real mke2fs -t ext4)\n");
  char stage[300], img[300];
  snprintf(stage, sizeof stage, "%s/ext4stage", tmpdir);
  snprintf(img, sizeof img, "%s/ext4.img", tmpdir);
  run("rm -rf %s %s && mkdir -p %s/sub", stage, img, stage);

  char p1[320], p2[320];
  snprintf(p1, sizeof p1, "%s/hello.txt", stage);
  snprintf(p2, sizeof p2, "%s/sub/big.bin", stage);
  FILE *f1 = fopen(p1, "wb");
  CHECK(f1 != 0, "create hello.txt");
  if (f1) { fwrite("ext4-real-hello\n", 1, 16, f1); fclose(f1); }

  uint32_t big_sz = 128u * 1024u;
  uint8_t *big = malloc(big_sz);
  CHECK(big != 0, "malloc big");
  if (big) {
    for (uint32_t i = 0; i < big_sz; i++) big[i] = (uint8_t)((i * 37u) ^ (i >> 8));
    FILE *f2 = fopen(p2, "wb");
    CHECK(f2 != 0, "create big.bin");
    if (f2) { fwrite(big, 1, big_sz, f2); fclose(f2); }
  }

  int mkrc = run("%s -q -F -t ext4 -b 4096 -O extents,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,^extra_isize -d %s %s 8M",
                 mke2fs_bin, stage, img);
  CHECK(mkrc == 0, "mke2fs -t ext4 rc=%d", mkrc);
  if (mkrc == 0) {
    CHECK(mount_img(img, 0, 128) == 0, "mount real ext4");
    CHECK(FS.ro == 0, "real ext4 mounts rw");
    struct ext2_res res;
    CHECK(ext2_resolve(&FS, "/EXT", "/EXT/hello.txt", 0, &res) == 0, "resolve hello.txt");
    char hbuf[32] = {0};
    CHECK(ext2_read(&FS, res.ino, 0, hbuf, sizeof hbuf) == 16, "read hello.txt");
    CHECK(memcmp(hbuf, "ext4-real-hello\n", 16) == 0, "hello.txt content");
    CHECK(ext2_resolve(&FS, "/EXT", "/EXT/sub/big.bin", 0, &res) == 0, "resolve sub/big.bin");
    uint8_t *got = malloc(big_sz);
    CHECK(got != 0, "malloc got");
    if (got && big) {
      CHECK(ext2_read(&FS, res.ino, 0, got, big_sz) == (int64_t)big_sz, "read big.bin");
      CHECK(memcmp(got, big, big_sz) == 0, "big.bin byte-exact");
    }
    free(got);
    CHECK(put("/EXT/added.txt", 0, (const uint8_t *)"ext4-rw!", 8) == 0, "write added.txt");
    umount_img();
    CHECK(fsck(img, "ext4_extents_mke2fs rw") == 0, "e2fsck clean after ext4 rw");
  }
  free(big);
}

static void scenario_ext4_rw_mke2fs(int bs) {
  printf("scenario ext4_rw_mke2fs bs=%d (full ext4 + metadata_csum + journal)\n", bs);
  char img[300];
  snprintf(img, sizeof img, "%s/ext4rw%d.img", tmpdir, bs);
  run("rm -f %s && truncate -s 32M %s", img, img);
  int mkrc = run("%s -q -F -t ext4 -b %d -I 256 -O filetype,extents,64bit,flex_bg,sparse_super,large_file,huge_file,dir_nlink,extra_isize,metadata_csum,has_journal,^dir_index %s >/dev/null 2>&1",
                 mke2fs_bin, bs, img);
  CHECK(mkrc == 0, "mke2fs ext4 rw bs=%d", bs);
  if (mkrc) return;

  CHECK(mount_img(img, 0, 256) == 0, "mount ext4 rw bs=%d", bs);
  CHECK(FS.ro == 0 && FS.has_csum == 1 && FS.has_journal == 1, "ext4 rw flags");

  CHECK(mkdir_p("/EXT/a") == 0 && mkdir_p("/EXT/a/b") == 0, "mkdir nested");
  uint8_t *big = malloc(256u * 1024u);
  fill(big, 256u * 1024u, 314);
  CHECK(put("/EXT/a/b/seq.bin", 0, big, 256u * 1024u) == 0, "write seq 256K");

  /* Fragmented sparse file to trigger extent splits */
  uint32_t fino = 0;
  struct ext2_res r;
  res("/EXT/a/frag.bin", 0, &r);
  CHECK(ext2_create(&FS, r.parent, r.name, r.name_len, 0644, &fino) == 0, "create frag");
  uint8_t blk[4096];
  for (uint32_t i = 0; i < 120; i++) {
    fill(blk, (size_t)bs, 1000u + i);
    CHECK(ext2_write(&FS, fino, (uint64_t)(i * 2u) * (uint64_t)bs, blk, (uint64_t)bs) == bs,
          "frag write %u", i);
  }
  CHECK(ext2_truncate(&FS, fino, 40u * (uint64_t)bs) == 0, "trunc frag 40 blks");
  CHECK(ext2_truncate(&FS, fino, 0) == 0, "trunc frag 0");
  CHECK(unlink_at("/EXT/a/frag.bin") == 0, "unlink frag");

  CHECK(symlink_at("/EXT/a/s_fast", "b/seq.bin") == 0, "fast symlink");
  char slow_t[120];
  memset(slow_t, 'x', 110);
  slow_t[110] = '\0';
  CHECK(symlink_at("/EXT/a/s_slow", slow_t) == 0, "slow symlink");

  umount_img();
  CHECK(fsck(img, "ext4 rw mke2fs") == 0, "e2fsck clean ext4 rw bs=%d", bs);

  struct want w[] = {
      {"a", 'd', 0, 0, 0},
      {"a/b", 'd', 0, 0, 0},
      {"a/b/seq.bin", 'f', 314, 256u * 1024u, 0},
      {"a/s_fast", 'l', 0, 0, "b/seq.bin"},
      {"a/s_slow", 'l', 0, 0, slow_t},
      {"a/frag.bin", 'x', 0, 0, 0},
  };
  verify_rdump(img, w, sizeof w / sizeof w[0], "ext4rw");
  free(big);
}

static void scenario_ext4_dir_index_csum(void) {
  printf("scenario ext4_dir_index_csum (HTree + metadata_csum)\n");
  char stage[300], img[300];
  snprintf(stage, sizeof stage, "%s/ht4", tmpdir);
  snprintf(img, sizeof img, "%s/ht4.img", tmpdir);
  run("rm -rf %s %s && mkdir -p %s/hdir", stage, img, stage);
  for (int i = 0; i < 600; i++) {
    char p[400];
    snprintf(p, sizeof p, "%s/hdir/file_%04d_yyyyyyyyyyyyyyyyyyyy", stage, i);
    FILE *f = fopen(p, "w");
    if (f) { fprintf(f, "%d", i); fclose(f); }
  }
  int mkrc = run("%s -q -F -t ext4 -b 4096 -I 256 -O filetype,extents,64bit,flex_bg,metadata_csum,has_journal,dir_index -d %s %s 32M",
                 mke2fs_bin, stage, img);
  CHECK(mkrc == 0, "mke2fs dir_index+csum");
  if (mkrc) return;
  run("%s -fD %s >/dev/null 2>&1", e2fsck_bin, img);
  CHECK(mount_img(img, 0, 128) == 0, "mount ext4 htree");
  for (int i = 0; i < 600; i += 3) {
    char p[200];
    snprintf(p, sizeof p, "/EXT/hdir/file_%04d_yyyyyyyyyyyyyyyyyyyy", i);
    CHECK(unlink_at(p) == 0, "unlink htree csum %d", i);
  }
  CHECK(put("/EXT/hdir/after_idx", 0, (const uint8_t *)"csum-ok", 7) == 0, "add after idx");
  umount_img();
  CHECK(fsck(img, "ext4 dir_index+csum modified") == 0, "e2fsck clean after htree+csum");
}

static void scenario_ext4_jbd2_crash_mke2fs(void) {
  printf("scenario ext4_jbd2_crash_mke2fs (JBD2 write + crash replay + e2fsck)\n");
  char img[300], base[300], test[300];
  snprintf(img, sizeof img, "%s/jcrash.img", tmpdir);
  snprintf(base, sizeof base, "%s/jcrash.base", tmpdir);
  snprintf(test, sizeof test, "%s/jcrash.test", tmpdir);
  run("rm -f %s %s %s && truncate -s 32M %s", img, base, test, img);
  int mkrc = run("%s -q -F -t ext4 -b 4096 -I 256 -O filetype,extents,64bit,flex_bg,metadata_csum,has_journal,^dir_index %s >/dev/null 2>&1",
                 mke2fs_bin, img);
  CHECK(mkrc == 0, "mke2fs jcrash");
  if (mkrc) return;

  CHECK(mount_img(img, 0, 128) == 0, "mount jcrash");
  CHECK(mkdir_p("/EXT/jc") == 0, "mkdir jc");
  CHECK(ext2_flush(&FS) == 0, "init commit");
  run("cp %s %s", img, base);

  wlog_clear();
  wlog_on = 1;
  uint8_t pay[16384];
  fill(pay, sizeof pay, 555);
  CHECK(put("/EXT/jc/a.bin", 0, pay, sizeof pay) == 0, "put a.bin");
  CHECK(put("/EXT/jc/b.bin", 0, pay, 4096) == 0, "put b.bin");
  CHECK(ext2_flush(&FS) == 0, "jbd2 txn commit");
  wlog_on = 0;

  /* Replay the first half of the metadata writes (stopping right after
   * jbd2_commit_blocks wrote the txn + journal s_start != 0, before home
   * checkpoint overwrote home blocks), then verify ext2_mount + jbd2_replay
   * recovers cleanly under e2fsck -fn! */
  run("cp %s %s", base, test);
  int mid = wlog_n > 2 ? wlog_n / 2 : wlog_n;
  for (int k = 0; k < mid; k++) {
    int parts = (int)(wlog[k].nsec * 512 / 4096u);
    if (parts < 1) parts = 1;
    for (int p = 0; p < parts; p++) crash_apply(test, &wlog[k], 4096, p);
  }
  umount_img();
  CHECK(fsck(img, "jcrash clean") == 0, "e2fsck clean after jbd2");

  /* Mount crashed `test` image (triggers automatic jbd2_replay) and verify! */
  CHECK(mount_img(test, 0, 128) == 0, "mount crashed test (jbd2 replay)");
  umount_img();
  CHECK(fsck(test, "jcrash post-replay") == 0, "e2fsck clean after jbd2 replay");
  wlog_clear();
}

static void scenario_ext4_mknod_fifo_synth(void) {
  printf("scenario ext4_mknod_fifo_synth (EXT2_S_IFIFO + EXT2_FT_FIFO + fsck)\n");
  uint32_t bs = 4096u;
  uint32_t nblks = 256u;
  for (int with_j = 0; with_j <= 1; with_j++) {
    uint8_t *img = calloc(nblks, bs);
    struct ext2_fs *fs = calloc(1, sizeof *fs);
    CHECK(img && fs, "fifo alloc j=%d", with_j);
    if (img && fs) {
      h_format_ext4_csum(img, nblks, bs, with_j);
      struct h_ram ram = {img, (uint64_t)nblks * 8u};
      struct ext2_dev dev = {&ram, h_ram_read, h_ram_write, ram.nsecs, 0};
      fs->now = host_now;
      fs->alloc_buf = host_alloc;
      fs->cache_cap = 64;
      CHECK(ext2_mount(fs, &dev, 0) == 0, "fifo mount j=%d", with_j);

      uint32_t fino = 0;
      CHECK(ext2_mknod(fs, EXT2_ROOT_INO, "steam.pipe", 10,
                       EXT2_S_IFIFO | 0600, &fino) == 0,
            "fifo ext2_mknod j=%d", with_j);
      CHECK(fino != 0, "fifo ino nonzero j=%d", with_j);
      uint32_t dup_ino = 0;
      CHECK(ext2_mknod(fs, EXT2_ROOT_INO, "steam.pipe", 10,
                       EXT2_S_IFIFO | 0600, &dup_ino) == -EEXIST,
            "fifo duplicate EEXIST j=%d", with_j);
      CHECK(ext2_mknod(fs, EXT2_ROOT_INO, "badchr", 6,
                       EXT2_S_IFCHR | 0600, &dup_ino) == -EPERM,
            "fifo reject S_IFCHR EPERM j=%d", with_j);

      struct ext2_stat es;
      CHECK(ext2_stat(fs, fino, &es) == 0, "fifo ext2_stat j=%d", with_j);
      CHECK((es.mode & EXT2_S_IFMT) == EXT2_S_IFIFO && (es.mode & 0777) == 0600,
            "fifo mode S_IFIFO|0600 j=%d", with_j);
      CHECK(es.size == 0, "fifo zero size j=%d", with_j);

      uint64_t pos = 0;
      uint32_t rino = 0;
      uint8_t rft = 0;
      char rnm[EXT2_NAME_MAX + 1];
      int rnl = 0;
      int saw_fifo = 0;
      while (ext2_readdir(fs, EXT2_ROOT_INO, &pos, &rino, &rft, rnm, &rnl) > 0) {
        if (rnl == 10 && memcmp(rnm, "steam.pipe", 10) == 0) {
          CHECK(rino == fino && rft == EXT2_FT_FIFO, "fifo readdir ft j=%d",
                with_j);
          saw_fifo = 1;
        }
      }
      CHECK(saw_fifo, "fifo present in readdir j=%d", with_j);
      CHECK(ext2_umount(fs) == 0, "fifo umount 1 j=%d", with_j);

      struct ext4_fsck_opts fopts = {1, 0, 0, 0, 1};
      struct ext4_fsck_stats fstats;
      memset(&fstats, 0, sizeof fstats);
      CHECK(ext4_fsck_run(&dev, &fopts, malloc, free, 0, &fstats) ==
                EXT4_FSCK_OK,
            "fifo fsck clean after mknod j=%d", with_j);

      memset(fs, 0, sizeof *fs);
      fs->now = host_now;
      fs->alloc_buf = host_alloc;
      fs->cache_cap = 64;
      CHECK(ext2_mount(fs, &dev, 0) == 0, "fifo remount j=%d", with_j);
      CHECK(ext2_unlink(fs, EXT2_ROOT_INO, "steam.pipe", 10) == 0,
            "fifo unlink j=%d", with_j);
      CHECK(ext2_umount(fs) == 0, "fifo umount 2 j=%d", with_j);

      memset(&fstats, 0, sizeof fstats);
      CHECK(ext4_fsck_run(&dev, &fopts, malloc, free, 0, &fstats) ==
                EXT4_FSCK_OK,
            "fifo fsck clean after unlink j=%d", with_j);
    }
    free(fs);
    free(img);
  }
}

int main(void) {
  scenario_crc32c();
  scenario_part_probe();
  scenario_ext4_extents_synth();
  scenario_ext4_rw_synth();
  scenario_jbd2_synth();
  scenario_ext4_hardening_synth();
  scenario_ext4_mknod_fifo_synth();
  if (find_tool(mke2fs_bin, sizeof mke2fs_bin, "mke2fs") ||
      find_tool(e2fsck_bin, sizeof e2fsck_bin, "e2fsck") ||
      find_tool(debugfs_bin, sizeof debugfs_bin, "debugfs")) {
    printf("ext2_test: %d checks, %d failures (e2fsprogs scenarios SKIPPED on this host)\n",
           checks, failures);
    return failures ? 1 : 0;
  }
  snprintf(tmpdir, sizeof tmpdir, "/tmp/cp-ext2-host-XXXXXX");
  if (!mkdtemp(tmpdir)) {
    printf("FAIL mkdtemp\n");
    return 1;
  }
  printf("ext2_test: tools %s %s %s, scratch %s\n", mke2fs_bin, e2fsck_bin,
         debugfs_bin, tmpdir);
  scenario_read(1024, "");
  scenario_read(2048, "");
  scenario_read(4096, "-O ^dir_index");
  scenario_write(1024, "", 64);
  scenario_write(2048, "-O ^dir_index", 16);
  scenario_write(4096, "-O ^dir_index", 512);
  scenario_write(4096, "", 8); /* default ext2 features, tiny cache: eviction */
  scenario_htree();
  scenario_setattr(1024, 128);
  scenario_setattr(4096, 256);
  scenario_longpath();
  scenario_large_1k();
  scenario_corrupt();
  scenario_ext4_extents_mke2fs();
  scenario_ext4_rw_mke2fs(4096);
  scenario_ext4_rw_mke2fs(1024);
  scenario_ext4_dir_index_csum();
  scenario_ext4_jbd2_crash_mke2fs();
  {
    int d1 = 0, d4 = 0, dplain = 0;
    int de = 0;
    scenario_crash(1024, 1, 6, &d1, 512);
    scenario_crash(4096, 1, 12, &d4, 512);
    scenario_crash(4096, 1, 6, &de, 12);
    CHECK(d1 == 0 && d4 == 0, "ordered commit: no crash prefix is worse than a leak");
    scenario_crash(4096, 0, 8, &dplain, 512);
    CHECK(dplain > 0, "plain-order commit shows unsafe prefixes (the check is sensitive)");
  }
  if (failures && getenv("EXT2_TEST_KEEP"))
    printf("ext2_test: scratch kept at %s\n", tmpdir);
  else
    run("rm -rf %s", tmpdir);
  printf("ext2_test: %d checks, %d failures\n", checks, failures);
  printf(failures ? "ext2_test: FAIL\n" : "ext2_test: PASS\n");
  return failures ? 1 : 0;
}
