#ifdef KERNEL_MODE_UNIT_TEST

#include "unit_test.h"
#include "mmu.h"
#include "vm.h"
#include "frame.h"
#include "process.h"

extern void uart_puts(const char* s);
extern uint32_t get_cpuid(void);

// Expose the internal table from mmu.c for testing
#ifdef __x86_64__
extern uint64_t cpu_pd1[MAX_CPUS][512];
#define L2_TABLE cpu_pd1
#else
extern uint64_t l2_table_1[MAX_CPUS][512];
#define L2_TABLE l2_table_1
#endif

#define PT_MEM_NORMAL       1
#define PT_SH_IS            (0b11 << 8)
#define PT_USER_RW          (0b01 << 6)

static void test_mmu_make_user_block_desc(void) {
  tests_run++;
  uart_puts("  Running test_mmu_make_user_block_desc...\n");

  uint64_t phys_addr = 0x40000000;
  uint64_t desc = mmu_make_user_block_desc(phys_addr);

#ifdef __x86_64__
  // Verify x86_64 block descriptor
  EXPECT_EQ(desc, phys_addr | 0x87);
#else
  // Verify AArch64 block descriptor
  EXPECT_EQ((desc & 0x0000FFFFFFFFF000ULL) == phys_addr, 1);

  // Verify attributes (Normal WB, Inner Shareable, AF, EL0 RW, PXN)
  uint64_t attr = (PT_MEM_NORMAL << 2) | PT_SH_IS | (1 << 10) | 0b01;
  attr |= PT_USER_RW;
  attr |= (1ULL << 53);

  EXPECT_EQ((desc & ~0x0000FFFFFFFFF000ULL), attr);
#endif
}

static void test_mmu_switch_user_mapping(void) {
  tests_run++;
  uart_puts("  Running test_mmu_switch_user_mapping...\n");

  uint32_t cpu = get_cpuid();
  uint64_t phys_base = 0x60000000;

  // Call the function
  mmu_switch_user_mapping(phys_base);

  // Verify that the table was updated correctly
  // The mapping starts at index USER_VIRT_L2_INDEX for USER_VIRT_BASE (0x44000000)
  int num_blocks = USER_REGION_SIZE / 0x200000;
  if (USER_REGION_SIZE % 0x200000) num_blocks++;

  for (int i = 0; i < num_blocks; i++) {
    uint64_t expected_desc = mmu_make_user_block_desc(phys_base + (uint64_t)i * 0x200000);
    EXPECT_EQ(L2_TABLE[cpu][USER_VIRT_L2_INDEX + i], expected_desc);
  }
}

static void test_mmu_map_user_framebuffer(void) {
  tests_run++;
  uart_puts("  Running test_mmu_map_user_framebuffer...\n");

  uint64_t phys_addr = PROC_PHYS_POOL_BASE;

  // Call the function
  mmu_map_user_framebuffer(phys_addr);

  // Verify mapping for all CPUs
  for (int c = 0; c < MAX_CPUS; c++) {
    EXPECT_EQ(L2_TABLE[c][USER_FB_L2_INDEX], mmu_make_user_block_desc(phys_addr));
    EXPECT_EQ(L2_TABLE[c][USER_FB_L2_INDEX + 1], mmu_make_user_block_desc(phys_addr + 0x200000));
  }
}

static uint64_t g_mmu_test_freed_slots[8];
static int g_mmu_test_freed_count;

static void mmu_test_swap_free_cb(uint64_t slot) {
  if (g_mmu_test_freed_count < 8)
    g_mmu_test_freed_slots[g_mmu_test_freed_count] = slot;
  g_mmu_test_freed_count++;
}

static void mmu_test_collect_cb(void *ctx, uint64_t swap_pte) {
  uint64_t *sum = (uint64_t *)ctx;
  *sum += mmu_swap_pte_slot(swap_pte);
}

