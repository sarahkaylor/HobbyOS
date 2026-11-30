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
static constexpr uint32_t NV_TEST_ADA_PCFGM          = 0x088000U;
static constexpr uint32_t NV_TEST_VFN_LEAVES_ADA     = 8U;
static constexpr uint32_t NV_TEST_VFN_LEAVES_HOP     = 16U;
static constexpr uint32_t NV_TEST_VFN_TREE_MASK_ADA  = 0x0000000FU;
static constexpr uint32_t NV_TEST_VFN_TREE_MASK_HOP  = 0x000000FFU;
static constexpr uint32_t NV_TEST_BW_NS_VEC_LO       = 352U;
static constexpr uint32_t NV_TEST_BW_NS_VEC_HI       = 383U;
static constexpr uint32_t NV_TEST_BW_NS_VEC_COUNT    = 2U;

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
    EXPECT_EQ(nv_gsp_unload(), 0); /* Safe idempotent no-op without a GPU */
    EXPECT_EQ(nv_gsp_unload(), 0);
  }
}

/* Verify arch classification (Hopper 0x180 < Ada 0x190 < Blackwell 0x1A0/0x1B0)
 * and Blackwell vs Ada PCI mirror / FSP COT auth size selection. */
static void test_nv_arch_and_fsp_contracts(void) {
  tests_run++;
  uart_puts("  Running test_nv_arch_and_fsp_contracts...\n");

  EXPECT_EQ(nv_arch_is_hopper_plus(NV_ARCH_ADA), 0);
  EXPECT_EQ(nv_arch_is_hopper_plus(NV_ARCH_HOPPER), 1);
  EXPECT_EQ(nv_arch_is_hopper_plus(NV_ARCH_BLACKWELL_GB100), 1);
  EXPECT_EQ(nv_arch_is_hopper_plus(NV_ARCH_BLACKWELL), 1);

  EXPECT_EQ(nv_arch_is_blackwell(NV_ARCH_ADA), 0);
  EXPECT_EQ(nv_arch_is_blackwell(NV_ARCH_HOPPER), 0);
  EXPECT_EQ(nv_arch_is_blackwell(NV_ARCH_BLACKWELL_GB100), 1);
  EXPECT_EQ(nv_arch_is_blackwell(NV_ARCH_BLACKWELL), 1);

  if (!g_nv_hw.ready) {
    uint32_t saved_arch = g_nv_hw.arch;

    g_nv_hw.arch = NV_ARCH_ADA;
    EXPECT_EQ(nv_pci_cfg_mirror_base(), NV_TEST_ADA_PCFGM);
    EXPECT_EQ(nv_vfn_leaf_count(), NV_TEST_VFN_LEAVES_ADA);
    EXPECT_EQ(nv_vfn_tree_mask(), NV_TEST_VFN_TREE_MASK_ADA);

    g_nv_hw.arch = NV_ARCH_BLACKWELL;
    EXPECT_EQ(nv_pci_cfg_mirror_base(), NV_EP_PCFGM_BASE);
    EXPECT_EQ(nv_vfn_leaf_count(), NV_TEST_VFN_LEAVES_HOP);
    EXPECT_EQ(nv_vfn_tree_mask(), NV_TEST_VFN_TREE_MASK_HOP);
    {
      const uint32_t bw_vecs[NV_TEST_BW_NS_VEC_COUNT] = {
          NV_TEST_BW_NS_VEC_LO, NV_TEST_BW_NS_VEC_HI};
      nv_intr_register_nonstall_vecs(bw_vecs, NV_TEST_BW_NS_VEC_COUNT);
    }
    EXPECT_EQ(nv_fsp_verify_fmc_sizes(NV_FSP_COT_HASH_SIZE_BYTES,
                                      NV_FSP_COT_PKEY_SIZE_BLACKWELL,
                                      NV_FSP_COT_SIG_SIZE_BLACKWELL),
              1);
    EXPECT_EQ(nv_fsp_verify_fmc_sizes(NV_FSP_COT_HASH_SIZE_BYTES,
                                      NV_FSP_COT_PKEY_SIZE_GH100,
                                      NV_FSP_COT_SIG_SIZE_GH100),
              0);

    g_nv_hw.arch = NV_ARCH_HOPPER;
    EXPECT_EQ(nv_pci_cfg_mirror_base(), NV_EP_PCFGM_BASE);
    EXPECT_EQ(nv_vfn_leaf_count(), NV_TEST_VFN_LEAVES_HOP);
    EXPECT_EQ(nv_vfn_tree_mask(), NV_TEST_VFN_TREE_MASK_HOP);
    EXPECT_EQ(nv_fsp_verify_fmc_sizes(NV_FSP_COT_HASH_SIZE_BYTES,
                                      NV_FSP_COT_PKEY_SIZE_GH100,
                                      NV_FSP_COT_SIG_SIZE_GH100),
              1);
    EXPECT_EQ(nv_fsp_verify_fmc_sizes(NV_FSP_COT_HASH_SIZE_BYTES,
                                      NV_FSP_COT_PKEY_SIZE_BLACKWELL,
                                      NV_FSP_COT_SIG_SIZE_BLACKWELL),
              0);

    g_nv_hw.arch = saved_arch;
  }
}

void nv_test_suite(void) {
  uart_puts("\n=== NVIDIA Ada/Blackwell Driver Unit Tests ===\n");
  test_ioremap_wc_pat4();
  test_nv_no_device_safe();
  test_nv_arch_and_fsp_contracts();
}

#endif /* KERNEL_MODE_UNIT_TEST */
#endif /* __x86_64__ */
