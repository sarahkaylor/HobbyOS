/*
 * EXT2ROOT.BIN — In-OS integration verification for ext2 as primary root `/`.
 *
 * Tests directly on `/` (and checks `/boot` FAT16 ESP presence):
 *   1. Symlinks (symlink, lstat, stat, readlink, open/read through symlink)
 *   2. Hardlinks (link, st_nlink == 2, shared st_ino, unlink original persistence)
 *   3. chmod / stat permissions (mode bits 0750, 0644)
 *   4. >100-char filename create / stat / read / unlink
 *   5. Sparse file (lseek past 128 KiB + tail write + zero-hole verification)
 *   6. Unlinked-while-open persistence (write, unlink, verify ENOENT, read/write fd)
 *   7. >10 MiB sequential write + reopen + byte-exact readback on `/`
 *
 * Skips cleanly if booted on a FAT16 root (`ROOT_FS=fat16`).
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include "libc.h"

static int failures = 0;

static int slen(const char *s) {
  int n = 0;
  while (s[n]) n++;
  return n;
}

static int mem_eq(const void *a, const void *b, int n) {
  const uint8_t *pa = (const uint8_t *)a;
  const uint8_t *pb = (const uint8_t *)b;
  for (int i = 0; i < n; i++) {
    if (pa[i] != pb[i]) return 0;
  }
  return 1;
}

static void report(const char *what, int ok) {
  print_console("[EXT2ROOT] ");
  if (ok) {
    print_console("PASS ");
  } else {
    print_console("FAIL ");
    failures++;
  }
  print_console(what);
  print_console("\n");
}

static int write_all(int fd, const void *buf, int len) {
  const uint8_t *p = (const uint8_t *)buf;
  int done = 0;
  while (done < len) {
    int w = (int)write(fd, p + done, (size_t)(len - done));
    if (w <= 0) return -1;
    done += w;
  }
  return done;
}

static int read_all(int fd, void *buf, int len) {
  uint8_t *p = (uint8_t *)buf;
  int done = 0;
  while (done < len) {
    int r = (int)read(fd, p + done, (size_t)(len - done));
    if (r < 0) return -1;
    if (r == 0) break;
    done += r;
  }
  return done;
}

static int create_file(const char *path, const void *data, int len, int mode) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (fd < 0) return -1;
  int w = write_all(fd, data, len);
  close(fd);
  return (w == len) ? 0 : -1;
}

static uint8_t big_buf[65536];

static uint8_t pattern_byte(uint32_t offset) {
  uint32_t pg = offset >> 12;
  uint32_t in_pg = offset & 0xFFFu;
  return (uint8_t)((pg * 131u + in_pg * 17u + (pg >> 8)) & 0xFFu);
}

#define E2R_DIR "/_e2r_tmp"

static void test_symlinks_and_hardlinks(void) {
  const char *tgt = E2R_DIR "/_e2r_tgt.txt";
  const char *sym = E2R_DIR "/_e2r_sym";
  const char *hrd = E2R_DIR "/_e2r_hard";
  const char *payload = "ext2-root-link-payload";
  int plen = slen(payload);

  unlink(sym);
  unlink(hrd);
  unlink(tgt);

  report("create symlink target on /",
         create_file(tgt, payload, plen, 0644) == 0);

  int s_rc = symlink(tgt, sym);
  report("symlink() on / returns 0", s_rc == 0);

  struct stat lst;
  int ls_rc = lstat(sym, &lst);
  report("lstat(symlink) reports S_ISLNK",
         ls_rc == 0 && S_ISLNK(lst.st_mode));

  struct stat st;
  int st_rc = stat(sym, &st);
  report("stat(symlink) follows to regular file",
         st_rc == 0 && S_ISREG(st.st_mode) && st.st_size == plen);

  char rbuf[64];
  long rlen = readlink(sym, rbuf, sizeof rbuf);
  report("readlink() returns target string",
         rlen == slen(tgt) && mem_eq(rbuf, tgt, (int)rlen));

  int sfd = open(sym, O_RDONLY);
  char fbuf[64];
  int fn = (sfd >= 0) ? read_all(sfd, fbuf, plen) : -1;
  if (sfd >= 0) close(sfd);
  report("open/read through symlink matches target",
         fn == plen && mem_eq(fbuf, payload, plen));

  unlink(sym);
  report("unlink symlink preserves target",
         stat(tgt, &st) == 0 && st.st_size == plen);

  int l_rc = link(tgt, hrd);
  report("link() hardlink on / returns 0", l_rc == 0);

  struct stat st2;
  int ok_nlink = (stat(tgt, &st) == 0 && stat(hrd, &st2) == 0 &&
                  st.st_ino == st2.st_ino && st.st_nlink == 2 &&
                  st2.st_nlink == 2);
  report("hardlink shares inode with nlink == 2", ok_nlink);

  unlink(tgt);
  int hfd = open(hrd, O_RDONLY);
  int hn = (hfd >= 0) ? read_all(hfd, fbuf, plen) : -1;
  if (hfd >= 0) close(hfd);
  int ok_surv = (stat(tgt, &st) < 0 && stat(hrd, &st2) == 0 &&
                 st2.st_nlink == 1 && hn == plen && mem_eq(fbuf, payload, plen));
  report("hardlink persists after unlinking original", ok_surv);

  unlink(hrd);
}

static void test_chmod_stat(void) {
  const char *p = E2R_DIR "/_e2r_perm.txt";
  unlink(p);
  int ok = (create_file(p, "perm", 4, 0644) == 0);
  struct stat st;
  ok = ok && (chmod(p, 0750) == 0) && (stat(p, &st) == 0) &&
       ((st.st_mode & 0777) == 0750);
  ok = ok && (chmod(p, 0644) == 0) && (stat(p, &st) == 0) &&
       ((st.st_mode & 0777) == 0644);
  unlink(p);
  report("chmod()/stat() updates and reads mode bits on /", ok);
}

static void test_long_filename(void) {
  /* 140-char filename (> 100 chars) in ext2 root subdir E2R_DIR */
  static char lpath[176];
  int idx = 0;
  const char *dir = E2R_DIR "/";
  for (int i = 0; dir[i]; i++) lpath[idx++] = dir[i];
  const char *pfx = "_e2r_longname_";
  for (int i = 0; pfx[i]; i++) lpath[idx++] = pfx[i];
  int name_start = idx - (int)sizeof("_e2r_longname_") + 1;
  while (idx - name_start < 140) {
    lpath[idx] = (char)('a' + (idx % 26));
    idx++;
  }
  lpath[idx] = '\0';

  const char *msg = "long-filename-over-100-chars-ext2-root";
  int mlen = slen(msg);
  unlink(lpath);

  int ok = (create_file(lpath, msg, mlen, 0644) == 0);
  struct stat st;
  ok = ok && (stat(lpath, &st) == 0) && (st.st_size == mlen);
  int fd = open(lpath, O_RDONLY);
  char buf[64];
  int rn = (fd >= 0) ? read_all(fd, buf, mlen) : -1;
  if (fd >= 0) close(fd);
  ok = ok && (rn == mlen) && mem_eq(buf, msg, mlen);
  ok = ok && (unlink(lpath) == 0);
  report(">100-char filename create/stat/read/unlink on /", ok);
}