static void test_mmu_swap_pte_encoding(void) {
  tests_run++;
  uart_puts("  Running test_mmu_swap_pte_encoding...\n");

  EXPECT_EQ(mmu_pte_is_none(0), 1);
  EXPECT_EQ(mmu_pte_is_present(0), 0);
  EXPECT_EQ(mmu_pte_is_swap(0), 0);

  /* Slot 0 must still produce a non-zero swap PTE distinct from none & present */
  uint64_t p0 = mmu_make_swap_pte(0, 0, 0, 0);
  EXPECT_EQ(mmu_pte_is_none(p0), 0);
  EXPECT_EQ(mmu_pte_is_present(p0), 0);
  EXPECT_EQ(mmu_pte_is_swap(p0), 1);
  EXPECT_EQ(mmu_swap_pte_slot(p0) == 0ULL, 1);
  EXPECT_EQ(mmu_swap_pte_prot(p0), 0);
  EXPECT_EQ(mmu_swap_pte_kind(p0), 0);
  EXPECT_EQ(mmu_swap_pte_flags(p0), 0);

  uint64_t big_slot = 0x0000ABCDEF123456ULL;
  uint64_t p1 = mmu_make_swap_pte(big_slot, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC,
                                  VMK_STACK, MMU_SWAP_F_COW | MMU_SWAP_F_SHARED);
  EXPECT_EQ(mmu_pte_is_present(p1), 0);
  EXPECT_EQ(mmu_pte_is_swap(p1), 1);
  EXPECT_EQ(mmu_swap_pte_slot(p1) == big_slot, 1);
  EXPECT_EQ(mmu_swap_pte_prot(p1), VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC);
  EXPECT_EQ(mmu_swap_pte_kind(p1), VMK_STACK);
  EXPECT_EQ(mmu_swap_pte_flags(p1), MMU_SWAP_F_COW | MMU_SWAP_F_SHARED);

  /* Present PTE must never be misclassified as swap */
  uint64_t fake_present = 0x40001000ULL | 1ULL | (1ULL << 1);
  EXPECT_EQ(mmu_pte_is_present(fake_present), 1);
  EXPECT_EQ(mmu_pte_is_swap(fake_present), 0);
}

static void test_mmu_swap_pte_lifecycle(void) {
  tests_run++;
  uart_puts("  Running test_mmu_swap_pte_lifecycle...\n");

  int used_before = frame_used_count();
  struct addr_space *as = vm_as_create(60);
  EXPECT_EQ(as != 0, 1);
  if (!as)
    return;

  uint64_t va1 = USER_MMAP_BASE_V2 + 0x1000ULL;
  uint64_t va2 = USER_MMAP_BASE_V2 + 0x400000ULL; /* separate L3/PT (unallocated) */
  uint64_t fr1 = frame_alloc_zeroed();
  EXPECT_EQ(fr1 != 0, 1);

  EXPECT_EQ(vm_arch_map(as, va1, fr1, VM_PROT_READ | VM_PROT_WRITE, VMK_ANON), 0);

  uint64_t leaf = 0;
  EXPECT_EQ(vm_arch_walk(as, va1, &leaf), 0);
  EXPECT_EQ(vm_arch_leaf_is_writable(leaf), 1);
  EXPECT_EQ(vm_arch_leaf_is_shared(leaf), 0);

  /* Replace present leaf with swap PTE; frame returned but not freed */
  uint64_t sw1 = mmu_make_swap_pte(42, VM_PROT_READ | VM_PROT_WRITE, VMK_ANON, MMU_SWAP_F_COW);
  uint64_t old_phys = 0;
  EXPECT_EQ(vm_arch_set_swap_pte(as, va1, sw1, &old_phys), 0);
  EXPECT_EQ(old_phys == fr1, 1);
  frame_free(old_phys);

  /* Present-only walk must fail; raw walk must see the swap PTE */
  EXPECT_EQ(vm_arch_walk(as, va1, &leaf), -1);
  uint64_t raw = 0;
  EXPECT_EQ(vm_arch_walk_raw(as, va1, &raw), 0);
  EXPECT_EQ(mmu_pte_is_swap(raw), 1);
  EXPECT_EQ(mmu_swap_pte_slot(raw) == 42ULL, 1);
  EXPECT_EQ(mmu_swap_pte_prot(raw), VM_PROT_READ | VM_PROT_WRITE);
  EXPECT_EQ(mmu_swap_pte_kind(raw), VMK_ANON);
  EXPECT_EQ(mmu_swap_pte_flags(raw), MMU_SWAP_F_COW);

  /* vm_arch_prot must update saved prot inside swap PTE */
  vm_arch_prot(as, va1, VM_PROT_READ);
  EXPECT_EQ(vm_arch_walk_raw(as, va1, &raw), 0);
  EXPECT_EQ(mmu_pte_is_swap(raw), 1);
  EXPECT_EQ(mmu_swap_pte_slot(raw) == 42ULL, 1);
  EXPECT_EQ(mmu_swap_pte_prot(raw), VM_PROT_READ);
  EXPECT_EQ(mmu_swap_pte_kind(raw), VMK_ANON);
  EXPECT_EQ(mmu_swap_pte_flags(raw), MMU_SWAP_F_COW);

  /* Install swap PTE into unallocated intermediate PT (fork clone case) */
  uint64_t sw2 = mmu_make_swap_pte(99, VM_PROT_READ | VM_PROT_WRITE, VMK_HEAP, 0);
  EXPECT_EQ(vm_arch_set_swap_pte(as, va2, sw2, 0), 0);
  EXPECT_EQ(vm_arch_walk_raw(as, va2, &raw), 0);
  EXPECT_EQ(mmu_swap_pte_slot(raw) == 99ULL, 1);

  /* Clear single swap PTE */
  uint64_t cleared = vm_arch_clear_swap_pte(as, va1);
  EXPECT_EQ(mmu_swap_pte_slot(cleared) == 42ULL, 1);
  EXPECT_EQ(vm_arch_clear_swap_pte(as, va1) == 0ULL, 1);
  EXPECT_EQ(vm_arch_walk_raw(as, va1, &raw), -1);

  /* Collect & clear range across sparse 6 MiB window */
  EXPECT_EQ(vm_arch_set_swap_pte(as, va1, sw1, 0), 0);
  uint64_t slot_sum = 0;
  int n_cleared = vm_arch_swap_collect_and_clear(as, USER_MMAP_BASE_V2,
                                                 USER_MMAP_BASE_V2 + 0x600000ULL,
                                                 mmu_test_collect_cb, &slot_sum);
  EXPECT_EQ(n_cleared, 2);
  EXPECT_EQ(slot_sum == (42ULL + 99ULL), 1);
  EXPECT_EQ(vm_arch_walk_raw(as, va1, &raw), -1);
  EXPECT_EQ(vm_arch_walk_raw(as, va2, &raw), -1);

  /* Safety-net swap_free_cb on unmap and teardown */
  g_mmu_test_freed_count = 0;
  vm_arch_register_swap_free_cb(mmu_test_swap_free_cb);
  EXPECT_EQ(vm_arch_set_swap_pte(as, va1, mmu_make_swap_pte(501, VM_PROT_READ, VMK_ANON, 0), 0), 0);
  vm_arch_unmap(as, va1);
  EXPECT_EQ(g_mmu_test_freed_count, 1);
  EXPECT_EQ(g_mmu_test_freed_slots[0] == 501ULL, 1);

  EXPECT_EQ(vm_arch_set_swap_pte(as, va2, mmu_make_swap_pte(777, VM_PROT_READ, VMK_ANON, 0), 0), 0);
  vm_as_teardown(as);
  EXPECT_EQ(g_mmu_test_freed_count, 2);
  EXPECT_EQ(g_mmu_test_freed_slots[1] == 777ULL, 1);
  vm_arch_register_swap_free_cb(0);

  EXPECT_EQ(frame_used_count(), used_before);
}

