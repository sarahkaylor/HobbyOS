#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "timer.h"
#ifdef __x86_64__
#include "gic.h"
#include "kmem.h"
#include "vm.h"
#include <stdint.h>
#endif

static void test_timer_reload(void) {
  uart_puts("  Running test_timer_reload...\n");
  tests_run++;
  timer_reload(); // Simply check that it doesn't crash
}

#ifdef __x86_64__
static uint32_t ut_elf_hash(const char *name) {
  uint32_t h = 0, g;
  while (*name) {
    h = (h << 4) + (uint8_t)*name++;
    g = h & 0xF0000000u;
    if (g) h ^= g >> 24;
    h &= ~g;
  }
  return h;
}

static int ut_streq(const char *a, const char *b) {
  while (*a && *a == *b) { a++; b++; }
  return *a == *b;
}

static void test_x64_lapic_and_vdso(void) {
  uart_puts("  Running test_x64_lapic_and_vdso...\n");
  /* 1. LAPIC abstraction works in both xAPIC and x2APIC modes. */
  tests_run++;
  uint32_t bsp_id = lapic_get_id();
  if (bsp_id != 0) {
    uart_puts("  FAIL: BSP lapic_get_id() != 0\n");
    tests_failed++;
  }

  /* 2. vDSO high-VA placement strictly above Windows x64 user_space_limit /
   * Wine preload_info[3] (0x7fffffff0000) and within CP_VA_HI, plus ELF64
   * image & SysV DT_HASH + DT_VERDEF verification. */
  tests_run++;
  if (CP_VVAR_VA < 0x7fffffff0000ULL ||
      CP_VDSO_VA != CP_VVAR_VA + 0x1000ULL ||
      CP_VDSO_VA + 0x1000ULL > CP_VA_HI) {
    uart_puts("  FAIL: vDSO VA placement violates [0x7fffffff0000, CP_VA_HI) bounds\n");
    tests_failed++;
  }

  tests_run++;
  extern int x64_vdso_get_pages(uint64_t *vvar_pa, uint64_t *vdso_pa);
  uint64_t vvar_pa = 0, vdso_pa = 0;
  int ok = x64_vdso_get_pages(&vvar_pa, &vdso_pa);
  if (!ok || !vvar_pa || !vdso_pa || (vvar_pa & 0xFFFu) || (vdso_pa & 0xFFFu)) {
    uart_puts("  FAIL: x64_vdso_get_pages invalid\n");
    tests_failed++;
    return;
  }

  const uint8_t *img = (const uint8_t *)phys_to_virt(vdso_pa);
  /* ELF64 ET_DYN EM_X86_64 magic check */
  if (img[0] != 0x7Fu || img[1] != 'E' || img[2] != 'L' || img[3] != 'F' ||
      img[4] != 2u || *(const uint16_t *)(img + 16) != 3u ||
      *(const uint16_t *)(img + 18) != 62u) {
    uart_puts("  FAIL: vDSO ELF64 header mismatch\n");
    tests_failed++;
    return;
  }

  /* Parse PT_DYNAMIC and locate DT_HASH / DT_STRTAB / DT_SYMTAB / DT_VERSYM / DT_VERDEF. */
  uint64_t phoff = *(const uint64_t *)(img + 32);
  uint16_t phnum = *(const uint16_t *)(img + 56);
  uint64_t dyn_off = 0;
  for (uint16_t i = 0; i < phnum; i++) {
    const uint8_t *ph = img + phoff + (uint64_t)i * 56u;
    if (*(const uint32_t *)ph == 2u) { /* PT_DYNAMIC */
      dyn_off = *(const uint64_t *)(ph + 16);
      break;
    }
  }
  uint64_t hash_off = 0, str_off = 0, sym_off = 0, versym_off = 0, verdef_off = 0;
  for (uint32_t i = 0; dyn_off && i < 32; i++) {
    int64_t tag = *(const int64_t *)(img + dyn_off + i * 16u);
    uint64_t val = *(const uint64_t *)(img + dyn_off + i * 16u + 8u);
    if (tag == 0) break;
    if (tag == 4) hash_off = val;
    else if (tag == 5) str_off = val;
    else if (tag == 6) sym_off = val;
    else if (tag == 0x6ffffff0L) versym_off = val;
    else if (tag == 0x6ffffffcL) verdef_off = val;
  }
  if (!hash_off || !str_off || !sym_off || !versym_off || !verdef_off) {
    uart_puts("  FAIL: vDSO missing required DT_* entries\n");
    tests_failed++;
    return;
  }

  /* Resolve required symbols via SysV DT_HASH + check LINUX_2.6 version index (2). */
  const uint32_t *ht = (const uint32_t *)(img + hash_off);
  uint32_t nbuckets = ht[0];
  const uint32_t *buckets = ht + 2;
  const uint32_t *chains = buckets + nbuckets;
  const char *strtab = (const char *)(img + str_off);
  const uint16_t *vsym = (const uint16_t *)(img + versym_off);
  static const char *const want[4] = {
    "__vdso_clock_gettime", "__vdso_gettimeofday", "__vdso_time", "__vdso_getcpu"
  };
  for (int w = 0; w < 4; w++) {
    uint32_t idx = buckets[ut_elf_hash(want[w]) % nbuckets];
    int found = 0;
    while (idx != 0) {
      const uint8_t *sym = img + sym_off + (uint64_t)idx * 24u;
      uint32_t st_name = *(const uint32_t *)(sym + 0);
      uint64_t st_val  = *(const uint64_t *)(sym + 8);
      if (ut_streq(strtab + st_name, want[w]) && st_val >= 0x800u &&
          st_val < 4096u && vsym[idx] == 2u) {
        found = 1;
        break;
      }
      idx = chains[idx];
    }
    if (!found) {
      uart_puts("  FAIL: vDSO symbol lookup failed: ");
      uart_puts(want[w]);
      uart_puts("\n");
      tests_failed++;
      return;
    }
  }
}
#endif

void timer_test_suite(void) {
  uart_puts("timer_test_suite:\n");
  test_timer_reload();
#ifdef __x86_64__
  test_x64_lapic_and_vdso();
#endif
}

#endif // KERNEL_MODE_UNIT_TEST
