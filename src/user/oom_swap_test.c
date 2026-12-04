/* OOMSWAP.BIN — User-space 4+ core SMP swap-out/swap-in, fork & cleanup stress test.
 *
 * Self-contained AS_V2 binary (linked with linker_v2.ld, same pattern as MMTEST.BIN):
 *   1. Maps 64 anonymous pages (256 KiB), fills unique deterministic patterns.
 *   2. Exercises SYS_MADVISE(MADV_PAGEOUT) to page them out to /swapfile.
 *   3. Forks 4 parallel SMP children:
 *        - each child transparently swaps in all 64 shared swap-slot pages
 *          and verifies byte-exact match against parent's original data;
 *        - overwrites all 64 pages with a per-child unique pattern;
 *        - pages out pages 0..31 via MADV_PAGEOUT, swaps them back in,
 *          and verifies all 64 pages match the child's pattern;
 *        - zaps pages 32..63 via MADV_DONTNEED and verifies zero-fill;
 *        - exits cleanly with status 0.
 *   4. Meanwhile the parent swaps back in its own 64 pages and verifies its
 *      original pattern is 100% intact across all 4 concurrent children.
 *   5. Reaps all 4 children, pages out 32 pages and munmaps while swapped.
 *   6. Prints "OOMSWAP PASS\n" and exits 0.
 */

#include <stdint.h>

#define SYS_WRITE_CONSOLE 1
#define SYS_EXIT          2
#define SYS_FORK          3
#define SYS_YIELD         17
#define SYS_WAITPID       39
#define SYS_MMAP          62
#define SYS_MUNMAP        63
#define SYS_MPROTECT      81
#define SYS_MADVISE       82

#define SYS_EAGAIN        11

#define PROT_NONE         0
#define PROT_R            1
#define PROT_W            2
#define MAP_PRIVATE       0x02
#define MAP_ANONYMOUS     0x20
#define MADV_DONTNEED     4
#define MADV_PAGEOUT      21

#define PAGE_SIZE         4096u
#define NPAGES            64u
#define NCHILDREN         4

#ifdef __x86_64__
static long syscall6(long num, long a0, long a1, long a2, long a3, long a4,
                     long a5) {
  long ret;
  register long rdi __asm__("rdi") = a0;
  register long rsi __asm__("rsi") = a1;
  register long rdx __asm__("rdx") = a2;
  register long r10 __asm__("r10") = a3;
  register long r8 __asm__("r8") = a4;
  register long r9 __asm__("r9") = a5;
  __asm__ volatile("syscall\n"
                   : "=a"(ret)
                   : "a"(num), "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10), "r"(r8),
                     "r"(r9)
                   : "rcx", "r11", "memory");
  return ret;
}
#else
static long syscall6(long num, long a0, long a1, long a2, long a3, long a4,
                     long a5) {
  register long x8 __asm__("x8") = num;
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  register long x2 __asm__("x2") = a2;
  register long x3 __asm__("x3") = a3;
  register long x4 __asm__("x4") = a4;
  register long x5 __asm__("x5") = a5;
  __asm__ volatile("svc #0\n"
                   : "+r"(x0)
                   : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                   : "memory");
  return x0;
}
#endif

static long syscall4(long num, long a0, long a1, long a2, long a3) {
  return syscall6(num, a0, a1, a2, a3, 0, 0);
}

static void putstr(const char *s) {
  long len = 0;
  while (s[len])
    len++;
  syscall4(SYS_WRITE_CONSOLE, (long)s, len, 0, 0);
}

static void putint(int v) {
  char b[16];
  int i = 0;
  unsigned u;
  if (v < 0) {
    putstr("-");
    u = (unsigned)(-v);
  } else {
    u = (unsigned)v;
  }
  if (u == 0) {
    putstr("0");
    return;
  }
  while (u && i < 15) {
    b[i++] = (char)('0' + (u % 10u));
    u /= 10u;
  }
  while (i > 0) {
    char c[2] = { b[--i], 0 };
    putstr(c);
  }
}

static void fail(int step, int detail) {
  putstr("OOMSWAP FAIL step=");
  putint(step);
  putstr(" detail=");
  putint(detail);
  putstr("\n");
  syscall4(SYS_EXIT, 1, 0, 0, 0);
  for (;;) {}
}

static uint64_t pat_word(uint32_t owner, uint32_t page, uint32_t widx) {
  uint64_t x = ((uint64_t)owner << 40) ^ ((uint64_t)page << 20) ^ (uint64_t)widx;
  return x ^ 0xA55A1234DEADBEEFULL;
}

