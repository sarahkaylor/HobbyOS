#ifdef __x86_64__
#ifdef KERNEL_MODE_UNIT_TEST

#include "../unit_test.h"
#include "kmem.h"
#include "frame.h"
#include "nv_priv.h"
#include "nv_internal.h"

static constexpr int      NV_ERR_NODEV          = -19;
static constexpr uint64_t NV_TEST_MMIO_PHYS     = 0xE0000000ULL;
static constexpr uint64_t NV_TEST_IOREMAP_SIZE  = 0x200000ULL;
static constexpr uint64_t X64_PDE_2M_FLAGS_MASK = 0x1FFFULL;
/* 2 MiB PDE attribute bits: UC = P|RW|PWT|PCD|PS; WC = P|RW|PS|PAT_2M (PAT4=WC). */
static constexpr uint64_t X64_PDE_2M_UC_FLAGS   = 0x009BULL;
static constexpr uint64_t X64_PDE_2M_WC_FLAGS   = 0x1083ULL;

extern uint64_t x64_ioremap_dbg_pde(uint64_t va);

/* Verify ioremap() maps UC and ioremap_wc() maps PAT4 Write-Combining on distinct 2 MiB PDEs. */
static void test_ioremap_wc_pat4(void) {
  tests_run++;
  uart_puts("  Running test_ioremap_wc_pat4...\n");

  volatile void *uc = ioremap(NV_TEST_MMIO_PHYS, NV_TEST_IOREMAP_SIZE);
  volatile void *wc = ioremap_wc(NV_TEST_MMIO_PHYS, NV_TEST_IOREMAP_SIZE);

  EXPECT_EQ((uc != (volatile void *)0), 1);
  EXPECT_EQ((wc != (volatile void *)0), 1);
  EXPECT_EQ(((uint64_t)(uintptr_t)uc != (uint64_t)(uintptr_t)wc), 1);

  uint64_t uc_pde = x64_ioremap_dbg_pde((uint64_t)(uintptr_t)uc);
  uint64_t wc_pde = x64_ioremap_dbg_pde((uint64_t)(uintptr_t)wc);

  EXPECT_EQ(uc_pde & X64_PDE_2M_FLAGS_MASK, X64_PDE_2M_UC_FLAGS);
  EXPECT_EQ(wc_pde & X64_PDE_2M_FLAGS_MASK, X64_PDE_2M_WC_FLAGS);
}

/* Verify driver entrypoints fail cleanly with -ENODEV when no AD102 GPU is present. */
static void test_nv_no_device_safe(void) {
  tests_run++;
  uart_puts("  Running test_nv_no_device_safe...\n");

  const struct nv_hw_info *hw = nv_get_hw_info();
  EXPECT_EQ((hw != (const struct nv_hw_info *)0), 1);
  if (!hw->ready) {
    int rc = nv_init();
    EXPECT_EQ(rc, NV_ERR_NODEV);
    struct nv_clock_info ci;
    EXPECT_EQ(nv_gsp_get_clocks(&ci), NV_ERR_NODEV);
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
