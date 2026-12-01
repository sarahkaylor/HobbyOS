/* src/user/linux_probe_pcache.c — Linux-ABI Unified Page Cache probe.
 *
 * Ordinary musl x86_64 static-PIE program (no HobbyOS headers).
 * Runs under tools/gate/t3_linux_probe.sh pcache.
 * Tests:
 *   1. read/write/pread/pwrite <-> mmap(MAP_SHARED) instant coherence
 *   2. mmap(MAP_SHARED) -> read()/pread() without msync/munmap
 *   3. MAP_PRIVATE copy-on-write isolation + shared read-only updates
 *   4. ftruncate shrink/grow tail-zero & remap behavior
 *   5. msync(MS_SYNC) persistence across reopen
 *   6. Large shared-mapping RSS / page-cache test (4 MiB file)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;

static void row(const char *fmt, ...) {
  char b[1024];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(b, sizeof b, fmt, ap);
  va_end(ap);
  if (n > 0)
    (void)!write(1, b, (size_t)(n < (int)sizeof b ? n : (int)sizeof b - 1));
}

#define CK(cond, ...)                                                          \
  do {                                                                         \
    int _ok = (cond);                                                          \
    int _e = errno;                                                            \
    char _m[800];                                                              \
    snprintf(_m, sizeof _m, __VA_ARGS__);                                      \
    row("[LP] %s %s (errno=%d)\n", _ok ? "ok  " : "FAIL", _m, _ok ? 0 : _e);   \
    if (!_ok) fails++;                                                         \
  } while (0)

static void run_suite_on(const char *path_prefix) {
  char f1[256], f2[256];
  snprintf(f1, sizeof f1, "%s/pc_coh.bin", path_prefix);
  snprintf(f2, sizeof f2, "%s/pc_big.bin", path_prefix);

  unlink(f1);
  int fd = open(f1, O_CREAT | O_RDWR | O_TRUNC, 0644);
  CK(fd >= 0, "open %s", f1);
  if (fd < 0) return;

  /* 1. Seed 4 pages via write(), then mmap(MAP_SHARED) + mmap(MAP_PRIVATE). */
  uint8_t pgbuf[4096];
  for (int pg = 0; pg < 4; pg++) {
    memset(pgbuf, 0x20 + pg, sizeof pgbuf);
    CK(write(fd, pgbuf, sizeof pgbuf) == (ssize_t)sizeof pgbuf,
       "write seed page %d", pg);
  }

  struct stat st;
  CK(fstat(fd, &st) == 0 && st.st_size == 16384, "fstat size=%lld",
     (long long)st.st_size);

  uint8_t *sh = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CK(sh != MAP_FAILED, "mmap MAP_SHARED");
  uint8_t *pr = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  CK(pr != MAP_FAILED, "mmap MAP_PRIVATE");

  if (sh != MAP_FAILED && pr != MAP_FAILED) {
    CK(sh[0] == 0x20 && sh[4096] == 0x21 && sh[8192] == 0x22 && sh[12288] == 0x23,
       "initial MAP_SHARED view matches write()");

    /* 2. pwrite() immediately visible in MAP_SHARED and un-COW'd MAP_PRIVATE. */
    const char *tag = "COHERENT_PWRITE";
    CK(pwrite(fd, tag, strlen(tag), 4100) == (ssize_t)strlen(tag), "pwrite page 1");
    CK(memcmp(sh + 4100, tag, strlen(tag)) == 0,
       "MAP_SHARED sees pwrite immediately");
    CK(memcmp(pr + 4100, tag, strlen(tag)) == 0,
       "un-COW'd MAP_PRIVATE sees pwrite immediately");

    /* 3. MAP_PRIVATE store breaks COW privately without leaking. */
    pr[4100] = 'X';
    CK(sh[4100] == 'C', "MAP_PRIVATE write isolated from MAP_SHARED");

    /* 4. MAP_SHARED store immediately visible to pread() without msync! */
    memcpy(sh + 8200, "SH_TO_PREAD", 11);
    char rbuf[32] = {0};
    CK(pread(fd, rbuf, 11, 8200) == 11 && memcmp(rbuf, "SH_TO_PREAD", 11) == 0,
       "pread sees MAP_SHARED store immediately");

    /* 5. msync + close + reopen persistence check. */
    CK(msync(sh, 16384, MS_SYNC) == 0, "msync MS_SYNC");

    /* 6. ftruncate shrink -> tail zero & remap shrink check. */
    CK(ftruncate(fd, 8205) == 0, "ftruncate shrink to 8205");
    CK(fstat(fd, &st) == 0 && st.st_size == 8205, "fstat after shrink");
    CK(pread(fd, rbuf, 32, 8200) == 5 && memcmp(rbuf, "SH_TO", 5) == 0,
       "pread clipped cleanly at new EOF");

    /* ftruncate grow -> zero-filled hole visible in read/mmap. */
    CK(ftruncate(fd, 12288) == 0, "ftruncate grow to 12288");
    CK(sh[8205] == 0 && sh[9000] == 0, "regrown tail zeroed in MAP_SHARED");

    munmap(pr, 16384);
    munmap(sh, 16384);
  }
  close(fd);

  /* Reopen and verify persistence after msync/ftruncate. */
  fd = open(f1, O_RDONLY);
  CK(fd >= 0, "reopen %s", f1);
  if (fd >= 0) {
    char vbuf[32] = {0};
    CK(pread(fd, vbuf, 15, 4100) == 15 &&
           memcmp(vbuf, "COHERENT_PWRITE", 15) == 0,
       "reopen verifies pwrite survived msync");
    CK(pread(fd, vbuf, 5, 8200) == 5 && memcmp(vbuf, "SH_TO", 5) == 0,
       "reopen verifies MAP_SHARED store survived msync");
    close(fd);
  }
  unlink(f1);

  /* 7. Large shared mapping RSS / read-write coherence test (2 MiB). */
  const size_t big_sz = 2 * 1024 * 1024;
  unlink(f2);
  fd = open(f2, O_CREAT | O_RDWR | O_TRUNC, 0644);
  CK(fd >= 0, "open big %s", f2);
  if (fd >= 0) {
    for (size_t off = 0; off < big_sz; off += sizeof pgbuf) {
      uint32_t tag32 = (uint32_t)(off / sizeof pgbuf) ^ 0xA55A1234U;
      memset(pgbuf, 0, sizeof pgbuf);
      memcpy(pgbuf, &tag32, sizeof tag32);
      if (write(fd, pgbuf, sizeof pgbuf) != (ssize_t)sizeof pgbuf) {
        CK(0, "big write failed at %zu", off);
        break;
      }
    }
    uint8_t *big = mmap(NULL, big_sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CK(big != MAP_FAILED, "mmap big 2MiB MAP_SHARED");
    if (big != MAP_FAILED) {
      int bad = 0;
      for (size_t off = 0; off < big_sz; off += 4096) {
        uint32_t exp = (uint32_t)(off / 4096) ^ 0xA55A1234U;
        uint32_t got = 0;
        memcpy(&got, big + off, sizeof got);
        if (got != exp) {
          bad++;
          break;
        }
        uint32_t nval = exp ^ 0xFFFFFFFFU;
        memcpy(big + off + 64, &nval, sizeof nval);
      }
      CK(bad == 0, "big 2MiB MAP_SHARED reads matched writes");
      CK(msync(big, big_sz, MS_SYNC) == 0, "msync big 2MiB");
      uint32_t chk = 0;
      CK(pread(fd, &chk, sizeof chk, 4096 * 300 + 64) == sizeof chk &&
             chk == (300U ^ 0xA55A1234U ^ 0xFFFFFFFFU),
         "pread sees mutated page 300 in big file");
      munmap(big, big_sz);
    }
    close(fd);
    unlink(f2);
  }
}

int main(void) {
  struct stat st;
  if (stat("/EXT", &st) == 0 && S_ISDIR(st.st_mode)) {
    row("[LP] testing ext2 /EXT\n");
    run_suite_on("/EXT");
  } else {
    row("[LP] /EXT absent, testing root /\n");
    run_suite_on("");
  }
  row("[LP] done rc=%d\n", fails);
  return fails ? 1 : 0;
}