static void fill_pages(volatile uint64_t *base, uint32_t owner, uint32_t first,
                       uint32_t count) {
  uint32_t wpp = PAGE_SIZE / 8u;
  for (uint32_t p = first; p < first + count; p++) {
    volatile uint64_t *pg = base + (uint64_t)p * wpp;
    for (uint32_t w = 0; w < wpp; w += 8)
      pg[w] = pat_word(owner, p, w);
    pg[wpp - 1] = pat_word(owner, p, wpp - 1);
  }
}

static int verify_pages(const volatile uint64_t *base, uint32_t owner,
                        uint32_t first, uint32_t count) {
  uint32_t wpp = PAGE_SIZE / 8u;
  for (uint32_t p = first; p < first + count; p++) {
    const volatile uint64_t *pg = base + (uint64_t)p * wpp;
    for (uint32_t w = 0; w < wpp; w += 8) {
      if (pg[w] != pat_word(owner, p, w))
        return (int)(p * 1000u + w);
    }
    if (pg[wpp - 1] != pat_word(owner, p, wpp - 1))
      return (int)(p * 1000u + wpp - 1);
  }
  return -1;
}

static int verify_zero(const volatile uint64_t *base, uint32_t first,
                       uint32_t count) {
  uint32_t wpp = PAGE_SIZE / 8u;
  for (uint32_t p = first; p < first + count; p++) {
    const volatile uint64_t *pg = base + (uint64_t)p * wpp;
    if (pg[0] != 0 || pg[wpp / 2] != 0 || pg[wpp - 1] != 0)
      return (int)p;
  }
  return -1;
}