static void test_mmu_accessed_dirty_aging(void) {
  tests_run++;
  uart_puts("  Running test_mmu_accessed_dirty_aging...\n");

  int used_before = frame_used_count();
  struct addr_space *as = vm_as_create(61);
  EXPECT_EQ(as != 0, 1);
  if (!as)
    return;

  uint64_t va = USER_MMAP_BASE_V2 + 0x2000ULL;
  uint64_t va_sh = USER_MMAP_BASE_V2 + 0x3000ULL;
  uint64_t fr = frame_alloc_zeroed();
  uint64_t fr_sh = frame_alloc_zeroed();
  EXPECT_EQ(fr != 0 && fr_sh != 0, 1);

  /* Unmapped VA returns -1 */
  EXPECT_EQ(vm_arch_test_and_clear_accessed(as, va), -1);
  EXPECT_EQ(vm_arch_test_and_clear_dirty(as, va), -1);

  EXPECT_EQ(vm_arch_map(as, va, fr, VM_PROT_READ | VM_PROT_WRITE, VMK_ANON), 0);
  EXPECT_EQ(vm_arch_map(as, va_sh, fr_sh, VM_PROT_READ | VM_PROT_WRITE, VMK_SHARED), 0);

  uint64_t leaf = 0, leaf_sh = 0;
  EXPECT_EQ(vm_arch_walk(as, va, &leaf), 0);
  EXPECT_EQ(vm_arch_walk(as, va_sh, &leaf_sh), 0);
  EXPECT_EQ(vm_arch_leaf_is_shared(leaf), 0);
  EXPECT_EQ(vm_arch_leaf_is_shared(leaf_sh), 1);

#ifdef __x86_64__
  /* Switch CR3 briefly to let hardware set A on read and D on write */
  vm_arch_switch(as);
  volatile uint64_t *vp = (volatile uint64_t *)va;
  uint64_t dummy = *vp;
  (void)dummy;
  vm_arch_restore_kernel();

  EXPECT_EQ(vm_arch_walk(as, va, &leaf), 0);
  EXPECT_EQ(vm_arch_leaf_accessed(leaf), 1);
  EXPECT_EQ(vm_arch_test_and_clear_accessed(as, va), 1);
  EXPECT_EQ(vm_arch_test_and_clear_accessed(as, va), 0);

  vm_arch_switch(as);
  *vp = 0x123456789ABCDEF0ULL;
  vm_arch_restore_kernel();

  EXPECT_EQ(vm_arch_walk(as, va, &leaf), 0);
  EXPECT_EQ(vm_arch_leaf_accessed(leaf), 1);
  EXPECT_EQ(vm_arch_leaf_dirty(leaf), 1);
  EXPECT_EQ(vm_arch_test_and_clear_dirty(as, va), 1);
  EXPECT_EQ(vm_arch_test_and_clear_dirty(as, va), 0);
#else
  /* ARM64: AF=1 and SW-DIRTY=1 on initial writable map; verify clear + fast-fault */
  extern int arm_mmu_handle_fast_fault(struct addr_space *as, uint64_t va,
                                       uint32_t dfsc, int write);
  EXPECT_EQ(vm_arch_leaf_accessed(leaf), 1);
  EXPECT_EQ(vm_arch_leaf_dirty(leaf), 1);

  EXPECT_EQ(vm_arch_test_and_clear_accessed(as, va), 1);
  EXPECT_EQ(vm_arch_test_and_clear_accessed(as, va), 0);
  EXPECT_EQ(arm_mmu_handle_fast_fault(as, va, 0x0B, 0), 1);
  EXPECT_EQ(vm_arch_walk(as, va, &leaf), 0);
  EXPECT_EQ(vm_arch_leaf_accessed(leaf), 1);

  /* Clear dirty -> demotes to RO + SW_WRITE; write permission fault promotes back */
  EXPECT_EQ(vm_arch_test_and_clear_dirty(as, va), 1);
  EXPECT_EQ(vm_arch_test_and_clear_dirty(as, va), 0);
  EXPECT_EQ(vm_arch_walk(as, va, &leaf), 0);
  EXPECT_EQ(vm_arch_leaf_dirty(leaf), 0);
  EXPECT_EQ(vm_arch_leaf_is_writable(leaf), 0);
  EXPECT_EQ(arm_mmu_handle_fast_fault(as, va, 0x0F, 1), 1);
  EXPECT_EQ(vm_arch_walk(as, va, &leaf), 0);
  EXPECT_EQ(vm_arch_leaf_dirty(leaf), 1);
  EXPECT_EQ(vm_arch_leaf_is_writable(leaf), 1);

  /* Explicit vm_arch_prot(RO) (e.g. swap-out RO demotion) must NOT fast-promote */
  vm_arch_prot(as, va, VM_PROT_READ);
  EXPECT_EQ(vm_arch_walk(as, va, &leaf), 0);
  EXPECT_EQ(vm_arch_leaf_is_writable(leaf), 0);
  EXPECT_EQ(arm_mmu_handle_fast_fault(as, va, 0x0F, 1), 0);
#endif

  /* Swap PTE must return -1 for accessed/dirty checks */
  uint64_t old_phys = 0;
  EXPECT_EQ(vm_arch_set_swap_pte(as, va, mmu_make_swap_pte(12, VM_PROT_READ, VMK_ANON, 0),
                                 &old_phys), 0);
  EXPECT_EQ(old_phys == fr, 1);
  frame_free(old_phys);
  EXPECT_EQ(vm_arch_test_and_clear_accessed(as, va), -1);
  EXPECT_EQ(vm_arch_test_and_clear_dirty(as, va), -1);

  vm_as_teardown(as);
  frame_free(fr_sh); /* SHARED leaf was not freed by teardown */
  EXPECT_EQ(frame_used_count(), used_before);
}

void mmu_test_suite(void) {
  uart_puts("mmu_test_suite:\n");
  test_mmu_make_user_block_desc();
  test_mmu_switch_user_mapping();
  test_mmu_map_user_framebuffer();
  test_mmu_swap_pte_encoding();
  test_mmu_swap_pte_lifecycle();
  test_mmu_accessed_dirty_aging();
}

#endif // KERNEL_MODE_UNIT_TEST