static void test_sparse_file(void) {
  const char *p = E2R_DIR "/_e2r_sparse.bin";
  unlink(p);

  int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
  int ok = (fd >= 0);
  if (ok) {
    ok = (lseek(fd, 128 * 1024, SEEK_SET) == 128 * 1024);
    ok = ok && (write_all(fd, "TAIL", 4) == 4);
    struct stat st;
    ok = ok && (fstat(fd, &st) == 0) && (st.st_size == 128 * 1024 + 4);
    close(fd);
  }

  fd = open(p, O_RDONLY);
  ok = ok && (fd >= 0);
  if (fd >= 0) {
    int n0 = read_all(fd, big_buf, 4096);
    ok = ok && (n0 == 4096);
    for (int i = 0; i < 4096 && ok; i++) {
      if (big_buf[i] != 0) ok = 0;
    }
    ok = ok && (lseek(fd, 64 * 1024, SEEK_SET) == 64 * 1024);
    int n1 = read_all(fd, big_buf, 4096);
    ok = ok && (n1 == 4096);
    for (int i = 0; i < 4096 && ok; i++) {
      if (big_buf[i] != 0) ok = 0;
    }
    ok = ok && (lseek(fd, 128 * 1024, SEEK_SET) == 128 * 1024);
    char t[4];
    ok = ok && (read_all(fd, t, 4) == 4) && mem_eq(t, "TAIL", 4);
    close(fd);
  }
  unlink(p);
  report("sparse file hole zero-fill + tail readback on /", ok);
}