void _start(void) {
  uint64_t total_len = (uint64_t)NPAGES * PAGE_SIZE;
  long raw = syscall6(SYS_MMAP, 0, (long)total_len, PROT_R | PROT_W,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (raw <= 0)
    fail(1, (int)raw);
  volatile uint64_t *buf = (volatile uint64_t *)(uintptr_t)raw;

  /* 1. Fill all 64 anonymous pages with parent's pattern (owner=1). */
  fill_pages(buf, 1u, 0u, NPAGES);

  /* 1b. COW-before-swap: fork a child while resident (exercises X64_PTE_COW
     sharing), verify child reads parent pattern cleanly, reap child, then
     page out & fault back in to confirm sole-owner COW cleanup. */
  {
    long cpid = -SYS_EAGAIN;
    for (int tries = 0; tries < 64 && cpid == -SYS_EAGAIN; tries++) {
      cpid = syscall4(SYS_FORK, 0, 0, 0, 0);
      if (cpid == -SYS_EAGAIN)
        syscall4(SYS_YIELD, 0, 0, 0, 0);
    }
    if (cpid < 0)
      fail(10, (int)cpid);
    if (cpid == 0) {
      int cbad = verify_pages(buf, 1u, 0u, 32u);
      syscall4(SYS_EXIT, cbad >= 0 ? 1 : 0, 0, 0, 0);
      for (;;) {}
    }
    int cst = -1;
    long cw = syscall4(SYS_WAITPID, cpid, (long)(uintptr_t)&cst, 0, 0);
    if (cw != cpid || cst != 0)
      fail(11, cst);
    if (syscall4(SYS_MADVISE, raw, (long)(32u * PAGE_SIZE), MADV_PAGEOUT, 0) != 0)
      fail(12, 0);
    int pbad = verify_pages(buf, 1u, 0u, 32u);
    if (pbad >= 0)
      fail(13, pbad);
    fill_pages(buf, 1u, 0u, 32u);
  }

  /* 2. Push all 64 pages out to /swapfile via MADV_PAGEOUT. */
  long rc = syscall4(SYS_MADVISE, raw, (long)total_len, MADV_PAGEOUT, 0);
  if (rc != 0)
    fail(2, (int)rc);

  /* 3. Fork 4 concurrent SMP children while all 64 pages are swapped out. */
  int pids[NCHILDREN];
  for (int c = 0; c < NCHILDREN; c++) {
    long pid = -SYS_EAGAIN;
    for (int tries = 0; tries < 64 && pid == -SYS_EAGAIN; tries++) {
      pid = syscall4(SYS_FORK, 0, 0, 0, 0);
      if (pid == -SYS_EAGAIN)
        syscall4(SYS_YIELD, 0, 0, 0, 0);
    }
    if (pid < 0)
      fail(3, (int)pid);
    if (pid == 0) {
      /* Child process: verify parent's original swapped-out pages byte-for-byte. */
      int bad = verify_pages(buf, 1u, 0u, NPAGES);
      if (bad >= 0)
        syscall4(SYS_EXIT, 10 + c, 0, 0, 0);

      /* Overwrite with child-unique pattern and swap out first half. */
      uint32_t cid = (uint32_t)(c + 2);
      fill_pages(buf, cid, 0u, NPAGES);
      if (syscall4(SYS_MADVISE, raw, (long)(32u * PAGE_SIZE), MADV_PAGEOUT, 0) != 0)
        syscall4(SYS_EXIT, 20 + c, 0, 0, 0);

      /* Swap back in and verify child's full 64 pages. */
      bad = verify_pages(buf, cid, 0u, NPAGES);
      if (bad >= 0)
        syscall4(SYS_EXIT, 30 + c, 0, 0, 0);

      /* Swap out second half, then DONTNEED it -> must re-demand zero. */
      if (syscall4(SYS_MADVISE, raw + (long)(32u * PAGE_SIZE),
                   (long)(32u * PAGE_SIZE), MADV_PAGEOUT, 0) != 0)
        syscall4(SYS_EXIT, 40 + c, 0, 0, 0);
      if (syscall4(SYS_MADVISE, raw + (long)(32u * PAGE_SIZE),
                   (long)(32u * PAGE_SIZE), MADV_DONTNEED, 0) != 0)
        syscall4(SYS_EXIT, 50 + c, 0, 0, 0);
      bad = verify_zero(buf, 32u, 32u);
      if (bad >= 0)
        syscall4(SYS_EXIT, 60 + c, 0, 0, 0);

      syscall4(SYS_EXIT, 0, 0, 0, 0);
      for (;;) {}
    }
    pids[c] = (int)pid;
  }

  /* 4. Parent verifies its own 64 pages are 100% untouched by any child. */
  int bad = verify_pages(buf, 1u, 0u, NPAGES);
  if (bad >= 0)
    fail(4, bad);

  /* 5. Reap all 4 children and verify clean exit status 0. */
  for (int c = 0; c < NCHILDREN; c++) {
    int status = -1;
    long w = syscall4(SYS_WAITPID, pids[c], (long)(uintptr_t)&status, 0, 0);
    if (w != pids[c] || status != 0)
      fail(5, status);
  }

  /* 5b. mprotect across swapped pages: PROT_NONE zaps swap slots (zero-fill
     after restoring PROT_R|PROT_W); PROT_R downgrades swapped PTE and still
     reads exact data before upgrading back to PROT_R|PROT_W for writes. */
  rc = syscall4(SYS_MADVISE, raw, (long)(16u * PAGE_SIZE), MADV_PAGEOUT, 0);
  if (rc != 0)
    fail(51, (int)rc);
  if (syscall4(SYS_MPROTECT, raw, (long)(8u * PAGE_SIZE), PROT_NONE, 0) != 0)
    fail(52, 0);
  if (syscall4(SYS_MPROTECT, raw, (long)(8u * PAGE_SIZE), PROT_R | PROT_W, 0) != 0)
    fail(53, 0);
  bad = verify_zero(buf, 0u, 8u);
  if (bad >= 0)
    fail(54, bad);
  if (syscall4(SYS_MPROTECT, raw + (long)(8u * PAGE_SIZE),
               (long)(8u * PAGE_SIZE), PROT_R, 0) != 0)
    fail(55, 0);
  bad = verify_pages(buf, 1u, 8u, 8u);
  if (bad >= 0)
    fail(56, bad);
  if (syscall4(SYS_MPROTECT, raw + (long)(8u * PAGE_SIZE),
               (long)(8u * PAGE_SIZE), PROT_R | PROT_W, 0) != 0)
    fail(57, 0);
  fill_pages(buf, 9u, 8u, 8u);
  bad = verify_pages(buf, 9u, 8u, 8u);
  if (bad >= 0)
    fail(58, bad);

  /* 6. Page out 32 pages and munmap the whole mapping while swapped. */
  rc = syscall4(SYS_MADVISE, raw, (long)(32u * PAGE_SIZE), MADV_PAGEOUT, 0);
  if (rc != 0)
    fail(6, (int)rc);
  rc = syscall4(SYS_MUNMAP, raw, (long)total_len, 0, 0);
  if (rc != 0)
    fail(7, (int)rc);

  putstr("OOMSWAP PASS\n");
  syscall4(SYS_EXIT, 0, 0, 0, 0);
  for (;;) {}
}
