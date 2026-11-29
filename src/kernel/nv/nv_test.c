#ifdef __x86_64__
#ifdef KERNEL_MODE_UNIT_TEST

#include "../unit_test.h"
#include "kmem.h"
#include "frame.h"
#include "nv_priv.h"
#include "nv_internal.h"

extern uint64_t x64_ioremap_dbg_pde(uint64_t va);

static void test_ioremap_wc_pat4(void) {
  tests_run++;
  uart_puts("  Running test_ioremap_wc_pat4...\n");

  uint64_t pa = 0xE0000000ULL;
  volatile void *uc = ioremap(pa, 0x200000ULL);
  volatile void *wc = ioremap_wc(pa, 0x200000ULL);

  EXPECT_EQ((uc != (volatile void *)0), 1);
  EXPECT_EQ((wc != (volatile void *)0), 1);
  EXPECT_EQ(((uint64_t)(uintptr_t)uc != (uint64_t)(uintptr_t)wc), 1);

  uint64_t uc_pde = x64_ioremap_dbg_pde((uint64_t)(uintptr_t)uc);
  uint64_t wc_pde = x64_ioremap_dbg_pde((uint64_t)(uintptr_t)wc);

  /* UC = P|RW|PWT|PCD|PS (0x9B); WC = P|RW|PS|PAT_2M (0x1083, PAT4=WC). */
  EXPECT_EQ(uc_pde & 0x1FFFULL, 0x009BULL);
  EXPECT_EQ(wc_pde & 0x1FFFULL, 0x1083ULL);
}

static void test_nv_no_device_safe(void) {
  tests_run++;
  uart_puts("  Running test_nv_no_device_safe...\n");

  const struct nv_hw_info *hw = nv_get_hw_info();
  EXPECT_EQ((hw != (const struct nv_hw_info *)0), 1);
  if (!hw->ready) {
    /* On standard QEMU without AD102, probe returns -ENODEV (-19) cleanly. */
    int rc = nv_init();
    EXPECT_EQ(rc, -19);
    struct nv_clock_info ci;
    EXPECT_EQ(nv_gsp_get_clocks(&ci), -19);
    EXPECT_EQ(ci.pcie_gen, 0U);
    EXPECT_EQ(ci.power_limit_mw, 0U);
    nv_gsp_log_clocks("uninit");
    nv_msi_irq_handler(); /* Must be a safe no-op when uninitialized */
  }
}

void nv_test_suite(void) {
  uart_puts("\n=== NVIDIA AD102 Driver Unit Tests ===\n");
  test_ioremap_wc_pat4();
  test_nv_no_device_safe();
}

#endif /* KERNEL_MODE_UNIT_TEST */
#endif /* __x86_64__ */