static void test_unlinked_while_open(void) {
  const char *p = E2R_DIR "/_e2r_uwo.bin";
  unlink(p);

  int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
  int ok = (fd >= 0);
  if (ok) {
    for (int i = 0; i < 8192; i++) big_buf[i] = pattern_byte((uint32_t)i);
    ok = (write_all(fd, big_buf, 8192) == 8192);
    ok = ok && (unlink(p) == 0);

    struct stat st;
    ok = ok && (stat(p, &st) < 0);
    ok = ok && (lseek(fd, 0, SEEK_SET) == 0);
    int rn = read_all(fd, big_buf + 8192, 8192);
    ok = ok && (rn == 8192) && mem_eq(big_buf, big_buf + 8192, 8192);

    /* Append another 4 KiB while still unlinked and read it back */
    for (int i = 0; i < 4096; i++) big_buf[i] = pattern_byte((uint32_t)(8192 + i));
    ok = ok && (write_all(fd, big_buf, 4096) == 4096);
    ok = ok && (lseek(fd, 8192, SEEK_SET) == 8192);
    rn = read_all(fd, big_buf + 4096, 4096);
    ok = ok && (rn == 4096) && mem_eq(big_buf, big_buf + 4096, 4096);
    close(fd);
  }
  report("unlinked-while-open read/write persistence on /", ok);
}

static void test_large_11mib_rw(void) {
  const char *p = E2R_DIR "/_e2r_11mib.bin";
  const uint32_t total = 11u * 1024u * 1024u;
  const uint32_t chunk = sizeof(big_buf);
  unlink(p);

  int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  int ok = (fd >= 0);
  if (fd >= 0) {
    for (uint32_t off = 0; off < total && ok; off += chunk) {
      for (uint32_t i = 0; i < chunk; i++) {
        big_buf[i] = pattern_byte(off + i);
      }
      if (write_all(fd, big_buf, (int)chunk) != (int)chunk) ok = 0;
    }
    close(fd);
  }

  struct stat st;
  ok = ok && (stat(p, &st) == 0) && ((uint32_t)st.st_size == total);

  fd = open(p, O_RDONLY);
  ok = ok && (fd >= 0);
  if (fd >= 0) {
    for (uint32_t off = 0; off < total && ok; off += chunk) {
      if (read_all(fd, big_buf, (int)chunk) != (int)chunk) {
        ok = 0;
        break;
      }
      for (uint32_t i = 0; i < chunk; i++) {
        if (big_buf[i] != pattern_byte(off + i)) {
          ok = 0;
          break;
        }
      }
    }
    close(fd);
  }
  unlink(p);
  report(">10 MiB (11 MiB) write + reopen + verify on /", ok);
}

