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

__attribute__((section(".text._start")))
void _start(void) {
  print_console("\n[EXT2ROOT] primary ext2 / + ESP /boot verification\n");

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

  if (failures == 0) {
    print_console("[EXT2ROOT] ALL PASSED\n");
  } else {
    print_console("[EXT2ROOT] FAILED: ");
    print_hex((long)failures);
    print_console("\n");
  }
  exit(failures);
}