static void wr16_le(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static int run_fsck_prog(const char *prog, const char *args, char *out, int cap,
                         int *exit_code) {
  int p[2];
  if (pipe(p) != 0) return -1;
  int pid = spawn2(prog, -1, p[1], p[1], args);
  int tries = 0;
  while (pid <= 0 && tries < 100) {
    usleep(25000);
    pid = spawn2(prog, -1, p[1], p[1], args);
    tries++;
  }
  close(p[1]);
  if (pid <= 0) {
    close(p[0]);
    return -1;
  }
  int n = 0;
  while (n + 1 < cap) {
    int r = (int)read(p[0], out + n, (size_t)(cap - 1 - n));
    if (r <= 0) break;
    n += r;
  }
  close(p[0]);
  out[n] = '\0';
  int st = 0;
  if (waitpid(pid, &st, 0) < 0) return -1;
  if (!WIFEXITED(st)) return -1;
  *exit_code = WEXITSTATUS(st);
  return 0;
}

static int run_fsck_cmd(const char *args, char *out, int cap, int *exit_code) {
  return run_fsck_prog("/FSCKEXT4.BIN", args, out, cap, exit_code);
}

/* Castagnoli CRC32C (0x82F63B78), un-inverted accumulator, matching ext4. */
static uint32_t e2r_crc32c(uint32_t crc, const uint8_t *buf, size_t len) {
  for (size_t i = 0; i < len; i++) {
    crc ^= (uint32_t)buf[i];
    for (int b = 0; b < 8; b++) {
      uint32_t mask = -(crc & 1u);
      crc = (crc >> 1) ^ (0x82F63B78u & mask);
    }
  }
  return crc;
}

static int create_tiny_ext4_image(const char *path, int make_dirty) {
  /* 64 x 4 KiB blocks = 256 KiB valid ext4 image (extents, 64bit, metadata_csum,
   * extra_isize, sparse_super, filetype) for in-OS FSCKEXT4.BIN verification.
   * When make_dirty != 0, clears EXT2_VALID_FS, leaks block bit 20, and drifts
   * GDT/SB free block counts (with valid checksums) so -n returns 4 and -p
   * repairs cleanly to return 1. */
  const uint32_t nblks = 64u;
  const uint32_t bs = 4096u;
  static uint8_t sb[1024];
  static uint8_t blk[4096];
  static uint8_t bbm[4096];
  static uint8_t ibm[4096];

  for (int i = 0; i < 1024; i++) sb[i] = 0;
  for (int i = 0; i < 4096; i++) { bbm[i] = 0; ibm[i] = 0; }

  /* Block bitmap: blocks 0..6 used (SB+GDT+bbm+ibm+2 itab+rootdir) */
  bbm[0] = 0x7Fu;
  if (make_dirty) bbm[20 >> 3] |= (uint8_t)(1u << (20 & 7u));
  for (uint32_t b = nblks; b < bs * 8u; b++) {
    bbm[b >> 3] |= (uint8_t)(1u << (b & 7u));
  }
  /* Inode bitmap: inodes 1..10 used (first_ino = 11, root = 2) */
  ibm[0] = 0xFFu;
  ibm[1] = 0x03u;
  for (uint32_t i = 32u; i < bs * 8u; i++) {
    ibm[i >> 3] |= (uint8_t)(1u << (i & 7u));
  }

  uint32_t free_b = make_dirty ? (nblks - 7u + 3u) : (nblks - 7u);
  uint32_t free_i = 22u;

  wr32_le(sb + 0x00, 32u);            /* s_inodes_count */
  wr32_le(sb + 0x04, nblks);          /* s_blocks_count */
  wr32_le(sb + 0x0C, free_b);         /* s_free_blocks_count */
  wr32_le(sb + 0x10, free_i);         /* s_free_inodes_count */
  wr32_le(sb + 0x14, 0u);             /* s_first_data_block */
  wr32_le(sb + 0x18, 2u);             /* s_log_block_size (4096) */
  wr32_le(sb + 0x20, nblks);          /* s_blocks_per_group */
  wr32_le(sb + 0x28, 32u);            /* s_inodes_per_group */
  wr16_le(sb + 0x36, 20u);            /* s_max_mnt_count */
  wr16_le(sb + 0x38, 0xEF53u);        /* s_magic */
  wr16_le(sb + 0x3A, make_dirty ? 0u : 1u); /* s_state */
  wr16_le(sb + 0x3C, 1u);             /* s_errors */
  wr32_le(sb + 0x4C, 1u);             /* s_rev_level */
  wr32_le(sb + 0x54, 11u);            /* s_first_ino */
  wr16_le(sb + 0x58, 256u);           /* s_inode_size */
  /* INCOMPAT: FILETYPE(0x2) | EXTENTS(0x40) | 64BIT(0x80) */
  wr32_le(sb + 0x60, 0x00C2u);
  /* RO_COMPAT: SPARSE_SUPER(0x1) | EXTRA_ISIZE(0x40) | METADATA_CSUM(0x400) */
  wr32_le(sb + 0x64, 0x0441u);
  for (int i = 0; i < 16; i++) sb[0x68 + i] = (uint8_t)(0x40 + i);
  wr16_le(sb + 0xFE, 64u);            /* s_desc_size (64-bit GDT) */
  sb[0x175] = 1u;                     /* s_checksum_type = CRC32C */
  wr32_le(sb + 0x3FC, e2r_crc32c(~0u, sb, 0x3FC));

  uint32_t seed = e2r_crc32c(~0u, sb + 0x68, 16);

  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return -1;

  for (uint32_t b = 0; b < nblks; b++) {
    for (int i = 0; i < 4096; i++) blk[i] = 0;
    if (b == 0) {
      for (int i = 0; i < 1024; i++) blk[1024 + i] = sb[i];
    } else if (b == 1) {
      /* 64-byte Group Descriptor 0 with bitmap & GDT CRC32C checksums */
      wr32_le(blk + 0x00, 2u);        /* bg_block_bitmap */
      wr32_le(blk + 0x04, 3u);        /* bg_inode_bitmap */
      wr32_le(blk + 0x08, 4u);        /* bg_inode_table (2 blocks: 4..5) */
      wr16_le(blk + 0x0C, (uint16_t)free_b);
      wr16_le(blk + 0x0E, (uint16_t)free_i);
      wr16_le(blk + 0x10, 1u);        /* bg_used_dirs_count */
      uint32_t bbm_cs = e2r_crc32c(seed, bbm, nblks / 8u);
      uint32_t ibm_cs = e2r_crc32c(seed, ibm, 32u / 8u);
      wr16_le(blk + 0x18, (uint16_t)(bbm_cs & 0xFFFFu));
      wr16_le(blk + 0x38, (uint16_t)(bbm_cs >> 16));
      wr16_le(blk + 0x1A, (uint16_t)(ibm_cs & 0xFFFFu));
      wr16_le(blk + 0x3A, (uint16_t)(ibm_cs >> 16));
      uint8_t gle[4] = {0, 0, 0, 0};
      uint8_t z2[2] = {0, 0};
      uint32_t gcs = e2r_crc32c(seed, gle, 4);
      gcs = e2r_crc32c(gcs, blk, 0x1E);
      gcs = e2r_crc32c(gcs, z2, 2);
      gcs = e2r_crc32c(gcs, blk + 0x20, 32u);
      wr16_le(blk + 0x1E, (uint16_t)(gcs & 0xFFFFu));
    } else if (b == 2) {
      for (int i = 0; i < 4096; i++) blk[i] = bbm[i];
    } else if (b == 3) {
      for (int i = 0; i < 4096; i++) blk[i] = ibm[i];
    } else if (b == 4) {
      /* Root inode (ino 2 -> index 1 -> offset 256) with extent tree & csum */
      uint8_t *r = blk + 256;
      wr16_le(r + 0x00, 0x4000u | 0755u);
      wr32_le(r + 0x04, bs);
      wr16_le(r + 0x1A, 2u);
      wr32_le(r + 0x1C, 8u);          /* 8 x 512B sectors */
      wr32_le(r + 0x20, 0x00080000u); /* EXT4_EXTENTS_FL */
      wr16_le(r + 0x28 + 0, 0xF30Au); /* eh_magic */
      wr16_le(r + 0x28 + 2, 1u);      /* eh_entries */
      wr16_le(r + 0x28 + 4, 4u);      /* eh_max */
      wr16_le(r + 0x28 + 6, 0u);      /* eh_depth */
      wr32_le(r + 0x28 + 12 + 0, 0u); /* ee_block */
      wr16_le(r + 0x28 + 12 + 4, 1u); /* ee_len */
      wr32_le(r + 0x28 + 12 + 8, 6u); /* ee_start_lo = block 6 */
      wr32_le(r + 0x64, 1u);          /* i_generation */
      wr16_le(r + 0x80, 32u);         /* i_extra_isize */
      uint8_t le_ino[4], le_gen[4], z2[2] = {0, 0};
      wr32_le(le_ino, 2u);
      wr32_le(le_gen, 1u);
      uint32_t ics = e2r_crc32c(seed, le_ino, 4);
      ics = e2r_crc32c(ics, le_gen, 4);
      ics = e2r_crc32c(ics, r, 0x7C);
      ics = e2r_crc32c(ics, z2, 2);
      ics = e2r_crc32c(ics, r + 0x7E, 2);
      ics = e2r_crc32c(ics, r + 0x80, 2);
      ics = e2r_crc32c(ics, z2, 2);
      ics = e2r_crc32c(ics, r + 0x84, 256u - 0x84u);
      wr16_le(r + 0x7C, (uint16_t)(ics & 0xFFFFu));
      wr16_le(r + 0x82, (uint16_t)(ics >> 16));
    } else if (b == 6) {
      /* Root dir block with '.' and '..' + ext4_dir_entry_tail CRC32C */
      wr32_le(blk + 0, 2u);
      wr16_le(blk + 4, 12u);
      blk[6] = 1u;
      blk[7] = 2u;
      blk[8] = '.';
      wr32_le(blk + 12, 2u);
      wr16_le(blk + 16, (uint16_t)(bs - 24u));
      blk[18] = 2u;
      blk[19] = 2u;
      blk[20] = '.';
      blk[21] = '.';
      uint8_t *tail = blk + bs - 12u;
      wr32_le(tail + 0, 0u);
      wr16_le(tail + 4, 12u);
      tail[6] = 0u;
      tail[7] = 0xDEu; /* EXT4_FT_DIR_CSUM */
      uint8_t le_ino[4], le_gen[4];
      wr32_le(le_ino, 2u);
      wr32_le(le_gen, 1u);
      uint32_t dcs = e2r_crc32c(seed, le_ino, 4);
      dcs = e2r_crc32c(dcs, le_gen, 4);
      dcs = e2r_crc32c(dcs, blk, bs - 12u);
      wr32_le(tail + 8, dcs);
    }
    if (write_all(fd, blk, 4096) != 4096) {
      close(fd);
      unlink(path);
      return -1;
    }
  }
  close(fd);
  return 0;
}

static int create_tiny_ext2_image(const char *path) {
  /* 64 x 4 KiB blocks = 256 KiB valid ext2 image for fsck smoke check. */
  const uint32_t nblks = 64u;
  static uint8_t blk[4096];
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return -1;

  for (uint32_t b = 0; b < nblks; b++) {
    for (int i = 0; i < 4096; i++) blk[i] = 0;
    if (b == 0) {
      uint8_t *sb = blk + 1024;
      wr32_le(sb + 0, 32u);            /* s_inodes_count */
      wr32_le(sb + 4, nblks);          /* s_blocks_count */
      wr32_le(sb + 8, 0u);             /* s_r_blocks_count */
      wr32_le(sb + 12, nblks - 7u);    /* s_free_blocks_count */
      wr32_le(sb + 16, 21u);           /* s_free_inodes_count */
      wr32_le(sb + 20, 0u);            /* s_first_data_block */
      wr32_le(sb + 24, 2u);            /* s_log_block_size (4096) */
      wr32_le(sb + 32, nblks);         /* s_blocks_per_group */
      wr32_le(sb + 40, 32u);           /* s_inodes_per_group */
      wr16_le(sb + 56, 0xEF53u);       /* s_magic */
      wr16_le(sb + 58, 1u);            /* s_state = EXT2_VALID_FS */
      wr32_le(sb + 76, 1u);            /* s_rev_level */
      wr32_le(sb + 84, 11u);           /* s_first_ino */
      wr16_le(sb + 88, 256u);          /* s_inode_size */
      wr32_le(sb + 96, 0x0002u);       /* INCOMPAT_FILETYPE */
      wr32_le(sb + 100, 0x0001u);      /* RO_COMPAT_SPARSE_SUPER */
    } else if (b == 1) {
      wr32_le(blk + 0, 2u);            /* bg_block_bitmap */
      wr32_le(blk + 4, 3u);            /* bg_inode_bitmap */
      wr32_le(blk + 8, 4u);            /* bg_inode_table */
      wr16_le(blk + 12, (uint16_t)(nblks - 7u));
      wr16_le(blk + 14, 21u);
      wr16_le(blk + 16, 1u);           /* bg_used_dirs_count */
    } else if (b == 2) {
      blk[0] = 0x7Fu;                  /* blocks 0..6 used */
      for (int i = 8; i < 4096; i++) blk[i] = 0xFFu;
    } else if (b == 3) {
      blk[0] = 0xFFu;
      blk[1] = 0x07u;                  /* inodes 1..11 used */
      for (int i = 4; i < 4096; i++) blk[i] = 0xFFu;
    } else if (b == 4) {
      uint8_t *r = blk + 256;          /* inode 2 */
      wr16_le(r + 0, 0x4000u | 0755u);
      wr32_le(r + 4, 4096u);
      wr16_le(r + 26, 2u);
      wr32_le(r + 28, 8u);
      wr32_le(r + 40, 6u);
    } else if (b == 6) {
      wr32_le(blk + 0, 2u);
      wr16_le(blk + 4, 12u);
      blk[6] = 1u;
      blk[7] = 2u;
      blk[8] = '.';
      wr32_le(blk + 12, 2u);
      wr16_le(blk + 16, 4084u);
      blk[18] = 2u;
      blk[19] = 2u;
      blk[20] = '.';
      blk[21] = '.';
    }
    if (write_all(fd, blk, 4096) != 4096) {
      close(fd);
      unlink(path);
      return -1;
    }
  }
  close(fd);
  return 0;
}

static void test_root_statvfs_and_fsck_smoke(void) {
  struct statvfs sv;
  /* HobbyOS libc statvfs() reports volume totals in 512B units (SYS_SYSINFO 7)
   * or filesystem block units (4096B); verify valid geometry, >=64 MiB volume,
   * and >=255-byte filename support. */
  int sv_ok = (statvfs("/", &sv) == 0 && sv.f_bsize > 0 && sv.f_blocks > 0 &&
               (uint64_t)sv.f_bsize * (uint64_t)sv.f_blocks >= (64ull * 1024ull * 1024ull) &&
               sv.f_namemax >= 255);
  report("statvfs(\"/\") reports valid volume (>=64 MiB) and >=255 namelen", sv_ok);

  struct stat fst;
  int bin_ok = (stat("/FSCKEXT4.BIN", &fst) == 0 && S_ISREG(fst.st_mode) &&
                (fst.st_mode & 0111) != 0 && fst.st_size > 0);
  report("/FSCKEXT4.BIN exists and is executable", bin_ok);

  struct stat sbin_st;
  int sbin_ok = (stat("/sbin/fsck.ext4", &sbin_st) == 0 &&
                 S_ISREG(sbin_st.st_mode) && (sbin_st.st_mode & 0111) != 0);
  report("/sbin/fsck.ext4 exists and is executable", sbin_ok);

  char out[512];
  int rc = -1;
  int help_ok = (run_fsck_cmd("-h", out, sizeof out, &rc) == 0 && rc == 0);
  report("/FSCKEXT4.BIN -h exits cleanly (rc=0)", help_ok);

  const char *img = E2R_DIR "/_e2r_fsck.img";
  unlink(img);
  int img_ok = (create_tiny_ext2_image(img) == 0);
  if (img_ok) {
    rc = -1;
    img_ok = (run_fsck_cmd("-n " E2R_DIR "/_e2r_fsck.img", out, sizeof out, &rc) == 0 &&
              rc == 0);
  }
  unlink(img);
  report("/FSCKEXT4.BIN -n on ext2 image exits cleanly (rc=0)", img_ok);

  const char *ext4_img = E2R_DIR "/_e2r_fsck4.img";
  unlink(ext4_img);
  int ext4_clean_ok = (create_tiny_ext4_image(ext4_img, 0) == 0);
  if (ext4_clean_ok) {
    rc = -1;
    ext4_clean_ok = (run_fsck_cmd("-n " E2R_DIR "/_e2r_fsck4.img", out, sizeof out, &rc) == 0 &&
                     rc == 0);
  }
  report("/FSCKEXT4.BIN -n on clean ext4 image (extents+csum) exits rc=0", ext4_clean_ok);

  unlink(ext4_img);
  int ext4_repair_ok = (create_tiny_ext4_image(ext4_img, 1) == 0);
  if (ext4_repair_ok) {
    int rc_ro = -1, rc_fix = -1, rc_post = -1, rc_sbin = -1;
    int ok1 = (run_fsck_cmd("-n " E2R_DIR "/_e2r_fsck4.img", out, sizeof out, &rc_ro) == 0 &&
               rc_ro == 4);
    int ok2 = (run_fsck_cmd("-p " E2R_DIR "/_e2r_fsck4.img", out, sizeof out, &rc_fix) == 0 &&
               rc_fix == 1);
    int ok3 = (run_fsck_cmd("-n " E2R_DIR "/_e2r_fsck4.img", out, sizeof out, &rc_post) == 0 &&
               rc_post == 0);
    int ok4 = (run_fsck_prog("/sbin/fsck.ext4", "-a -f " E2R_DIR "/_e2r_fsck4.img",
                             out, sizeof out, &rc_sbin) == 0 &&
               rc_sbin == 0);
    ext4_repair_ok = (ok1 && ok2 && ok3 && ok4);
  }
  unlink(ext4_img);
  report("/FSCKEXT4.BIN ext4 dirty (-n=4 -> -p=1 -> -n=0) + /sbin/fsck.ext4 -a -f=0",
         ext4_repair_ok);
}

__attribute__((section(".text._start")))
void _start(void) {
  print_console("\n[EXT2ROOT] primary ext4/ext2 / + ESP /boot verification\n");

  /* Detect whether / is ext2 by probing symlink() support inside E2R_DIR so
   * concurrent directory scans on / (e.g., LFN_T.BIN) never see shifting
   * dirent offsets.  On FAT16 root mkdir/symlink fails with EPERM. */
  (void)mkdir(E2R_DIR, 0755);
  const char *probe_tgt = E2R_DIR "/_e2r_probe_t";
  const char *probe_sym = E2R_DIR "/_e2r_probe_s";
  unlink(probe_sym);
  unlink(probe_tgt);
  if (create_file(probe_tgt, "x", 1, 0644) == 0) {
    int rc = symlink(probe_tgt, probe_sym);
    int err = errno;
    unlink(probe_sym);
    unlink(probe_tgt);
    if (rc != 0 && err == EPERM) {
      print_console("[EXT2ROOT] SKIP (root is FAT16, not ext2)\n");
      exit(0);
    }
  }

  struct stat bst;
  int boot_ok = (stat("/boot", &bst) == 0 && S_ISDIR(bst.st_mode) &&
                 stat("/boot/boot/limine.conf", &bst) == 0 && bst.st_size > 0);
  report("/boot ESP FAT16 mounted and readable", boot_ok);

  test_symlinks_and_hardlinks();
  test_chmod_stat();
  test_long_filename();
  test_sparse_file();
  test_unlinked_while_open();
  test_large_11mib_rw();
  test_root_statvfs_and_fsck_smoke();

  if (failures == 0) {
    print_console("[EXT2ROOT] ALL PASSED\n");
  } else {
    print_console("[EXT2ROOT] FAILED: ");
    print_hex((long)failures);
    print_console("\n");
  }
  exit(failures);
}
